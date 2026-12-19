/*
 * x_clock.c -- software clock, Date & time screen and the scrobble log (see
 * x_clock.h). Runs from aerogel.apx.
 */
#include <stdio.h>
#include <string.h>

#include "x_clock.h"
#include "rtc_ap30.h"
#include "services/fs.h"
#include "services/log.h"
#include "player/player.h"
#include "ui/screens/screens.h"

#define CLOCK_PATH "/Internal/.rechord/clock.txt"
#define SCROB_PATH "/Internal/.scrobbler.log"
#define SCROB_HEAD "#AUDIOSCROBBLER/1.1\n#TZ/UNKNOWN\n#CLIENT/Aerogel\n"
#define T_MIN      1704067200u          /* 2024-01-01: anything older is not a time */
/* The chip's time counts only from 2026-12-01 on: before that it holds its
 * own reset value (2000) or the stock firmware's default, which the stock
 * firmware writes after the chip lost its time (2026-08-19 09:00). */
#define T_RTC_MIN  1796083200u

static uint32_t s_base;                 /* Unix seconds at s_base_ms; 0 = not set */
static unsigned s_base_ms, s_poll_ms;
static uint32_t s_min;                  /* minute last drawn */
static unsigned char s_synced;          /* 0: read the RTC and clock.txt, 1: clock.txt, 2: done */
static unsigned char s_trust;           /* time from the RTC, a set or a sync (not "saved") */

/* The calendar (rtc_days_from_civil, rtc_civil) is in drivers/rtc_ap30.c:
 * resident, so that aerogel.apx keeps room for PNG covers next to the RTC. */

/* 0 while the time is unset or only carried on from the last power-off. */
static uint32_t clock_now(void)
{
    return s_trust ? s_base : 0u;
}

static void clock_set(uint32_t t, int trust)
{
    s_base = t >= T_MIN ? t : 0u;
    s_trust = (unsigned char)(trust && s_base);
    s_base_ms = s_poll_ms;
}

/* fs_ensure_file() probes with a read handle; while playback holds all of
 * them it would take an existing file for missing and rewrite its template
 * over it. fs_size_file() needs no handle. */
static int ensure(const char *path, uint32_t bytes, const char *tmpl)
{
    unsigned long sz;

    if (fs_size_file(path, &sz) == FS_OK)
        return FS_OK;
    return fs_ensure_file(path, bytes, tmpl);
}

static void clock_store(void)
{
    char b[24];
    int n = snprintf(b, sizeof b, "%lu saved\n", (unsigned long)s_base);

    if (s_base && ensure(CLOCK_PATH, 512u, "0\n") == FS_OK)
        (void)fs_store_file(CLOCK_PATH, b, (uint32_t)n);
}

/* ---- the clock chip (drivers/rtc_ap30.h) ------------------------------- */

/* Start and end of USB storage: take the chip's time when it is valid,
 * otherwise keep the time we have. Logged: 0 taken, -1 no answer, 1 not
 * valid, 2 VL set (the chip lost its supply). */
static void rtc_load(void)
{
    int f[7];
    uint32_t t;
    int rc = rtc_ap30_get(f);

    if (rc == 0) {
        t = rtc_days_from_civil(f[0], f[1], f[2]) * 86400u +
            (uint32_t)(f[3] * 3600 + f[4] * 60 + f[5]);
        if (t < T_RTC_MIN)
            rc = 1;
        else
            clock_set(t, 1);
    }
    log_printf("clock: rtc %d %lu", rc, (unsigned long)s_base);
}

/* Set by hand or synced: trusted, kept in clock.txt and in the chip. A
 * value that is not a time (clock.txt still holding its "0" template) does
 * not clear the clock. */
static void clock_set_user(uint32_t t)
{
    int f[7];

    if (t < T_MIN)
        return;
    clock_set(t, 1);
    clock_store();
    rtc_civil(t, f);
    f[5] = (int)(t % 60u);
    f[6] = (int)((t / 86400u + 4u) % 7u);  /* weekday, 0 = Sunday */
    if (rtc_ap30_set(f) != 0)
        log_printf("clock: rtc write failed");
}

/* clock.txt: "<unix seconds>" from a helper (taken, then marked "saved" so
 * it is not taken again), or "<unix seconds> saved" from our last power-off
 * (taken only when the clock is not running yet, or when the RTC is more
 * than a minute behind it: the chip lost its time, or the stock firmware
 * reset it to its default). */
