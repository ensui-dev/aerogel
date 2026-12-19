/*
 * game_ap.c -- AP side of the Game Boy player (Core B runs the emulator,
 * firmware/ovl/gb/ovl_gb.c; the two meet in player/ovl_abi.h's
 * ovl_game_ctl_t at OVL_GAME_CTL).
 *
 * The AP:
 *   - starts the game (ipc_b_game_start: gb.bin + the ROM in file ring 0)
 *     and keeps the ring fed (bfs_poll) for Core B's ROM page loads;
 *   - shows the controls, then streams each new frame to the panel, scaled
 *     1.5x (160x144 -> 240x216);
 *   - reads the button ladder into the GB joypad (the AP30's buttons are
 *     labelled like a Game Boy's), with the same settle/debounce rules as
 *     the UI so a press does not flicker through its neighbours' bands;
 *   - Power opens a pause menu: Resume, Save checkpoint, Load checkpoint,
 *     Save and quit, Quit without saving, Restart game;
 *   - keeps the battery save: /SD/.rechord/gb-<hash>.sav, written 2 s after
 *     the game stops changing its RAM, and again on quit;
 *   - keeps up to GAME_SLOTS checkpoints per game (whole emulator + cart
 *     RAM) in /SD/.rechord/gb-<hash>.cp1..cp5: a new one replaces the
 *     oldest; at launch the newest can be continued or any one picked;
 *   - a USB cable plugged in mid-game saves a checkpoint and leaves, so the
 *     UI's USB prompt comes up.
 * Blocking, like USB storage: the UI loop is not running while a game plays.
 *
 * Saves: the card's FAT driver cannot create or grow a file by writing, so
 * the .sav is created once, pre-sized to the cartridge RAM
 * (fs_ensure_file), and rewritten in place (fs_store_file) -- the same way
 * settings are stored.
 */
#include <stdint.h>
#include <string.h>

#include "drivers/battery.h"
#include "drivers/display.h"
#include "drivers/font.h"
#include "drivers/font12.h"
#include "drivers/panel_io.h"
#include "services/input.h"
#include "services/fs.h"
#include "services/log.h"
#include "player.h"
#include "player/ipc_b.h"
#include "player/bfs.h"
#include "player/ovl_abi.h"
#include "drivers/usb_msc.h"
#include "vol_range.h"
#include <stdio.h>
#include "game_ap.h"

#define GAME_X0      ((DISPLAY_W - 240) / 2)
#define SAVE_IDLE_MS 2000UL
#define KEY_POLL_MS  4UL
#define SPLASH_MS    1500UL
#define ADC_IDLE_AT  950
#define ADC_SETTLE   12          /* same as services/input.c */
#define RELEASE_SCANS 3
#define GAME_SLOTS   5
#define MENU_DEL     0x100       /* menu(): Select pressed on an item */

#define JOY_A      0x01u
#define JOY_B      0x02u
#define JOY_SELECT 0x04u
#define JOY_START  0x08u
#define JOY_RIGHT  0x10u
#define JOY_LEFT   0x20u
#define JOY_UP     0x40u
#define JOY_DOWN   0x80u

#define COL_BG   0x0000u
#define COL_FG   0xFFFFu
#define COL_DIM  0x8410u
#define COL_ACC  0x8E0Eu         /* the game's green */

/* DMG shades 0 (lightest) .. 3, a faint green like the original glass. */
static const uint16_t k_shade[4] = { 0xE7DAu, 0x8E0Eu, 0x3A87u, 0x0841u };

/* ---- buttons ----------------------------------------------------------------- */

static int s_held = KEY_NONE;    /* settled key, KEY_NONE when none */
static int s_prev_adc = 1023;
static int s_idle_scans;
static int s_cand = KEY_NONE;    /* key being confirmed */
static int s_stable;             /* s_cand seen settled at least twice */
static unsigned long s_cand_ms;  /* when s_cand was first seen */
static volatile uint32_t *s_keys_out;  /* ctl->keys while a game runs */

/* One scan of the ladder with the UI's rules (services/input.c): a press
 * passes through other keys' bands on its way down and a RELEASE passes
 * through them on its way up -- A sits right below the idle level, so every
 * release of another key sweeps through A's band. A reading therefore only
 * counts once the same key has read settled for 14 ms (24 ms for A): a sweep
 * is over in a few ms, a tap lasts 50+. Time, not a scan count: a frame
 * draw spaces the scans, and counting scans missed short taps (field
 * report: "press twice"). A second key while one is held is ignored, and a
 * release needs a few idle scans (contact bounce). Returns the held key. */
