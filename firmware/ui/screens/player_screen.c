/*
 * player_screen.c — now-playing skeleton: track title, progress bar, volume.
 *
 * Pure presentation + local state: the audio side (B core / player module)
 * feeds it through the setters; keys adjust the local view (volume up/down,
 * play/pause toggle) which the player module will mirror to the audio
 * service later.
 */
#include <stdio.h>
#include <string.h>

#include "screens.h"
#include "theme_ui.h"
#include "playlist.h"      /* PLAYLIST_REPEAT_* (mode indicator) */
#include "../theme.h"
#include "../internal/hal.h"
#include "../../services/library_extras.h"
#include "vol_range.h"
#ifdef BOARD_AP30
#include "../../services/art_pack.h"
#include "../../services/art_embed.h"
#include "../../services/log.h"
#include "drivers/font.h"   /* font_cells */
#endif

#define PLAYER_BAR_X0   (theme_layout()->pad)
#define PLAYER_BAR_X1   (DISPLAY_W - 1 - theme_layout()->pad)
#define PLAYER_BAR_W    (PLAYER_BAR_X1 - PLAYER_BAR_X0 + 1)

/* Layout (BRNOMT-72/69): every origin comes from the active theme package,
 * with built-in defaults equal to what this screen used before. */
#define PLAYER_TITLE_Y   (theme_layout()->np_title_y)
#define PLAYER_ARTIST_Y  (theme_layout()->np_artist_y)
#define PLAYER_STATE_Y   (theme_layout()->np_state_y)
#define PLAYER_INFO_Y    (theme_layout()->np_info_y)
#define PLAYER_BAR_Y     (theme_layout()->np_bar_y)
#define PLAYER_BAR_H     (theme_layout()->np_bar_h)
#define PLAYER_TIME_Y    (theme_layout()->np_time_y)
#define PLAYER_MODE_Y    (theme_layout()->np_mode_y)
#define PLAYER_VOL_Y     (theme_layout()->np_vol_y)
#define PLAYER_VOL_H     (theme_layout()->np_vol_h)

static char     s_title[PLAYER_TITLE_MAX];
static char     s_artist[PLAYER_TITLE_MAX];
static uint32_t s_duration_s;
static uint32_t s_position_s;
static int      s_volume_db;   /* VOL_OFF_DB..0 */
static int      s_bits;        /* source bit depth (0 = unknown) */
static long     s_rate;        /* sample rate Hz (0 = unknown) */
static long     s_dsd;         /* DSD source rate (0 = PCM) */
static int      s_pl_pos;      /* playlist position (0 = no list) */
static int      s_pl_count;    /* playlist length */
static int      s_repeat;      /* PLAYLIST_REPEAT_* (shown on the state row) */
static int      s_shuffle;     /* 1 = shuffle on */
static int      s_track_no = -1; /* player open-sequence: detects a new track */
static bool     s_playing;
static char     s_status[40];  /* non-empty: shown instead of Playing/Paused */
static int      s_no_track;    /* s_status is the transient "nothing playing" */
static int      s_use_skin;    /* active theme declares skin_now_playing */
static int      s_skin_checked;/* skin availability resolved for this screen */
static int      s_active;      /* player screen is the top screen */
static int      s_seek_dir;    /* BRNOMT-107 hold-to-seek: 0/+1/-1 */
static unsigned s_seek_last_ms;
#ifdef BOARD_AP30
static int      s_fav;         /* playing track is a favourite (state row) */
static int      s_sel_armed;   /* A went down on this screen: act on release */

static void fav_sync(void)
{
    track_info_t ti;

    s_fav = player_get_track(&ti) == PLAYER_OK && ti.path[0] != '\0' &&
            extras_is_favorite(ti.path);
}
#endif

#define PLAYER_SEEK_STEP_MS 5000
#define PLAYER_SEEK_RATE_MS 200

static void set_no_track(int on);

/* ---- pure geometry helper (host-tested) -------------------------------- */

int player_bar_width(int width, uint32_t pos, uint32_t dur)
{
    if (width <= 0 || dur == 0 || pos == 0)
        return 0;
    if (pos >= dur)
        return width;
    return (int)(((uint64_t)width * pos) / dur);
}

/* ---- local helpers ------------------------------------------------------ */

static void format_time(char *buf, int cap, uint32_t sec)
{
    snprintf(buf, (size_t)cap, "%u:%02u",
             (unsigned)(sec / 60u), (unsigned)(sec % 60u));
}

static void draw_bar(int y, int h, int fill_w)
{
    /* Mono-safe trough: a surface-colored trough vanishes on black, so the bar
     * sits on a 1 px dim baseline and only the filled part is solid. */
    display_fill_rect(PLAYER_BAR_X0, y + h, PLAYER_BAR_X1, y + h,
                      THEME_COLOR_DIM);
    if (fill_w > 0) {
        if (fill_w > PLAYER_BAR_W)
            fill_w = PLAYER_BAR_W;
        display_fill_rect(PLAYER_BAR_X0, y,
                          PLAYER_BAR_X0 + fill_w - 1, y + h - 1,
                          THEME_COLOR_BAR_FG);
    }
}

