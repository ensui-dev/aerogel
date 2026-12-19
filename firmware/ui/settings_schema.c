/*
 * settings_schema.c — the schema table + value helpers.
 *
 * Key names exactly match the on-device config schema (facts from
 * docs/re/refcfw-analysis.md §6c); option texts are the observed values plus
 * a small documented option set of our own design.  Defaults are seeded
 * from the observed on-device REFCFW.CFG values so a fresh install behaves
 * like the device users already know.
 */
#include <stdio.h>
#include <stddef.h>
#include <string.h>

#include "settings_schema.h"
#include "../audio/dac_filter.h"

/* ---- option lists (our own design around the observed values) ---------- */

static const setting_opt_t opts_play[] = {
    { "repeat_track",   0 },
    { "repeat_folder",  1 },
    { "repeat_all",     2 },
    { "shuffle",        3 },
};

static const setting_opt_t opts_screen_off[] = {
    { "off",  0 },
    { "10",  10 },
    { "30",  30 },   /* observed default */
    { "60",  60 },
    { "120",120 },
};

static const setting_opt_t opts_auto_off[] = {
    { "off",  0 },
    { "5",    5 },
    { "15",  15 },   /* observed default */
    { "30",  30 },
    { "60",  60 },
};

static const setting_opt_t opts_usb[] = {
    { "ask",    0 },   /* observed default */
    { "charge", 1 },
    { "msc",    2 },
    { "dac",    3 },
};

static const setting_opt_t opts_resume[] = {
    { "off",   0 },
    { "folder",1 },   /* observed default */
    { "track", 2 },
};

static const setting_opt_t opts_off_on[] = {
    { "off", 0 },
    { "on",  1 },
};

static const setting_opt_t opts_cpu[] = {
    { "auto", 0 },   /* observed default */
    { "low",  1 },
    { "high", 2 },
};

/* BRNOMT-90: playback list options. */
static const setting_opt_t opts_shuffle[] = {
    { "off", 0 },
    { "on",  1 },
};

static const setting_opt_t opts_repeat[] = {
    { "off", 0 },
    { "all", 1 },
    { "one", 2 },
};

/* BRNOMT-67: play/pause fade duration in milliseconds (0 = immediate). */
static const setting_opt_t opts_fade[] = {
    { "off", 0 },
    { "150", 150 },
    { "300", 300 },
    { "500", 500 },
};

/* BRNOMT-106: ReplayGain mode. */
static const setting_opt_t opts_replaygain[] = {
    { "off",   0 },
    { "track", 1 },
    { "album", 2 },
    { "auto",  3 },
};

/* ---- the schema table (canonical key order) --------------------------- */

_Static_assert(sizeof(rechord_settings_t) < 65536, "offset is a uint16_t");

const setting_schema_t setting_schema[SETTING_KEY_COUNT] = {
    { "play",       offsetof(rechord_settings_t, play_mode), SETTING_KIND_ENUM,
      0, { .e = { opts_play, 4 } } },
    { "brightness", offsetof(rechord_settings_t, brightness), SETTING_KIND_INT,
      1, { .r = { 1, 10, 1 } } },
    { "screen_off", offsetof(rechord_settings_t, screen_off_s), SETTING_KIND_ENUM,
      0, { .e = { opts_screen_off, 5 } } },
    { "auto_off",   offsetof(rechord_settings_t, auto_off_min), SETTING_KIND_ENUM,
      0, { .e = { opts_auto_off, 5 } } },
    { "usb",        offsetof(rechord_settings_t, usb_mode), SETTING_KIND_ENUM,
      0, { .e = { opts_usb, 4 } } },
    { "resume",     offsetof(rechord_settings_t, resume_mode), SETTING_KIND_ENUM,
      1, { .e = { opts_resume, 3 } } },
    { "strip",      offsetof(rechord_settings_t, strip), SETTING_KIND_ENUM,
      0, { .e = { opts_off_on, 2 } } },
    { "tags",       offsetof(rechord_settings_t, tags), SETTING_KIND_ENUM,
      0, { .e = { opts_off_on, 2 } } },
    { "cpu",        offsetof(rechord_settings_t, cpu_mode), SETTING_KIND_ENUM,
      0, { .e = { opts_cpu, 3 } } },
    { "volume",     offsetof(rechord_settings_t, volume_db), SETTING_KIND_INT,
      1, { .r = { -91, 0, 1 } } },   /* -91 = -inf (vol_range.h) */
    { "browse",     offsetof(rechord_settings_t, browse), SETTING_KIND_STR,
      0, { .s = { RECHORD_BROWSE_PATH_MAX } } },
    { "cursor",     offsetof(rechord_settings_t, cursor), SETTING_KIND_INT,
      0, { .r = { 0, 9999, 1 } } },
    { "shuffle",     offsetof(rechord_settings_t, shuffle), SETTING_KIND_ENUM,
      1, { .e = { opts_shuffle, 2 } } },
    { "repeat_mode", offsetof(rechord_settings_t, repeat_mode), SETTING_KIND_ENUM,
      1, { .e = { opts_repeat, 3 } } },
    { "fade",        offsetof(rechord_settings_t, fade_ms), SETTING_KIND_ENUM,
      1, { .e = { opts_fade, 4 } } },
    { "replaygain",  offsetof(rechord_settings_t, replaygain_mode), SETTING_KIND_ENUM,
      1, { .e = { opts_replaygain, 4 } } },
};