static int key_scan(void)
{
    int adc = keys_adc();
    int settled = (adc - s_prev_adc <= ADC_SETTLE && s_prev_adc - adc <= ADC_SETTLE);

    s_prev_adc = adc;
    if (adc >= ADC_IDLE_AT) {
        if (++s_idle_scans >= RELEASE_SCANS)
            s_held = KEY_NONE;
        s_cand = KEY_NONE;
        s_stable = 0;
        return s_held;
    }
    s_idle_scans = 0;
    if (s_held == KEY_NONE) {
        int key = input_map_adc(adc);

        unsigned long now = log_now_ms();

        if (settled && key == s_cand && key != KEY_NONE) {
            s_stable = 1;
            if (now - s_cand_ms >= (key == KEY_SELECT ? 24UL : 14UL))
                s_held = key;
        } else {
            s_cand = key;
            s_cand_ms = now;
            s_stable = 0;
        }
    }
    return s_held;
}

static unsigned joy_of(int key)
{
    switch (key) {
    case KEY_RIGHT:   return JOY_RIGHT;
    case KEY_LEFT:    return JOY_LEFT;
    case KEY_UP:      return JOY_UP;
    case KEY_DOWN:    return JOY_DOWN;
    case KEY_SELECT:  return JOY_A;        /* A      */
    case KEY_BACK:    return JOY_B;        /* B      */
    case KEY_MENU:    return JOY_START;    /* Start  */
    case KEY_PLAYING: return JOY_SELECT;   /* Select */
    default:          return 0;
    }
}

static void keys_reset(void)
{
    s_held = KEY_NONE;
    s_prev_adc = 1023;
    s_idle_scans = 0;
    s_cand = KEY_NONE;
    s_stable = 0;
}

static void wait_keys_up(void)
{
    int n = 0;

    while (n < 4) {
        bfs_poll();
        if (keys_power() || keys_adc() < ADC_IDLE_AT)
            n = 0;
        else
            n++;
        panel_io_delay_ms(4);
    }
    keys_reset();
}

/* ---- screens ------------------------------------------------------------------ */

static void text_c(int y, const char *s, uint16_t fg, uint16_t bg)
{
    int w = font_cells(s) * (g_font12 ? 6 : 8);   /* 12 px font: 6 px cells */

    display_draw_text((DISPLAY_W - w) / 2, y, s, fg, bg);
}

static void message(const char *l1, const char *l2)
{
    display_clear(COL_BG);
    text_c(92, l1, COL_FG, COL_BG);
    if (l2)
        text_c(112, l2, COL_DIM, COL_BG);
    display_flush_rows(0, DISPLAY_H - 1);
}

static int batt_low(int cable);

/* Any key, or a low cell: these screens lead out of the game, and the menu
 * loop's next battery poll then switches off. */
static void wait_any_key(void)
{
    wait_keys_up();
    while (!keys_power() && keys_adc() >= ADC_IDLE_AT &&
           !batt_low(usb_cable()))
        panel_io_delay_ms(5);
    wait_keys_up();
}

/* The menu loop's 15 s battery poll, which does not run during a game (the
 * play loop and the menus below). Once low it stays low: the game saves and
 * leaves, and the menu loop's next poll switches off. */
static struct { unsigned long ms; int low; } s_batt;

static int batt_low(int cable)
{
    unsigned long now = log_now_ms();

    if (!s_batt.low && now - s_batt.ms >= 15000UL) {
        s_batt.ms = now;
        battery_set_charging(cable);
        s_batt.low = battery_poll();
    }
    return s_batt.low;
}

/* A list menu: Up/Down move, A returns the index, Select returns
 * MENU_DEL | index, B or Power returns -1 (also on a low battery). */