#ifdef BOARD_AP30
/* ---- AP30 layout: text column left, square cover right ----------------- *
 * The cover streams from ARTPACK.BIN (~25 KB of card reads), so it is drawn
 * only when it changed: s_art_valid says the framebuffer still holds it, and
 * every other part of the screen is repainted around it. */
#define NP_ART_BOX 112             /* placeholder / layout size            */
#define NP_ART_MAX 128             /* larger pack covers do not fit        */

static int s_art_valid;
/* Fixed AP30 geometry (np_art_size() is always NP_ART_BOX): the setters
 * below invalidate these rows, not the Echo layout's PLAYER_*_Y rows. */
#define NP_AY (THEME_TITLE_H + 6)
#define NP_AX (DISPLAY_W - THEME_PAD - NP_ART_BOX)
#define NP_BY (NP_AY + NP_ART_BOX + 8)

void player_screen_art_invalidate(void)
{
    s_art_valid = 0;
    ui_invalidate_all();
}

static int np_art_size(void)
{
    return NP_ART_BOX;           /* embedded covers decode to 112 */
}

/* Draw at most `maxc` characters of `s`; longer text ends in "..". */
static void text_clip(int x, int y, const char *s, int maxc,
                      uint16_t fg, uint16_t bg)
{
    char b[80];
    int n;

    if (maxc < 3)
        return;
    if (font_cells(s) <= maxc) {
        display_draw_text(x, y, s, fg, bg);
        return;
    }
    n = font_fit(s, maxc - 2);          /* cells, cut at a character */
    if (n > (int)sizeof b - 3)
        n = (int)sizeof b - 3;
    memcpy(b, s, (size_t)n);
    b[n] = '.';
    b[n + 1] = '.';
    b[n + 2] = '\0';
    display_draw_text(x, y, b, fg, bg);
}

/* Title over up to two lines, broken at the last space that fits. */
static void text_wrap2(int x, int y, const char *s, int maxc,
                       uint16_t fg, uint16_t bg)
{
    char b[80];
    int fit, cut = -1, i;

    if (font_cells(s) <= maxc) {
        display_draw_text(x, y, s, fg, bg);
        return;
    }
    fit = font_fit(s, maxc);
    if (fit > (int)sizeof b - 1)
        fit = (int)sizeof b - 1;
    for (i = fit; i > 0; i--)
        if (s[i] == ' ') {
            cut = i;
            break;
        }
    if (cut <= 0)
        cut = fit;                      /* no space (e.g. CJK): hard cut */
    memcpy(b, s, (size_t)cut);
    b[cut] = '\0';
    display_draw_text(x, y, b, fg, bg);
    s += cut;
    while (*s == ' ')
        s++;
    text_clip(x, y + THEME_LINE_H, s, maxc, fg, bg);
}