static int clock_read_file(void)        /* 0 = done, -1 = try again */
{
    char b[32];
    const char *c = b;
    uint32_t t = 0;
    unsigned long sz;

    if (fs_size_file(CLOCK_PATH, &sz) != FS_OK)
        return 0;                       /* no file */
    if (fs_load_file(CLOCK_PATH, b, sizeof b) <= 0)
        return -1;                      /* read handles busy (playback) */
    while (*c >= '0' && *c <= '9')
        t = t * 10u + (uint32_t)(*c++ - '0');
    while (*c == ' ')
        c++;
    if (*c != 's')                      /* no " saved": a helper wrote it */
        clock_set_user((uint32_t)t);
    else if (s_base + 60u < t)          /* carry on from the power-off, */
        clock_set((uint32_t)t, 0);      /* but not for the scrobble log */
    return 0;
}

int x_clock_hhmm(char *out)
{
    int f[5];

    if (s_base == 0u)
        return 0;
    rtc_civil(s_base, f);
    return snprintf(out, 6, "%02d:%02d", f[3], f[4]);
}

/* ---- scrobble log ------------------------------------------------------ */

static struct {
    char artist[64], album[64], title[64];
    long dur_ms, max_ms;
    uint32_t start;
    int id, trk;
    unsigned char on;
} s_sc;

static void clean(char *s)              /* fields are tab-separated */
{
    for (; *s; s++)
        if (*s == '\t' || *s == '\n' || *s == '\r')
            *s = ' ';
}

static void scrob_write(void)
{
    char line[256], trk[8] = "";
    int n;

    if (s_sc.artist[0] == '\0' || s_sc.title[0] == '\0')
        return;                         /* untagged: scrobblers reject it */
    if (s_sc.start == 0u)
        return;                         /* no trusted start time */
    if (s_sc.trk > 0)
        snprintf(trk, sizeof trk, "%d", s_sc.trk);
    n = snprintf(line, sizeof line, "%s\t%s\t%s\t%s\t%ld\t%c\t%lu\t\n",
                 s_sc.artist, s_sc.album, s_sc.title, trk, s_sc.dur_ms / 1000,
                 (s_sc.max_ms * 2 >= s_sc.dur_ms || s_sc.max_ms >= 240000) ? 'L' : 'S',
                 (unsigned long)s_sc.start);
    if (n <= 0 || n >= (int)sizeof line)
        return;
    if (ensure(SCROB_PATH, 4096u, SCROB_HEAD) == FS_OK)
        (void)fs_append(SCROB_PATH, line, (uint32_t)n);
}

/* Once a second: a new track (or stop) closes the previous one's line. */
static void scrob_poll(int end)
{
    track_info_t ti;
    int st = player_get_state();
    int have = (st == PLAYER_PLAYING || st == PLAYER_PAUSED) &&
               player_get_track(&ti) == PLAYER_OK;
    long pos;

    if (s_sc.on && (end || !have || ti.track_no != s_sc.id)) {
        scrob_write();
        s_sc.on = 0;
    }
    if (end || !have || !settings_screen_get()->scrobble)
        return;
    if (!s_sc.on) {
        if (st != PLAYER_PLAYING)
            return;
        memcpy(s_sc.artist, ti.artist, sizeof s_sc.artist);
        memcpy(s_sc.album, ti.album, sizeof s_sc.album);
        memcpy(s_sc.title, ti.title, sizeof s_sc.title);
        s_sc.artist[63] = s_sc.album[63] = s_sc.title[63] = '\0';
        clean(s_sc.artist);
        clean(s_sc.album);
        clean(s_sc.title);
        s_sc.dur_ms = ti.duration_ms;
        s_sc.trk = ti.tag_track_no;
        s_sc.id = ti.track_no;
        s_sc.start = clock_now();
        s_sc.max_ms = 0;
        s_sc.on = 1;
    }
    pos = player_get_position_ms();
    if (pos > s_sc.max_ms)
        s_sc.max_ms = pos;
}

/* ---- hooks -------------------------------------------------------------- */

void x_clock_tick(unsigned now_ms)
{
    unsigned d = (now_ms - s_base_ms) / 1000u;

    s_poll_ms = now_ms;
    if (d) {
        s_base_ms += d * 1000u;
        if (s_base)
            s_base += d;
        scrob_poll(0);                  /* about once a second */
        if (s_base / 60u != s_min) {    /* new minute: the title row clock */
            s_min = s_base / 60u;
            ui_invalidate_all();
        }
    }
    if (s_synced < 2u && d) {
        if (!s_synced)
            rtc_load();
        s_synced = clock_read_file() == 0 ? 2u : 1u;
    }
}