static int menu(const char *title, const char *sub, const char *const *item,
                int n, const char *hint)
{
    int sel = 0, redraw = 1, last = KEY_NONE;

    wait_keys_up();
    for (;;) {
        int k;

        if (redraw) {
            int i;

            display_clear(COL_BG);
            text_c(12, title, COL_ACC, COL_BG);
            if (sub)
                text_c(32, sub, COL_DIM, COL_BG);
            for (i = 0; i < n; i++) {
                int y = 58 + i * 23;
                uint16_t bg = (i == sel) ? COL_FG : COL_BG;
                uint16_t fg = (i == sel) ? COL_BG : COL_FG;

                display_fill_rect(24, y - 4, DISPLAY_W - 25, y + 15, bg);
                text_c(y, item[i], fg, bg);
            }
            text_c(198, hint ? hint : "A choose   B back", COL_DIM, COL_BG);
            display_flush_rows(0, DISPLAY_H - 1);
            redraw = 0;
        }
        bfs_poll();
        panel_io_delay_ms(10);
        if (keys_power() || batt_low(usb_cable())) {
            wait_keys_up();
            return -1;
        }
        k = key_scan();
        if (k == last)
            continue;
        last = k;
        if (k == KEY_UP || k == KEY_DOWN) {
            sel = (sel + (k == KEY_DOWN ? 1 : n - 1)) % n;
            redraw = 1;
        } else if (k == KEY_SELECT || k == KEY_BACK || k == KEY_PLAYING) {
            wait_keys_up();
            return k == KEY_SELECT ? sel : k == KEY_BACK ? -1 : (MENU_DEL | sel);
        }
    }
}

static int confirm(const char *q, const char *sub)
{
    static const char *const yn[2] = { "No", "Yes" };

    return menu(q, sub, yn, 2, 0) == 1;
}

/* 160x144 -> 240x216 on the panel: each source pixel pair (a, b) becomes
 * a, a, b; each source row pair r0, r1 becomes r0, r0, r1.
 * Supports RGB565 (Walnut-CGB) and legacy 2-bit packed framebuffers. */
static void draw(const void *fb, uint32_t fb_fmt)
{
    int y;

    display_stream_begin(GAME_X0, 0, GAME_X0 + 239, 215);
    for (y = 0; y < 216; y++) {
        int sy = y * 2 / 3;

        if (fb_fmt == GAME_FB_RGB565) {
            const uint16_t *row = (const uint16_t *)fb + sy * OVL_GAME_W;
            int x;

            for (x = 0; x < OVL_GAME_W; x += 2) {
                uint16_t p0 = row[x], p1 = row[x + 1];

                panel_io_send_pixel(p0);
                panel_io_send_pixel(p0);
                panel_io_send_pixel(p1);
            }
        } else {
            const uint8_t *row = (const uint8_t *)fb + sy * (OVL_GAME_W / 4);
            int b;

            for (b = 0; b < OVL_GAME_W / 4; b++) {
                unsigned v = row[b];
                uint16_t p0 = k_shade[v >> 6], p1 = k_shade[(v >> 4) & 3u];
                uint16_t p2 = k_shade[(v >> 2) & 3u], p3 = k_shade[v & 3u];

                panel_io_send_pixel(p0);
                panel_io_send_pixel(p0);
                panel_io_send_pixel(p1);
                panel_io_send_pixel(p2);
                panel_io_send_pixel(p2);
                panel_io_send_pixel(p3);
            }
        }
        if ((y & 3) == 3)
            bfs_poll();                 /* Core B may be waiting on a page */
        if ((y & 31) == 31 && s_keys_out)
            *s_keys_out = joy_of(key_scan());
    }
}

/* ---- saves --------------------------------------------------------------------- */

static uint32_t fnv(const char *s)
{
    uint32_t h = 2166136261u;

    while (*s) {
        h ^= (uint8_t)*s++;
        h *= 16777619u;
    }
    return h;
}

static const char hex[] = "0123456789abcdef";

/* "/SD/.rechord/gb-<hash of the ROM path><ext>"; out needs 32 bytes. */
static void hidden_path(const char *rom, const char *ext, char *out)
{
    uint32_t h = fnv(rom);
    int i;

    memcpy(out, "/SD/.rechord/gb-", 16);
    for (i = 0; i < 8; i++)
        out[16 + i] = hex[(h >> (28 - 4 * i)) & 15u];
    memcpy(out + 24, ext, 5);
}

/* Create (once, pre-sized) the battery save, /SD/.rechord/gb-<hash>.sav
 * (hidden, so the Games folder lists only games). 0 = ready. */