static void player_screen_draw_ap30(void)
{
    char line[PLAYER_TITLE_MAX + 16];
    char t_now[16];
    char t_end[16];
    int a = np_art_size();
    int ax = DISPLAY_W - THEME_PAD - a;
    int ay = THEME_TITLE_H + 6;
    int maxc = (ax - 8 - THEME_PAD) / THEME_FONT_W;
    int by = ay + a + 8;           /* progress bar, full width under the art */
    int vol_w;

    if (s_art_valid) {             /* repaint everything but the cover */
        display_fill_rect(0, THEME_TITLE_H, ax - 1, DISPLAY_H - 1,
                          THEME_COLOR_BG);
        display_fill_rect(ax, THEME_TITLE_H, DISPLAY_W - 1, ay - 1,
                          THEME_COLOR_BG);
        display_fill_rect(ax + a, ay, DISPLAY_W - 1, ay + a - 1,
                          THEME_COLOR_BG);
        display_fill_rect(ax, ay + a, DISPLAY_W - 1, DISPLAY_H - 1,
                          THEME_COLOR_BG);
    } else {
        display_clear(THEME_COLOR_BG);
    }

    display_fill_rect(0, 0, DISPLAY_W - 1, THEME_TITLE_H - 1,
                      THEME_COLOR_TITLE_BG);
    display_draw_text(THEME_PAD, THEME_TITLE_TEXT_Y + THEME_TEXT_YOFF,
                      "Now playing", THEME_COLOR_ACCENT, THEME_COLOR_TITLE_BG);
    display_fill_rect(0, THEME_TITLE_H - 1, DISPLAY_W - 1, THEME_TITLE_H - 1,
                      THEME_COLOR_FG);

    if (!s_art_valid) {
        const uint16_t *px = art_embed_pixels();

        if (px != 0 && a == ART_EMBED_SIDE) {
            int r;

            for (r = 0; r < ART_EMBED_SIDE; r++)   /* the track's own cover */
                display_blit_span(ax, ay + r, ART_EMBED_SIDE,
                                  px + r * ART_EMBED_SIDE);
        } else {
            /* No embedded cover: nothing (plain background). */
            display_fill_rect(ax, ay, ax + a - 1, ay + a - 1, THEME_COLOR_BG);
        }
        s_art_valid = 1;
    }

    /* left column: title (2 lines), artist, state, format, position */
    text_wrap2(THEME_PAD, ay + 2 + THEME_TEXT_YOFF, s_title, maxc,
               THEME_COLOR_FG, THEME_COLOR_BG);
    if (s_artist[0] != '\0')
        text_clip(THEME_PAD, ay + 32 + THEME_TEXT_YOFF, s_artist, maxc,
                  THEME_COLOR_DIM, THEME_COLOR_BG);
    {
        const char *st = s_status[0] ? s_status
                         : s_fav ? (s_playing ? "Playing  - Favourite"
                                              : "Paused  - Favourite")
                                 : (s_playing ? "Playing" : "Paused");

        text_clip(THEME_PAD, ay + 52 + THEME_TEXT_YOFF, st, maxc,
                  (s_status[0] || s_playing) ? THEME_COLOR_WARM
                                             : THEME_COLOR_DIM,
                  THEME_COLOR_BG);
    }
    if (s_bits > 0 && s_rate > 0) {
        long k10 = s_rate / 100;

        if (s_dsd > 0)                /* DSD64/128/256 (played as PCM) */
            snprintf(line, sizeof(line), "DSD%ld",
                     s_dsd / (s_dsd % 44100 == 0 ? 44100 : 48000));
        else
            snprintf(line, sizeof(line), "%d/%ld.%ldkHz", s_bits, k10 / 10,
                     k10 % 10);
        text_clip(THEME_PAD, ay + 72 + THEME_TEXT_YOFF, line, maxc,
                  THEME_COLOR_DIM, THEME_COLOR_BG);
    }
    if (s_pl_count > 0) {
        snprintf(line, sizeof(line), "%d/%d", s_pl_pos, s_pl_count);
        text_clip(THEME_PAD, ay + 88 + THEME_TEXT_YOFF, line, maxc,
                  THEME_COLOR_DIM, THEME_COLOR_BG);
    }

    /* progress bar + elapsed (left) / total (right) under the cover */
    draw_bar(by, PLAYER_BAR_H,
             player_bar_width(PLAYER_BAR_W, s_position_s, s_duration_s));
    format_time(t_now, (int)sizeof(t_now), s_position_s);
    format_time(t_end, (int)sizeof(t_end), s_duration_s);
    display_draw_text(THEME_PAD, by + 8 + THEME_TEXT_YOFF, t_now,
                      THEME_COLOR_DIM, THEME_COLOR_BG);
    display_draw_text(DISPLAY_W - THEME_PAD - THEME_TEXT_W(font_cells(t_end)),
                      by + 8 + THEME_TEXT_YOFF, t_end,
                      THEME_COLOR_DIM, THEME_COLOR_BG);

    /* modes + volume, as before */
    {
        int x = THEME_PAD;

        if (s_shuffle) {
            display_draw_text(x, PLAYER_MODE_Y + THEME_TEXT_YOFF, "SHUF",
                              THEME_COLOR_FG, THEME_COLOR_BG);
            x += THEME_TEXT_W(4) + 8;
        }
        if (s_repeat == PLAYLIST_REPEAT_ONE)
            display_draw_text(x, PLAYER_MODE_Y + THEME_TEXT_YOFF, "REP1",
                              THEME_COLOR_FG, THEME_COLOR_BG);
        else if (s_repeat == PLAYLIST_REPEAT_ALL)
            display_draw_text(x, PLAYER_MODE_Y + THEME_TEXT_YOFF, "REP",
                              THEME_COLOR_FG, THEME_COLOR_BG);
    }
    vol_text(line, sizeof(line), s_volume_db);
    display_draw_text(DISPLAY_W - THEME_PAD - THEME_TEXT_W(font_cells(line)),
                      PLAYER_MODE_Y + THEME_TEXT_YOFF,
                      line, THEME_COLOR_FG, THEME_COLOR_BG);
    vol_w = (s_volume_db - VOL_OFF_DB) * PLAYER_BAR_W / -VOL_OFF_DB;
    if (vol_w < 0)
        vol_w = 0;
    draw_bar(PLAYER_VOL_Y, PLAYER_VOL_H, vol_w);
}
#endif

/* ---- screen vtable ------------------------------------------------------ */