int settings_visible_count(void)
{
    int i, n = 0;

    for (i = 0; i < SETTING_KEY_COUNT; i++)
        if (setting_schema[i].visible)
            n++;
    return n;
}

const setting_schema_t *settings_visible_at(int index)
{
    int i, n = 0;

    if (index < 0)
        return NULL;
    for (i = 0; i < SETTING_KEY_COUNT; i++) {
        if (!setting_schema[i].visible)
            continue;
        if (n++ == index)
            return &setting_schema[i];
    }
    return NULL;
}

/* ---- helpers ----------------------------------------------------------- */

static int *field_int(const setting_schema_t *sch, rechord_settings_t *s)
{
    return (int *)((char *)s + sch->offset);
}

void settings_view_defaults(rechord_settings_t *s)
{
    if (s == NULL)
        return;
    memset(s, 0, sizeof *s);   /* deterministic padding for struct compares */

    /* observed on-device values (docs/re/refcfw-analysis.md §6c) */
    s->play_mode = 0;      /* repeat_track */
    s->brightness = 8;
    s->screen_off_s = 30;
    s->auto_off_min = 5;    /* standby auto-off (ReChord default) */
    s->usb_mode = 0;       /* ask */
    s->resume_mode = 1;    /* folder */
    s->strip = 0;          /* off */
    s->tags = 1;           /* on */
    s->cpu_mode = 0;       /* auto */
    s->volume_db = -30;    /* BRNOMT-95: same default as settings.c */
    memset(s->browse, 0, sizeof s->browse);   /* whole buffer: no stale tail */
    s->cursor = 0;
    s->shuffle = 0;        /* off */
    s->repeat_mode = 0;    /* off */
    s->fade_ms = 300;      /* BRNOMT-67: 300 ms play/pause fade */
    s->theme[0] = '\0';    /* no explicit choice: boot uses Mono */
    s->theme_opts[0] = '\0'; /* no per-theme option selections yet */
    s->replaygain_mode = 3; /* BRNOMT-106: auto (shuffle->track, album->album) */
    s->vol_orient = VOL_ORIENT_NORMAL;
    s->hold_vol = HOLD_VOL_SKIP;
    s->dac_filter = 0;      /* Fast-Min = the 0x02 bring-up value */
    s->bt_level = 1;        /* Louder = the wired level ReChord always sent */
    s->hp_gain = 0;         /* AP30: low gain (1 V full scale) */
    s->files_sort = 1;      /* Files A-Z */
    s->hide_dot = 1;        /* hide .Trashes, .Spotlight-V100, ._* ... */
    s->vol_pct = 0;         /* volume in dB */
    s->vol_step = 1;        /* 1 dB per wheel / key step */
    s->batt_show = 0;       /* battery icon and percentage */
    s->scrobble = 0;        /* no /.scrobbler.log */
    s->clock_bar = 1;       /* time in the title row once the clock is set */
    s->lr_page = 0;         /* D-pad Right opens, Left does nothing, in lists */
}