static int save_prepare(const char *rom, uint32_t bytes, char *out)
{
    int rc;

    hidden_path(rom, ".sav", out);
    rc = fs_ensure_file(out, bytes, 0);
    if (rc != FS_OK)
        log_printf("game: sav %d", rc);
    return rc == FS_OK ? 0 : -1;
}

static void save_load(const char *path, uint8_t *ram, uint32_t n)
{
    fs_file_t *f = fs_open_read(path);
    long got;

    if (f == 0)
        return;
    got = fs_read(f, ram, n);
    fs_close(f);
    log_printf("game: sav r %ld/%lu", got, (unsigned long)n);
}

static int save_write(const char *path, const uint8_t *ram, uint32_t n)
{
    int rc = fs_store_file(path, ram, n);

    log_printf("game: sav w %d %lu", rc, (unsigned long)n);
    return rc;
}

/* ---- checkpoints ---------------------------------------------------------------- */

static const char *s_rom;               /* the running game's ROM path */
static uint32_t s_hdr[GAME_SLOTS][5];   /* slot headers, [0] != MAGIC = empty */

static void slot_path(int i, char *out)
{
    /* .cp, not the Peanut-GB era's .st: an old, smaller .stN file could not be
     * rewritten in place with a Walnut-CGB checkpoint (files never grow). */
    char ext[5] = { '.', 'c', 'p', (char)('1' + i), 0 };

    hidden_path(s_rom, ext, out);
}

/* Fills s_hdr; returns the newest slot or -1. */
static int slots_scan(ovl_game_ctl_t *c)
{
    int i, best = -1;

    for (i = 0; i < GAME_SLOTS; i++) {
        char path[32];
        uint32_t t[GAME_ST_HDR];
        fs_file_t *f;

        slot_path(i, path);
        s_hdr[i][0] = 0;
        f = fs_open_read(path);
        if (f == 0)
            continue;
        if (fs_read(f, t, (long)sizeof t) == (long)sizeof t &&
            t[0] == GAME_ST_MAGIC && t[1] == c->st_size && t[2] == c->cram_size) {
            memcpy(s_hdr[i], t, sizeof s_hdr[i]);
            if (best < 0 || t[3] > s_hdr[best][3])
                best = i;
        }
        fs_close(f);
    }
    return best;
}

/* B must be holding (paused, ready or done). New checkpoint in an empty
 * slot, else over the oldest. */
static int slot_save(ovl_game_ctl_t *c, uint32_t secs)
{
    uint32_t *h = (uint32_t *)(uintptr_t)c->st;
    uint32_t seq = 0;
    int i, pick = -1, rc;
    char path[32];

    slots_scan(c);
    for (i = GAME_SLOTS - 1; i >= 0; i--) {
        if (s_hdr[i][0] != GAME_ST_MAGIC)
            pick = i;                   /* lowest empty slot */
        else if (s_hdr[i][3] >= seq)
            seq = s_hdr[i][3] + 1u;
    }
    if (pick < 0)                       /* full: replace the oldest */
        for (pick = 0, i = 1; i < GAME_SLOTS; i++)
            if (s_hdr[i][3] < s_hdr[pick][3])
                pick = i;
    slot_path(pick, path);
    h[0] = GAME_ST_MAGIC;
    h[1] = c->st_size;
    h[2] = c->cram_size;
    h[3] = seq;
    h[4] = secs;
    rc = fs_ensure_file(path, c->st_size, 0);
    if (rc == FS_OK)
        rc = fs_store_file(path, h, c->st_size);
    log_printf("game: cp save %d #%lu %d", pick + 1, (unsigned long)seq, rc);
    return rc;
}

/* Read a checkpoint over Core B's block (B holding); B re-links on go /
 * unpause. Returns its seconds played, or -1. */
static long slot_load(ovl_game_ctl_t *c, int i)
{
    uint8_t *st = (uint8_t *)(uintptr_t)c->st;
    uint32_t t[GAME_ST_HDR];
    char path[32];
    fs_file_t *f;
    long got = -1;

    slot_path(i, path);
    f = fs_open_read(path);
    if (f == 0)
        return -1;
    if (fs_read(f, t, (long)sizeof t) == (long)sizeof t && t[0] == GAME_ST_MAGIC &&
        t[1] == c->st_size && t[2] == c->cram_size) {
        got = fs_read(f, st + sizeof t, (long)(c->st_size - sizeof t));
        c->restore = 1u;
        if (got != (long)(c->st_size - sizeof t))
            c->reset = 1u;              /* half-read: start the cart over */
    }
    fs_close(f);
    log_printf("game: cp load %d %ld", i + 1, got);
    return (c->restore && !c->reset) ? (long)t[4] : -1;
}