static void player_screen_draw(void)
{
    char line[PLAYER_TITLE_MAX + 16];
    char t_now[16];
    char t_end[16];
    int  vol_w;

    if (s_use_skin && !s_status[0]) {
        theme_skin_state_t st;

        theme_ui_fill_state(&st, "Now playing");
        theme_ui_draw(&st, 0, 0);
#ifdef BOARD_AP30
        s_art_valid = 0;          /* the skin painted over the cover */
#endif
        return;
    }
#ifdef BOARD_AP30
    player_screen_draw_ap30();
    return;
#endif

    display_clear(THEME_COLOR_BG);

    /* title bar */
    display_fill_rect(0, 0, DISPLAY_W - 1, THEME_TITLE_H - 1,
                      THEME_COLOR_TITLE_BG);
    display_draw_text(THEME_PAD, THEME_TITLE_TEXT_Y + THEME_TEXT_YOFF,
                      "Now playing", THEME_COLOR_ACCENT, THEME_COLOR_TITLE_BG);
    /* Same 1 px header rule as every list screen (BRNOMT-72). */
    display_fill_rect(0, THEME_TITLE_H - 1, DISPLAY_W - 1, THEME_TITLE_H - 1,
                      THEME_COLOR_FG);

    /* title, artist beneath */
    snprintf(line, sizeof(line), "%s", s_title);
    display_draw_text(THEME_PAD, PLAYER_TITLE_Y + THEME_TEXT_YOFF, line,
                      THEME_COLOR_FG, THEME_COLOR_BG);
    if (s_artist[0] != '\0')
        display_draw_text(THEME_PAD, PLAYER_ARTIST_Y + THEME_TEXT_YOFF,
                          s_artist, THEME_COLOR_DIM, THEME_COLOR_BG);

    /* play state (or a status line: unsupported file, no renderer, ...) */
    {
        const char *state_line = s_status[0] ? s_status
                                             : (s_playing ? "Playing" : "Paused");
        display_draw_text(THEME_PAD, PLAYER_STATE_Y + THEME_TEXT_YOFF, state_line,
                          s_status[0] ? THEME_COLOR_WARM
                                      : (s_playing ? THEME_COLOR_WARM
                                                   : THEME_COLOR_DIM),
                          THEME_COLOR_BG);
    }

    /* stream format (left) + playlist position (right) */
    if (s_bits > 0 && s_rate > 0) {
        char f[40];
        long k10 = s_rate / 100;      /* tenths of kHz, no float printf */

        if (s_dsd > 0)
            snprintf(f, sizeof(f), "DSD%ld",
                     s_dsd / (s_dsd % 44100 == 0 ? 44100 : 48000));
        else
            snprintf(f, sizeof(f), "%d/%ld.%ldkHz", s_bits, k10 / 10, k10 % 10);
        display_draw_text(THEME_PAD, PLAYER_INFO_Y + THEME_TEXT_YOFF,
                          f, THEME_COLOR_DIM, THEME_COLOR_BG);
    }
    if (s_pl_count > 0) {
        char pl[24];

        snprintf(pl, sizeof(pl), "%d/%d", s_pl_pos, s_pl_count);
        display_draw_text(DISPLAY_W - THEME_PAD - THEME_TEXT_W(font_cells(pl)),
                          PLAYER_INFO_Y + THEME_TEXT_YOFF,
                          pl, THEME_COLOR_DIM, THEME_COLOR_BG);
    }

    /* progress bar + elapsed / total */
    draw_bar(PLAYER_BAR_Y, PLAYER_BAR_H,
             player_bar_width(PLAYER_BAR_W, s_position_s, s_duration_s));
    format_time(t_now, (int)sizeof(t_now), s_position_s);
    format_time(t_end, (int)sizeof(t_end), s_duration_s);
    snprintf(line, sizeof(line), "%s / %s", t_now, t_end);
    display_draw_text(THEME_PAD, PLAYER_TIME_Y + THEME_TEXT_YOFF, line,
                      THEME_COLOR_DIM, THEME_COLOR_BG);

    /* bottom: only the ACTIVE playback modes (SHUF / REP1), no clutter */
    {
        int x = THEME_PAD;

        if (s_shuffle) {
            display_draw_text(x, PLAYER_MODE_Y + THEME_TEXT_YOFF, "SHUF",
                              THEME_COLOR_FG, THEME_COLOR_BG);
            x += THEME_TEXT_W(4) + 8;
        }
        if (s_repeat == PLAYLIST_REPEAT_ONE)
            display_draw_text(x, PLAYER_MODE_Y + THEME_TEXT_YOFF, "REP1",
                              THEME_COLOR_FG, THEME_COLOR_BG);
    }

    /* volume: value on that row, slim bar at the very bottom (no label) */
    vol_text(line, sizeof(line), s_volume_db);
    display_draw_text(DISPLAY_W - THEME_PAD - THEME_TEXT_W(font_cells(line)),
                      PLAYER_MODE_Y + THEME_TEXT_YOFF,
                      line, THEME_COLOR_FG, THEME_COLOR_BG);
    vol_w = (s_volume_db - VOL_OFF_DB) * PLAYER_BAR_W / -VOL_OFF_DB;
    if (vol_w < 0)
        vol_w = 0;
    draw_bar(PLAYER_VOL_Y, PLAYER_VOL_H, vol_w);
}