static void cycle_enum(const setting_schema_t *sch, rechord_settings_t *s,
                       int dir)
{
    const setting_opt_t *opts = sch->u.e.opts;
    int count = sch->u.e.count;
    int cur = *field_int(sch, s);
    int i, idx = 0;

    for (i = 0; i < count; i++) {
        if (opts[i].value == cur) {
            idx = i;
            break;
        }
    }
    idx = (idx + dir) % count;
    if (idx < 0)
        idx += count;
    *field_int(sch, s) = opts[idx].value;
}

static void cycle_int(const setting_schema_t *sch, rechord_settings_t *s,
                      int dir)
{
    int v = *field_int(sch, s) + dir * sch->u.r.step;
    int min = sch->u.r.min;
    int max = sch->u.r.max;

    while (v > max)
        v = min + (v - max - 1);   /* wrap into range */
    while (v < min)
        v = max - (min - v - 1);
    *field_int(sch, s) = v;
}

void settings_cycle(const setting_schema_t *sch, rechord_settings_t *s,
                    int dir)
{
    if (sch == NULL || s == NULL)
        return;
    switch (sch->kind) {
    case SETTING_KIND_ENUM:
        cycle_enum(sch, s, dir);
        break;
    case SETTING_KIND_INT:
        cycle_int(sch, s, dir);
        break;
    case SETTING_KIND_STR:
        /* strings have no cycle: clear (reset to empty) */
        ((char *)s + sch->offset)[0] = '\0';
        break;
    }
}

void settings_format(const setting_schema_t *sch, const rechord_settings_t *s,
                     char *buf, int cap)
{
    if (buf == NULL || cap <= 0)
        return;
    buf[0] = '\0';
    if (sch == NULL || s == NULL)
        return;

    switch (sch->kind) {
    case SETTING_KIND_ENUM: {
        const setting_opt_t *opts = sch->u.e.opts;
        int cur = *(const int *)((const char *)s + sch->offset);
        int i;

        snprintf(buf, (size_t)cap, "??");
        for (i = 0; i < sch->u.e.count; i++) {
            if (opts[i].value == cur) {
                snprintf(buf, (size_t)cap, "%s", opts[i].text);
                break;
            }
        }
        break;
    }
    case SETTING_KIND_INT:
        snprintf(buf, (size_t)cap, "%d",
                 *(const int *)((const char *)s + sch->offset));
        break;
    case SETTING_KIND_STR:
        snprintf(buf, (size_t)cap, "%s", (const char *)s + sch->offset);
        break;
    }
}

const setting_schema_t *settings_schema_find(const char *name)
{
    int i;

    if (name == NULL)
        return NULL;
    for (i = 0; i < SETTING_KEY_COUNT; i++) {
        if (strcmp(setting_schema[i].name, name) == 0)
            return &setting_schema[i];
    }
    return NULL;
}


/* ---- storage <-> view adapters (see settings_schema.h) ---------------- */
#include <string.h>

/* Two-valued settings: view int <-> store text. A stored value that is
 * neither word reads as `def`. */
typedef struct {
    unsigned short view;
    const char *key, *t1, *t0;
    unsigned char def;
} pair_map_t;
#define PAIR(f, k, t1, t0, d) { offsetof(rechord_settings_t, f), k, t1, t0, d }
static const pair_map_t k_pairs[] = {
    PAIR(vol_orient, "vol_orient", "swapped", "normal", 0),
    PAIR(hold_vol,   "hold_vol",   "seek",    "skip",   0),
    PAIR(bt_level,   "bt_level",   "louder",  "standard", 1),
    PAIR(hp_gain,    "gain",       "high",    "low",    0),
    PAIR(files_sort, "sort",       "on",      "off",    1),
    PAIR(hide_dot,   "hidden",     "hide",    "show",   1),
    PAIR(vol_pct,    "vol_show",   "pct",     "db",     0),
    PAIR(scrobble,   "scrobble",   "on",      "off",    0),
    PAIR(clock_bar,  "clock",      "on",      "off",    1),
    PAIR(lr_page,    "lr",         "page",    "open",   0),
};
#define PAIR_COUNT (sizeof k_pairs / sizeof k_pairs[0])