void x_clock_resync(void)
{
    s_synced = 0;
}

void x_clock_power_off(void)
{
    scrob_poll(1);
    clock_store();
}

/* ---- Settings > System > Date & time ------------------------------------- */

static menu_view_t s_view;
static int s_f[5];                      /* year, month, day, hour, minute */

static const char *num(int i)
{
    static char b[8];

    snprintf(b, sizeof b, i == 0 ? "%d" : "%02d", s_f[i]);
    return s_base ? b : "--";
}
static const char *v_y(void)  { return num(0); }
static const char *v_mo(void) { return num(1); }
static const char *v_d(void)  { return num(2); }
static const char *v_h(void)  { return num(3); }
static const char *v_mi(void) { return num(4); }
static const char *v_bar(void)
{
    return settings_screen_get()->clock_bar ? "On" : "Off";
}
static const char *v_scr(void)
{
    return settings_screen_get()->scrobble ? "On" : "Off";
}

#define DT_ROWS 7

static void dt_enter(void)
{
    if (s_base)
        rtc_civil(s_base, s_f);
    else {
        s_f[0] = 2026; s_f[1] = 1; s_f[2] = 1; s_f[3] = 12; s_f[4] = 0;
    }
    s_view.cursor = 0;
    s_view.top = 0;
    ui_invalidate_all();
}

static void dt_draw(void)
{
    static const menu_item_t items[DT_ROWS] = {
        { "Year", v_y, NULL },   { "Month", v_mo, NULL }, { "Day", v_d, NULL },
        { "Hour", v_h, NULL },   { "Minute", v_mi, NULL },
        { "Clock in top bar", v_bar, NULL },
        { "Scrobble log", v_scr, NULL },
    };
    menu_model_t model = { "Date & time", items, DT_ROWS, NULL };

    menu_draw(&model, &s_view);
}

/* Left/Right (or Select = +1) change the field; the clock is set at once,
 * seconds = 0. */
static void dt_step(int d)
{
    static const signed char lo[5] = { 0, 1, 1, 0, 0 };
    static const unsigned char hi[5] = { 0, 12, 31, 23, 59 };
    int i = s_view.cursor, mdays;

    if (i == 5) {
        settings_screen_set_clock_bar(!settings_screen_get()->clock_bar);
        return;
    }
    if (i == 6) {
        settings_screen_set_scrobble(!settings_screen_get()->scrobble);
        return;
    }
    if (s_base) {
        s_f[i] += d;
        if (i == 0)
            s_f[0] = s_f[0] < 2024 ? 2099 : s_f[0] > 2099 ? 2024 : s_f[0];
        else if (s_f[i] < lo[i])
            s_f[i] = hi[i];
        else if (s_f[i] > hi[i])
            s_f[i] = lo[i];
    }
    mdays = (int)(rtc_days_from_civil(s_f[1] == 12 ? s_f[0] + 1 : s_f[0],
                                  s_f[1] == 12 ? 1 : s_f[1] + 1, 1) -
                  rtc_days_from_civil(s_f[0], s_f[1], 1));
    if (s_f[2] > mdays)
        s_f[2] = i == 2 && d > 0 ? 1 : mdays;
    clock_set_user(rtc_days_from_civil(s_f[0], s_f[1], s_f[2]) * 86400u +
                   (uint32_t)(s_f[3] * 3600 + s_f[4] * 60));
}

static void dt_event(const input_event_t *ev)
{
    if (ev->kind == INPUT_LONG || ev->kind == INPUT_RELEASE)
        return;
    switch (ev->type) {
    case KEY_UP:
    case KEY_DOWN:
        menu_view_move(&s_view, ev->type == KEY_UP ? -1 : 1, DT_ROWS,
                       menu_page_size());
        break;
    case KEY_LEFT:
    case KEY_RIGHT:
    case KEY_SELECT:
        dt_step(ev->type == KEY_LEFT ? -1 : 1);
        break;
    case KEY_BACK:
        ui_pop_screen();
        return;
    default:
        return;
    }
    ui_invalidate_all();
}

const ui_screen_t datetime_screen = {
    "datetime",
    dt_enter,
    NULL,
    dt_draw,
    dt_event,
    0,
};