/* BRNOMT-107: one fast-forward/rewind step. Clamp below EOF so a held VOL+
 * does not cross the track boundary, and redraw the bar/time immediately. */
static void player_seek_step(int dir)
{
    track_info_t ti;
    long pos = player_get_position_ms() + (long)dir * PLAYER_SEEK_STEP_MS;

    if (player_get_track(&ti) == PLAYER_OK && ti.duration_ms > 1000) {
        if (pos > ti.duration_ms - 1000)
            pos = ti.duration_ms - 1000;
    }
    if (pos < 0)
        pos = 0;
    (void)player_seek(pos);
    player_screen_set_position((uint32_t)(player_get_position_ms() / 1000));
}

#ifdef BOARD_AP30
static unsigned s_seek_t0;       /* hold start (scrub speed ramp)        */
static long s_scrub_ms;          /* scrub target, sought on release      */
static unsigned s_scrub_hold_ms;  /* after the seek: ignore a stale playhead */

static void scrub_step(int dir, unsigned held_ms)
{
    track_info_t ti;
    long step = held_ms < 1500u ? 2000 : held_ms < 4000u ? 5000 : 10000;

    s_scrub_ms += (long)dir * step;
    if (player_get_track(&ti) == PLAYER_OK && ti.duration_ms > 1000 &&
        s_scrub_ms > ti.duration_ms - 1000)
        s_scrub_ms = ti.duration_ms - 1000;
    if (s_scrub_ms < 0)
        s_scrub_ms = 0;
    player_screen_set_position((uint32_t)(s_scrub_ms / 1000));
}
#endif

/* Now Playing keys (BRNOMT-93/107):
 *   VOL+/VOL- short  -> one volume step each. The step happens on RELEASE so a
 *                       hold does not also bump the volume before the long
 *                       action.
 *   Hold VOL         -> mode from Settings > Interface > Controls:
 *                       SKIP: VOL+ next; VOL- >3 s rewinds to 0:00, otherwise
 *                             previous track.
 *                       SEEK: VOL+ / VOL- seek +/-5 s, at most every 200 ms
 *                             while the key repeats (the input ladder already
 *                             accelerates the repeats).
 *   SELECT           -> play/pause.  BACK -> leave (playback continues). */