/* Mark a slot empty: the block is rewritten with a zero magic (the file
 * keeps its size; the driver can only rewrite in place). */
static void slot_delete(ovl_game_ctl_t *c, int i)
{
    uint32_t *h = (uint32_t *)(uintptr_t)c->st;
    char path[32];

    slot_path(i, path);
    h[0] = 0;
    log_printf("game: cp del %d %d", i + 1,
               fs_store_file(path, h, c->st_size));
}

/* The checkpoint list, newest first. Returns the slot to load or -1. */
static int slot_pick(ovl_game_ctl_t *c)
{
    char line[GAME_SLOTS][24];
    const char *item[GAME_SLOTS];
    int map[GAME_SLOTS];

    for (;;) {
        int n = 0, i, r;
        uint32_t used = 0;

        slots_scan(c);
        for (;;) {                      /* order by sequence, newest first */
            int best = -1;

            for (i = 0; i < GAME_SLOTS; i++)
                if (s_hdr[i][0] == GAME_ST_MAGIC && !(used & (1u << i)) &&
                    (best < 0 || s_hdr[i][3] > s_hdr[best][3]))
                    best = i;
            if (best < 0)
                break;
            used |= 1u << best;
            {
                uint32_t t = s_hdr[best][4];

                snprintf(line[n], sizeof line[n], "%s%u:%02u:%02u",
                         n == 0 ? "Newest  " : "", (unsigned)(t / 3600u),
                         (unsigned)(t / 60u % 60u), (unsigned)(t % 60u));
            }
            item[n] = line[n];
            map[n++] = best;
        }
        if (n == 0) {
            message("No checkpoints yet", "Press any key");
            wait_any_key();
            return -1;
        }
        r = menu("CHECKPOINTS", "time played", item, n,
                 "A load  Select delete  B back");
        if (r < 0)
            return -1;
        if (!(r & MENU_DEL))
            return map[r];
        r &= 0xFF;
        if (confirm("Delete checkpoint?", line[r]))
            slot_delete(c, map[r]);
    }
}

static void draw_vol_bar(int show)
{
    int y, x, fill = 0;

    if (show)
        fill = vol_pct_of(player_get_volume()) * DISPLAY_H / 100;
    display_stream_begin(DISPLAY_W - 8, 0, DISPLAY_W - 3, DISPLAY_H - 1);
    for (y = 0; y < DISPLAY_H; y++) {
        uint16_t col = !show ? COL_BG : (y >= DISPLAY_H - fill ? COL_ACC : 0x2104u);

        for (x = 0; x < 6; x++)
            panel_io_send_pixel(col);
    }
}

static void cache_on(void)
{
    uint32_t bytes;
    void *fb = display_fb_raw(&bytes);

    bfs_set_page_cache(fb, bytes);
}

/* Ask Core B to hold between frames and wait until it does. */
static void hold(ovl_game_ctl_t *c)
{
    unsigned long t0 = log_now_ms();

    ipc_b_game_audio_stop();
    c->keys = 0;
    c->pause = 1u;
    while (c->state == GAME_ST_RUN && log_now_ms() - t0 < 500UL)
        bfs_poll();
    bfs_set_page_cache(0, 0);
}

/* ---- the game ------------------------------------------------------------------ */

static const char *err_text(uint32_t e)
{
    switch (e) {
    case GAME_ERR_ROM:  return "Cannot read the ROM";
    case GAME_ERR_CART: return "Unsupported cartridge";
    case GAME_ERR_RAM:  return "Save RAM too big";
    case GAME_ERR_CPU:  return "The game stopped (CPU error)";
    default:            return "gb.bin is damaged";
    }
}

#define END_QUIT   0    /* game ended or error: keep the battery save */
#define END_SAVE   1    /* Save and quit / USB: checkpoint too */
#define END_NOSAVE 2    /* Quit without saving */