void settings_view_from_store(const settings_t *in, rechord_settings_t *out)
{
    unsigned sz;

    settings_view_defaults(out);
    snprintf(out->theme, sizeof out->theme, "%s", in->theme);
    snprintf(out->theme_opts, sizeof out->theme_opts, "%s", in->theme_opts);
    for (unsigned i = 0; i < PAIR_COUNT; i++) {
        const pair_map_t *m = &k_pairs[i];
        const char *t = settings_field((settings_t *)in, m->key, &sz);

        *(int *)(void *)((char *)out + m->view) =
            strcmp(t, m->t1) == 0 ? 1 : strcmp(t, m->t0) == 0 ? 0 : m->def;
    }
    /* Named identifiers and the legacy 1..5 numbers both decode here. */
    out->dac_filter = dac_filter_index_from_text(in->dac_filter);
    out->vol_step = (strcmp(in->vol_step, "10") == 0) ? 10
                  : (strcmp(in->vol_step, "5") == 0) ? 5 : 1;
    out->batt_show = (strcmp(in->battery, "icon") == 0) ? 1
                   : (strcmp(in->battery, "pct") == 0) ? 2 : 0;
    /* Schema fields: ENUM text decodes through the option table; the timers
     * are ints in the store and are kept only if they are a listed option;
     * brightness is clamped; browse is copied. */
    for (int si = 0; si < SETTING_KEY_COUNT; si++) {
        const setting_schema_t *sc = &setting_schema[si];
        const char *f = settings_field((settings_t *)in, sc->name, &sz);
        int *dst = (int *)(void *)((char *)out + sc->offset);
        int iv;

        if (f == NULL)
            continue;
        if (strcmp(sc->name, "browse") == 0) {
            memset(dst, 0, RECHORD_BROWSE_PATH_MAX);
            snprintf((char *)dst, RECHORD_BROWSE_PATH_MAX, "%s", f);
            continue;
        }
        if (sz != 0) {
            *dst = 0;
            for (int i = 0; i < sc->u.e.count; i++)
                if (strcmp(sc->u.e.opts[i].text, f) == 0) { *dst = sc->u.e.opts[i].value; break; }
            continue;
        }
        iv = *(const int *)(const void *)f;
        if (sc->kind == SETTING_KIND_ENUM) {
            for (int i = 0; i < sc->u.e.count; i++)
                if (sc->u.e.opts[i].value == iv) { *dst = iv; break; }
            continue;
        }
        if (strcmp(sc->name, "brightness") == 0)
            iv = iv < 1 ? 1 : iv > 10 ? 10 : iv;
        *dst = iv;
    }
}

void settings_view_to_store(const rechord_settings_t *in, settings_t *out)
{
    unsigned sz;

    settings_defaults(out);
    snprintf(out->theme, sizeof out->theme, "%s", in->theme);
    snprintf(out->theme_opts, sizeof out->theme_opts, "%s", in->theme_opts);
    for (unsigned i = 0; i < PAIR_COUNT; i++) {
        const pair_map_t *m = &k_pairs[i];

        strcpy((char *)settings_field(out, m->key, &sz),
               *(const int *)(const void *)((const char *)in + m->view) ? m->t1 : m->t0);
    }
    snprintf(out->dac_filter, sizeof out->dac_filter, "%s",
             dac_filter_get(in->dac_filter)->config);
    snprintf(out->vol_step, sizeof out->vol_step, "%d", in->vol_step);
    strcpy(out->battery, in->batt_show == 1 ? "icon" : in->batt_show == 2 ? "pct" : "both");
    for (int si = 0; si < SETTING_KEY_COUNT; si++) {
        const setting_schema_t *sc = &setting_schema[si];
        const int *src = (const int *)(const void *)((const char *)in + sc->offset);
        char *f = (char *)settings_field(out, sc->name, &sz);

        if (f == NULL)
            continue;
        if (strcmp(sc->name, "browse") == 0) {
            snprintf(f, sz, "%s", (const char *)src);
        } else if (sz == 0) {
            *(int *)(void *)f = *src;     /* ints: the view value is the value */
        } else {
            const char *txt = sc->u.e.count > 0 ? sc->u.e.opts[0].text : "";

            for (int i = 0; i < sc->u.e.count; i++)
                if (sc->u.e.opts[i].value == *src) { txt = sc->u.e.opts[i].text; break; }
            snprintf(f, sz, "%s", txt);
        }
    }
}