static void player_screen_handle_event(const input_event_t *ev)
{
#ifndef BOARD_AP30
    int hold = settings_screen_get()->hold_vol;
#endif

#ifdef BOARD_AP30
    /* AP30 D-pad: LEFT/RIGHT click = previous/next track, hold = seek
     * back/forward (+/-5 s per step while held). UP/DOWN = volume: one
     * step per press, repeating while held. */
    if (ev->type == KEY_LEFT || ev->type == KEY_RIGHT) {
        int dir = (ev->type == KEY_RIGHT) ? +1 : -1;

        /* Hold = scrub: the bar/time move to a target that speeds up the
         * longer the key is held (2 s, then 5 s, then 10 s per 200 ms tick,
         * i.e. 10x / 25x / 50x); ONE real seek lands on release. Seeking on
         * every step made Core B re-buffer each time and the playhead read
         * back stale, so the bar stalled and jumped. */
        if (ev->kind == INPUT_LONG) {
            s_seek_dir = dir;
            s_seek_t0 = ev->now_ms;
            s_seek_last_ms = ev->now_ms;
            s_scrub_ms = player_get_position_ms();
            scrub_step(dir, 0);
        } else if (ev->kind == INPUT_REPEAT) {
            if (s_seek_dir == dir &&
                (unsigned)(ev->now_ms - s_seek_last_ms) >= PLAYER_SEEK_RATE_MS) {
                s_seek_last_ms = ev->now_ms;
                scrub_step(dir, ev->now_ms - s_seek_t0);
            }
        } else if (ev->kind == INPUT_RELEASE) {
            if (s_seek_dir != 0) {
                (void)player_seek(s_scrub_ms);
                player_screen_set_position((uint32_t)(s_scrub_ms / 1000));
                s_scrub_hold_ms = (unsigned)log_now_ms() | 1u;
            }
            s_seek_dir = 0;
            if (!ev->long_press) {
                if (dir > 0)
                    (void)player_next();
                else
                    (void)player_prev();
            }
        }
        return;
    }
    if (ev->type == KEY_UP || ev->type == KEY_DOWN) {
        if (ev->kind == INPUT_PRESS || ev->kind == INPUT_REPEAT) {
            player_set_volume(vol_add(player_get_volume(),
                                      ev->type == KEY_UP ? 1 : -1));
            player_screen_set_volume(player_get_volume());
        }
        return;
    }
#endif
    if (ev->kind == INPUT_REPEAT) {
#ifndef BOARD_AP30
        if (hold == HOLD_VOL_SEEK && s_seek_dir != 0 &&
            (unsigned)(ev->now_ms - s_seek_last_ms) >= PLAYER_SEEK_RATE_MS) {
            s_seek_last_ms = ev->now_ms;
            player_seek_step(s_seek_dir);
        }
#endif
        return;
    }

    switch (ev->type) {
#ifndef BOARD_AP30          /* AP30: Up/Down/Left/Right handled above */
    case KEY_UP:
        if (s_status[0])
            break;
        if (ev->kind == INPUT_LONG) {
            if (hold == HOLD_VOL_SEEK) {
                s_seek_dir = +1;
                s_seek_last_ms = ev->now_ms;
                player_seek_step(s_seek_dir);
            } else {
                (void)player_next();
            }
        } else if (ev->kind == INPUT_RELEASE) {
            s_seek_dir = 0;
            if (!ev->long_press) {
                player_set_volume(player_get_volume() + 1);
                player_screen_set_volume(player_get_volume());
            }
        }
        break;
    case KEY_DOWN:
        if (s_status[0])
            break;
        if (ev->kind == INPUT_LONG) {
            if (hold == HOLD_VOL_SEEK) {
                s_seek_dir = -1;
                s_seek_last_ms = ev->now_ms;
                player_seek_step(s_seek_dir);
            } else if (player_get_position_ms() > 3000) {
                (void)player_seek(0);
            } else {
                (void)player_prev();
            }
        } else if (ev->kind == INPUT_RELEASE) {
            s_seek_dir = 0;
            if (!ev->long_press) {
                player_set_volume(player_get_volume() - 1);
                player_screen_set_volume(player_get_volume());
            }
        }
        break;
#endif
    case KEY_SELECT:
        if (ev->kind == INPUT_LONG) {
            track_info_t ti;

            if (player_get_track(&ti) == PLAYER_OK && ti.path[0] != '\0') {
                int rc = extras_toggle_favorite(ti.path);

                if (rc >= 0)
                    log_printf("fav: %s %s", rc ? "added" : "removed",
                               ti.title);
#ifdef BOARD_AP30
                fav_sync();
#endif
                ui_invalidate_all();
            }
            break;
        }
#ifdef BOARD_AP30
        /* Short A toggles play on release, so a hold (favourite) does not
         * also pause. Only a press that began here counts: the release of
         * the A that opened this screen is ignored. */
        if (ev->kind == INPUT_PRESS) {
            s_sel_armed = 1;
            break;
        }
        if (ev->kind != INPUT_RELEASE || !s_sel_armed)
            break;
        s_sel_armed = 0;
        if (ev->long_press)
            break;
#else
        if (ev->kind != INPUT_PRESS)
            break;
#endif
        if (s_status[0])
            break;                        /* error view: inert (BACK leaves) */
        if (s_playing) {
            player_pause();
            player_screen_set_playing(player_get_state() == PLAYER_PLAYING);
        } else {
            player_play();
            player_screen_set_playing(player_get_state() == PLAYER_PLAYING);
        }
        break;
    case KEY_BACK:
        if (ev->kind == INPUT_PRESS)
            ui_pop_screen();   /* playback continues; re-entering re-syncs */
        break;
    default:
        break;
    }
}

/* Sync the screen from the player module when the screen is (re)entered. */
static void player_screen_on_enter(void)
{
    track_info_t ti;

    s_active = 1;
#ifdef BOARD_AP30
    s_art_valid = 0;               /* another screen drew over the cover */
    s_sel_armed = 0;
    fav_sync();
#endif
    s_skin_checked = 0;
    s_seek_dir = 0;
    /* Keep a real error view (unsupported file, no renderer), but a stale
     * "nothing playing" must be re-evaluated: the resume restore can load a
     * track after the first refresh already ran. */
    if (s_status[0] && !s_no_track) {
        s_use_skin = 0;
        s_skin_checked = 1;
        theme_ui_disarm();
        return;
    }
    if (player_get_track(&ti) != PLAYER_OK) {
        s_use_skin = 0;
        theme_ui_disarm();
        set_no_track(1);
        return;
    }
    set_no_track(0);
    s_use_skin = theme_ui_load(THEME_UI_NOW_PLAYING);
    s_skin_checked = 1;
    player_screen_set_track(ti.title,
                            ti.duration_ms > 0
                                ? (uint32_t)(ti.duration_ms / 1000) : 0);
    /* set_track() zeroes the elapsed time; on (re)entry the first frame must
     * show the live playhead, not 0:00 until the 10 Hz poll catches up. */
    player_screen_set_position((uint32_t)(player_get_position_ms() / 1000));
    player_screen_set_artist(ti.artist);
    player_screen_set_volume(player_get_volume());
    player_screen_set_format(ti.bits, ti.sample_rate, ti.dsd_rate);
    player_screen_set_playlist(ti.playlist_pos, ti.playlist_count);
    player_screen_set_modes(player_get_repeat(), player_get_shuffle());
    s_track_no = ti.track_no;
    player_screen_set_playing(player_get_state() == PLAYER_PLAYING);
}