void game_run(const char *rom)
{
    static const char *const k_start[3] = { "Continue", "Checkpoints", "Start game" };
    static const char *const k_pause[6] = {
        "Resume", "Save checkpoint", "Load checkpoint",
        "Save and quit", "Quit without saving", "Restart game"
    };
    ovl_game_ctl_t *c = (ovl_game_ctl_t *)OVL_GAME_CTL;
    char sav[32], title[20];
    const char *name;
    unsigned long t0, now, key_ms = 0, gen_ms = 0, vol_ms = 0;
    uint32_t shown = 0, saved_gen = 0, seen_gen = 0, base_s = 0, base_f = 0;
    int rc, has_sav = 0, end = END_QUIT, save_failed = 0, cable;
    long secs;

    (void)player_stop();
    s_rom = rom;
    s_batt.low = 0;
    message("Starting game...", 0);
    log_printf("game: start %s", rom);
    rc = ipc_b_game_start(rom);
    if (rc != 0) {
        log_printf("game: start failed %d", rc);
        message(rc == -2 ? "Game Boy player missing" : "Cannot start the game",
                rc == -2 ? "Copy .rechord/codecs/gb.bin" : "Press any key");
        wait_any_key();
        goto done;
    }

    /* Core B loads bank 0, checks the cartridge, publishes its RAM. */
    t0 = log_now_ms();
    while ((c->state == 0xFFFFFFFFu || c->state == GAME_ST_BOOT) &&
           log_now_ms() - t0 < 5000UL)
        bfs_poll();
    if (c->state != GAME_ST_READY) {
        uint32_t st = c->state, er = c->error;

        ipc_b_game_stop();
        log_printf("game: no start %lu/%lu", (unsigned long)st,
                   (unsigned long)er);
        message(st == GAME_ST_ERROR ? err_text(er) : "Core B did not start",
                "Press any key");
        wait_any_key();
        goto done;
    }
    memcpy(title, c->title, 17);
    title[17] = 0;
    name = title[0] ? title : "Game";
    log_printf("game: '%s' ram %lu", title, (unsigned long)c->cram_size);

    if (c->cram_size > 0) {
        has_sav = save_prepare(rom, c->cram_size, sav) == 0;
        if (has_sav)
            save_load(sav, (uint8_t *)(uintptr_t)c->cram, c->cram_size);
    }

    message(name, "Power = pause menu");
    t0 = log_now_ms();
    while (log_now_ms() - t0 < SPLASH_MS) {
        bfs_poll();
        panel_io_delay_ms(10);
    }

    /* Checkpoints: continue the newest, pick one, or start from the title. */
    rc = slots_scan(c);
    while (rc >= 0) {
        int r = menu(name, "Checkpoints saved", k_start, 3, 0);

        if (r < 0) {
            end = END_NOSAVE;           /* B / Power: leave untouched */
            break;
        }
        if (r == 2)
            break;                      /* Start game: from the title */
        if (r == 1) {
            /* the chosen slot (0..4): kept apart from the menu row, which
             * once made slot 3 (index 2) read as "Start game" */
            int slot = slot_pick(c);

            if (slot < 0) {
                rc = slots_scan(c);     /* may have deleted them all */
                continue;
            }
            rc = slot;
        }
        if ((secs = slot_load(c, rc)) >= 0)
            base_s = (uint32_t)secs;
        break;
    }
    saved_gen = seen_gen = c->cram_gen;
    cable = usb_cable();
    s_keys_out = &c->keys;
    wait_keys_up();
    display_clear(COL_BG);
    display_flush_rows(0, DISPLAY_H - 1);
    if (end != END_NOSAVE) {
        cache_on();
        (void)ipc_b_game_audio_start(c->pcm, c->pcm_frames, c->pcm_rate);
        c->go = 1u;
    }

    while (end != END_NOSAVE) {
        bfs_poll();
        now = log_now_ms();
        if (now - key_ms >= KEY_POLL_MS) {
            int r;

            key_ms = now;
            if (ipc_b_game_audio_poll()) {
                draw_vol_bar(1);
                vol_ms = now ? now : 1UL;
            } else if (vol_ms && now - vol_ms >= 1500UL) {
                draw_vol_bar(0);
                vol_ms = 0;
            }
            c->keys = joy_of(key_scan());
            if (usb_cable() != cable) {
                /* Plugging in can also blip the Power line: the cable wins. */
                cable = usb_cable();
                if (cable) {
                    hold(c);
                    message("USB connected", "Saving checkpoint...");
                    end = END_SAVE;
                    break;
                }
            }
            /* Low cell (here or in a pause menu): save as for USB and
             * leave; the menu loop's next poll then switches off. */
            if (batt_low(cable)) {
                hold(c);
                message("Battery low", "Saving checkpoint...");
                end = END_SAVE;
                break;
            }
            if (!keys_power())
                goto frame;
            panel_io_delay_ms(60);
            if (usb_cable() != cable)
                continue;               /* the cable edge, handled above */
            hold(c);
            r = menu(name, "Paused", k_pause, 6, 0);
            secs = (long)(base_s + (c->frame - base_f) * 10u / 597u);
            if (r == 1) {
                message("Saving checkpoint...", 0);
                if (slot_save(c, (uint32_t)secs) == FS_OK)
                    message("Checkpoint saved", 0);
                else
                    message("Could not save", "the checkpoint");
                panel_io_delay_ms(900);
            } else if (r == 2) {
                r = slot_pick(c);
                if (r >= 0 && confirm("Load checkpoint?", "Unsaved progress is lost") &&
                    (secs = slot_load(c, r)) >= 0) {
                    base_s = (uint32_t)secs;
                    base_f = c->frame;
                }
            } else if (r == 3) {
                end = END_SAVE;
                break;
            } else if (r == 4) {
                if (confirm("Quit without saving?", "Unsaved progress is lost")) {
                    end = END_NOSAVE;
                    break;
                }
            } else if (r == 5) {
                if (confirm("Restart the game?", "Unsaved progress is lost")) {
                    c->reset = 1u;
                    log_printf("game: restart");
                }
            }
            if (s_batt.low) {
                /* A menu left on the low cell: save from the held state
                 * instead of resuming (a frame started now can outlast the
                 * stop wait, and then no checkpoint is written). */
                message("Battery low", "Saving checkpoint...");
                end = END_SAVE;
                break;
            }
            keys_reset();
            display_clear(COL_BG);
            display_flush_rows(0, DISPLAY_H - 1);
            cache_on();
            (void)ipc_b_game_audio_start(c->pcm, c->pcm_frames, c->pcm_rate);
            vol_ms = 0;
            shown = 0;                  /* repaint the picture at once */
            c->pause = 0;
            continue;
        }
frame:
        if (c->state == GAME_ST_ERROR || c->state == GAME_ST_DONE)
            break;
        if (c->shown != shown) {
            shown = c->shown;
            draw((const void *)(uintptr_t)c->fb, c->fb_fmt);
        }
        /* Battery save: once the game has left its RAM alone for 2 s. */
        if (has_sav) {
            uint32_t g = c->cram_gen;

            if (g != seen_gen) {
                seen_gen = g;
                gen_ms = now;
            } else if (g != saved_gen && now - gen_ms >= SAVE_IDLE_MS) {
                if (save_write(sav, (const uint8_t *)(uintptr_t)c->cram,
                               c->cram_size) != 0)
                    save_failed = 1;
                saved_gen = g;
            }
        }
    }

    {
        uint32_t st = c->state, er = c->error;

        if (end == END_SAVE)
            message("Saving...", 0);
        ipc_b_game_stop();              /* quit first: a held B stops at once */
        c->pause = 0;
        if (end == END_SAVE && c->state == GAME_ST_DONE &&
            slot_save(c, base_s + (c->frame - base_f) * 10u / 597u) != FS_OK)
            save_failed = 1;
        if (end != END_NOSAVE && has_sav && c->cram_gen != saved_gen &&
            save_write(sav, (const uint8_t *)(uintptr_t)c->cram, c->cram_size) != 0)
            save_failed = 1;
        log_printf("game: end %d f %lu d %lu pg %lu cyc %lu",
                   end, (unsigned long)c->frame, (unsigned long)c->shown,
                   (unsigned long)c->misses, (unsigned long)c->frame_cyc);
        if (st == GAME_ST_ERROR) {
            message(err_text(er), "Press any key");
            wait_any_key();
        } else if (save_failed || (c->cram_size > 0 && !has_sav)) {
            message("Could not save the game", "Press any key");
            wait_any_key();
        }
    }
done:
    s_keys_out = 0;
    wait_keys_up();
    ap_ui_activity();
}