static void player_screen_on_exit(void)
{
    s_active = 0;
    s_use_skin = 0;
    s_skin_checked = 0;
}

const ui_screen_t player_screen = {
    "player",
    player_screen_on_enter,
    player_screen_on_exit,
    player_screen_draw,
    player_screen_handle_event,
};

void player_screen_set_track(const char *title, uint32_t duration_s)
{
    snprintf(s_title, sizeof(s_title), "%s", title ? title : "");
    s_duration_s = duration_s;
    s_position_s = 0;
    s_seek_dir = 0;
    ui_invalidate_all();
}

void player_screen_set_artist(const char *artist)
{
    snprintf(s_artist, sizeof(s_artist), "%s", artist ? artist : "");
#ifdef BOARD_AP30
    ui_invalidate(0, NP_AY, NP_AX - 1, NP_AY + 52);
#else
    ui_invalidate(0, PLAYER_TITLE_Y, DISPLAY_W - 1,
                  PLAYER_ARTIST_Y + THEME_LINE_H);
#endif
}

void player_screen_set_position(uint32_t position_s)
{
    s_position_s = position_s;
#ifdef BOARD_AP30
    ui_invalidate(0, NP_BY, DISPLAY_W - 1, NP_BY + 8 + THEME_LINE_H);
#else
    ui_invalidate(0, PLAYER_BAR_Y, DISPLAY_W - 1,
                  PLAYER_TIME_Y + THEME_LINE_H);
#endif
}

void player_screen_set_volume(int volume_db)
{
    if (volume_db < VOL_OFF_DB)
        volume_db = VOL_OFF_DB;
    if (volume_db > 0)
        volume_db = 0;
    s_volume_db = volume_db;
    ui_invalidate(0, PLAYER_MODE_Y, DISPLAY_W - 1,
                  PLAYER_VOL_Y + PLAYER_VOL_H);
}

void player_screen_set_playlist(int pos, int count)
{
    if (pos == s_pl_pos && count == s_pl_count)
        return;
    s_pl_pos = pos;
    s_pl_count = count;
#ifdef BOARD_AP30
    ui_invalidate(0, NP_AY + 72, NP_AX - 1, NP_AY + 88 + THEME_LINE_H);
#else
    ui_invalidate(0, PLAYER_INFO_Y, DISPLAY_W - 1,
                  PLAYER_INFO_Y + THEME_LINE_H);
#endif
}

void player_screen_set_format(int bits, long sample_rate, long dsd_rate)
{
    if (bits == s_bits && sample_rate == s_rate && dsd_rate == s_dsd)
        return;
    s_bits = bits;
    s_rate = sample_rate;
    s_dsd = dsd_rate;
#ifdef BOARD_AP30
    ui_invalidate(0, NP_AY + 72, NP_AX - 1, NP_AY + 88 + THEME_LINE_H);
#else
    ui_invalidate(0, PLAYER_INFO_Y, DISPLAY_W - 1,
                  PLAYER_INFO_Y + THEME_LINE_H);
#endif
}

void player_screen_set_playing(bool playing)
{
    s_playing = playing;
#ifdef BOARD_AP30
    ui_invalidate(0, NP_AY + 52, NP_AX - 1, NP_AY + 52 + THEME_LINE_H);
#else
    ui_invalidate(0, PLAYER_STATE_Y, DISPLAY_W - 1,
                  PLAYER_STATE_Y + THEME_LINE_H);
#endif
}

/* Player event hook (player_set_callback): apply the state at the transition
 * itself. The 10 Hz app-loop poll only runs while this screen is the top one,
 * so a pause performed from a blocking path (the fade holds the loop) or with
 * another screen covering this one could leave the play/pause line stale. */
void player_screen_sync_state(void)
{
    bool playing = player_get_state() == PLAYER_PLAYING;

    if (playing == s_playing)
        return;
    player_screen_set_playing(playing);
    if (s_use_skin)
        ui_invalidate_all();      /* the skin draws `state`, not this row */
}

/* Repeat / shuffle mode indicator (BRNOMT-90). Shows what the PLAYER has, so
 * a Settings change is verifiable from Now Playing itself. */
void player_screen_set_modes(int repeat, int shuffle)
{
    if (repeat == s_repeat && (shuffle ? 1 : 0) == s_shuffle)
        return;
    s_repeat = repeat;
    s_shuffle = shuffle ? 1 : 0;
    ui_invalidate(0, PLAYER_MODE_Y, DISPLAY_W - 1,
                  PLAYER_MODE_Y + THEME_LINE_H);
}

void player_screen_set_status(const char *msg)
{
    s_no_track = (msg != 0 && strcmp(msg, "nothing playing") == 0);
    if (msg != 0 && msg[0] != '\0' && !s_no_track) {
        s_use_skin = 0;            /* real error: use the compiled view */
        s_skin_checked = 1;
    }
    snprintf(s_status, sizeof(s_status), "%s", msg ? msg : "");
#ifdef BOARD_AP30
    ui_invalidate(0, NP_AY + 52, NP_AX - 1, NP_AY + 52 + THEME_LINE_H);
#else
    ui_invalidate(0, PLAYER_STATE_Y, DISPLAY_W - 1,
                  PLAYER_STATE_Y + THEME_LINE_H);
#endif
}

/* "nothing playing" is transient: clear it as soon as a track exists (the
 * resume restore may load one after the screen's first refresh). */
static void set_no_track(int on)
{
    if (on) {
        if (!s_no_track) {
            s_no_track = 1;
            player_screen_set_status("nothing playing");
        }
    } else if (s_no_track) {
        s_no_track = 0;
        player_screen_set_status(NULL);
    }
}

/* Pulled from the app loop every pass: updates position + play state from
 * the player module (no-ops without a track; redraws only on change). */
void player_screen_refresh(void)
{
    track_info_t ti;
    uint32_t pos;
    uint32_t old_pos;
    int st;
    int old_playing;

    if (player_get_track(&ti) != PLAYER_OK) {
        s_use_skin = 0;
        set_no_track(1);
        return;
    }
    if (s_no_track) {
        set_no_track(0);
        s_skin_checked = 0;        /* a track appeared: resolve the skin now */
    }
    if (!s_skin_checked) {
        s_use_skin = s_active
                         ? theme_ui_load(THEME_UI_NOW_PLAYING) : 0;
        s_skin_checked = 1;
    }
    old_pos = s_position_s;
    old_playing = s_playing;
    st = player_get_state();
    if (st == PLAYER_ERROR) {
        if (!s_status[0])
            player_screen_set_status("no audio renderer");
        if (s_playing)
            player_screen_set_playing(false);
        return;
    }
    /* A new track (auto-advance / next) must refresh the title, duration and
     * format too — the position alone updates every pass. */
    if (ti.track_no != s_track_no) {
        s_track_no = ti.track_no;
        player_screen_set_track(ti.title,
                                ti.duration_ms > 0
                                    ? (uint32_t)(ti.duration_ms / 1000) : 0);
        player_screen_set_artist(ti.artist);
#ifdef BOARD_AP30
        s_fav = extras_is_favorite(ti.path);
#endif
    }
    pos = (uint32_t)(player_get_position_ms() / 1000);
    if (s_seek_dir != 0)
        pos = s_position_s;        /* scrubbing: the bar shows the target */
#ifdef BOARD_AP30
    /* Just sought: Core B reports the old playhead until it re-buffers.
     * Keep the target up to 1.5 s or until the playhead reaches it. */
    else if (s_scrub_hold_ms != 0u &&
             ((unsigned)log_now_ms() - s_scrub_hold_ms) < 1500u &&
             (pos + 2u < s_position_s || pos > s_position_s + 2u))
        pos = s_position_s;
#endif
    else if (pos != s_position_s)
        player_screen_set_position(pos);
    player_screen_set_format(ti.bits, ti.sample_rate, ti.dsd_rate);
    player_screen_set_playlist(ti.playlist_pos, ti.playlist_count);
    player_screen_set_modes(player_get_repeat(), player_get_shuffle());
    if ((st == PLAYER_PLAYING) != s_playing)
        player_screen_set_playing(st == PLAYER_PLAYING);

    /* The skin draws from the live player state. Position/state only touch
     * the dynamic primitives (mini cassette, strip, time, volume), so repaint
     * that layer instead of the whole skin: the background and the 120x120
     * art are static and must not be re-streamed. A track change still takes
     * the full path (title/format/art change). */
    if (s_use_skin && (pos != old_pos ||
                       (st == PLAYER_PLAYING) != old_playing)) {
        if (!player_screen_animate())
            ui_invalidate_all();
    }
}

int player_screen_animate(void)
{
    theme_skin_state_t st;

    if (!s_use_skin)
        return 0;
    theme_ui_fill_state(&st, "Now playing");
    return theme_ui_draw_dynamic(&st, 0, 0);
}
