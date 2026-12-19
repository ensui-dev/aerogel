/*
 * settings.c — parser/serializer for the "\RECHORD.CFG" settings schema.
 *
 * Written from the documented FORMAT FACTS only (docs/re/refcfw-analysis.md):
 * key=value lines, '#' comments, unknown keys ignored. No third-party code is
 * used or paraphrased; this is a fresh implementation of the documented
 * on-disk format.
 *
 * Parser tolerance rules:
 *   - blank lines and lines whose first non-space char is '#' are skipped,
 *   - a key is the text before the first '=', trimmed of surrounding spaces,
 *   - a value is the rest of the line, trimmed of spaces and trailing CR,
 *   - lines without '=' are ignored,
 *   - unknown keys are ignored,
 *   - invalid integers keep the previous (default) value,
 *   - values longer than their field are truncated to fit (NUL-terminated).
 */
#include "settings.h"

#include <stddef.h>
#include <string.h>

/* Line scratch for streaming parse. */
#define SETTINGS_LINE_MAX 128

/* Copy src into dst (capacity cap), truncating safely. */
static void copy_value(char *dst, unsigned long cap, const char *src)
{
    unsigned long n;

    if (cap == 0) {
        return;
    }
    n = (unsigned long)strlen(src);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* Strict decimal parse: optional sign, digits only, whole string consumed.
 * Returns 0 on success, -1 on malformed input. */
static int parse_int(const char *s, int *out)
{
    long v = 0;
    int neg = 0;
    int any = 0;

    if (s == NULL || out == NULL) {
        return -1;
    }
    if (*s == '-') {
        neg = 1;
        s++;
    } else if (*s == '+') {
        s++;
    }
    while (*s >= '0' && *s <= '9') {
        if (v > (0x7FFFFFFFL - 9) / 10) {
            return -1;          /* overflow guard (works on 32-bit long too) */
        }
        v = v * 10 + (*s - '0');
        s++;
        any = 1;
    }
    if (!any || *s != '\0') {
        return -1;
    }
    *out = neg ? (int)-v : (int)v;
    return 0;
}

/* Trim leading/trailing spaces, tabs and CR in place; returns trimmed start. */
static char *trim(char *s)
{
    char *end;

    while (*s == ' ' || *s == '\t' || *s == '\r') {
        s++;
    }
    end = s + strlen(s);
    while (end > s &&
           (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) {
        end--;
    }
    *end = '\0';
    return s;
}

/* Every key, in file order: parsing and writing both walk this table. size is
 * the text field's capacity (longer values are truncated), 0 = an int.
 * dac_filter is kept verbatim (named identifiers and the legacy 1..5 numbers
 * are both valid, settings_schema.c decodes them), and so is theme_opts (the
 * theme module owns its "<id>:<digits>;..." format). */
typedef struct {
    const char *key;
    unsigned short off, size;
} cfg_key_t;
#define K_STR(k, f) { k, offsetof(settings_t, f), sizeof(((settings_t *)0)->f) }
#define K_INT(k, f) { k, offsetof(settings_t, f), 0 }
static const cfg_key_t k_keys[] = {
    K_STR("play", play),
    K_INT("brightness", brightness),
    K_INT("screen_off", screen_off_min),
    K_INT("auto_off", auto_off_min),
    K_STR("usb", usb),
    K_STR("resume", resume),
    K_STR("strip", strip),
    K_STR("tags", tags),
    K_STR("cpu", cpu),
    K_INT("volume", volume),
    K_STR("browse", browse),
    K_INT("cursor", cursor),
    K_STR("shuffle", shuffle),
    K_STR("repeat_mode", repeat_mode),
    K_STR("fade", fade),
    K_STR("theme", theme),
    K_STR("replaygain", replaygain),
    K_STR("vol_orient", vol_orient),
    K_STR("hold_vol", hold_vol),
    K_STR("dac_filter", dac_filter),
    K_STR("bt_level", bt_level),
    K_STR("gain", gain),
    K_STR("hidden", hidden),
    K_STR("sort", sort),
    K_STR("vol_show", vol_show),
    K_STR("vol_step", vol_step),
    K_STR("battery", battery),
    K_STR("scrobble", scrobble),
    K_STR("clock", clock),
    K_STR("lr", lr),
    K_STR("theme_opts", theme_opts),
};
#define KEY_COUNT (sizeof k_keys / sizeof k_keys[0])

/* Store one value into k_keys[i]'s field, as a config line would. */
static void set_key(settings_t *s, unsigned i, const char *val)
{
    char *field = (char *)s + k_keys[i].off;

    if (k_keys[i].size == 0)
        (void)parse_int(val, (int *)(void *)field);
    else
        copy_value(field, k_keys[i].size, val);
}

/* Defaults = the documented sample configuration, except auto_off: the
 * standby timer defaults to 5 min instead of the sample's 15. One entry per
 * k_keys row, in the same order; NULL = 0 / empty. */
static const char *const k_defaults[] = {
    "repeat_track",   /* play */
    "8",              /* brightness */
    "30",             /* screen_off */
    "5",              /* auto_off: standby auto-off (ReChord default) */
    "ask",            /* usb */
    "folder",         /* resume */
    "off",            /* strip */
    "on",             /* tags */
    "auto",           /* cpu */
    "-30",            /* volume: BRNOMT-95, a fresh cfg must not start loud */
    NULL,             /* browse */
    NULL,             /* cursor */
    "off",            /* shuffle */
    "off",            /* repeat_mode */
    "300",            /* fade: BRNOMT-67, 150/300/500 ms, off=0 */
    NULL,             /* theme: empty, boot uses Mono */
    "auto",           /* replaygain: BRNOMT-106, off/track/album/auto */
    "normal",         /* vol_orient: BRNOMT-107, normal/swapped */
    "skip",           /* hold_vol: BRNOMT-107, skip/seek */
    "fast_lin",       /* dac_filter: 0x02, the bring-up default */
    "louder",         /* bt_level: wired level = ReChord's old behaviour */
    "low",            /* gain: AP30 headphone gain, low/high */
    "hide",           /* hidden: dot-named entries in lists, hide/show */
    "on",             /* sort: Files A-Z (folder_sort.h), on/off */
    "db",             /* vol_show: volume shown as db / pct */
    "1",              /* vol_step: dB per wheel / key step, 1 / 5 / 10 */
    "both",           /* battery: title row battery, both/icon/pct */
    "off",            /* scrobble: /.scrobbler.log, off/on */
    "on",             /* clock: time in the title row once set, on/off */
    "open",           /* lr: D-pad Right in lists, open / page */
    NULL,             /* theme_opts */
};
_Static_assert(sizeof k_defaults / sizeof k_defaults[0] == KEY_COUNT,
               "k_defaults: one entry per k_keys row");

void settings_defaults(settings_t *s)
{
    if (s == NULL) {
        return;
    }
    memset(s, 0, sizeof(*s));
    for (unsigned i = 0; i < KEY_COUNT; i++)
        if (k_defaults[i] != NULL)
            set_key(s, i, k_defaults[i]);
}

/* Apply one "key=value" line. Returns 1 if a known key was applied,
 * 0 if the line was ignored. */
static int parse_line(char *line, settings_t *s)
{
    char *eq;
    char *key;
    char *val;

    key = trim(line);
    if (key[0] == '\0' || key[0] == '#') {
        return 0;
    }
    eq = strchr(key, '=');
    if (eq == NULL) {
        return 0;
    }
    *eq = '\0';
    val = trim(eq + 1);
    key = trim(key);            /* re-trim: " key " before '=' */

    for (unsigned i = 0; i < KEY_COUNT; i++) {
        if (strcmp(key, k_keys[i].key) != 0)
            continue;
        set_key(s, i, val);
        return 1;
    }
    return 0;                   /* unknown key: ignored by design */
}

void *settings_field(settings_t *s, const char *key, unsigned *size)
{
    for (unsigned i = 0; i < KEY_COUNT; i++)
        if (strcmp(key, k_keys[i].key) == 0) {
            *size = k_keys[i].size;
            return (char *)s + k_keys[i].off;
        }
    return NULL;
}

int settings_parse_text(const char *text, settings_t *s)
{
    char line[SETTINGS_LINE_MAX];
    unsigned long n = 0;
    int skipping = 0;           /* over-long line: skip tail, parse nothing */

    if (text == NULL || s == NULL) {
        return SETTINGS_ERR_ARG;
    }
    for (;;) {
        char ch = *text;
        if (ch != '\0' && ch != '\n') {
            if (n < sizeof(line) - 1) {
                line[n++] = ch;
            } else {
                skipping = 1;   /* line too long: ignore it entirely */
            }
        } else {
            line[n] = '\0';
            if (!skipping) {
                (void)parse_line(line, s);
            }
            n = 0;
            skipping = 0;
            if (ch == '\0') {
                break;
            }
        }
        if (ch != '\0') {
            text++;
        }
    }
    return SETTINGS_OK;
}

/* The I/O halves of the service live next to their backend:
 *   settings_fs.c    — host/tools: whole-file read/write through fs.h
 *   settings_store.c — target: read + in-place rewrite of the preallocated
 *                      /.rechord/rechord.cfg (no FAT metadata writes).
 * Keeping the parser here means both backends share one format. */

/* Absolute value that is safe for INT_MIN. */
static unsigned long abs_int(int v)
{
    return (v < 0) ? (unsigned long)(-(long)(v + 1)) + 1UL : (unsigned long)v;
}

/* Append "text" to *pos within buf; keeps *pos <= cap. Returns 0 on success. */
static int emit(char *buf, unsigned long cap, unsigned long *pos,
                const char *text)
{
    unsigned long n = (unsigned long)strlen(text);

    if (*pos + n + 1 > cap) {
        return -1;
    }
    memcpy(buf + *pos, text, n);
    *pos += n;
    buf[*pos] = '\0';
    return 0;
}

static int emit_int(char *buf, unsigned long cap, unsigned long *pos, int v)
{
    char digits[16];
    unsigned long u = abs_int(v);
    int i = (int)sizeof(digits) - 1;

    digits[i] = '\0';
    do {
        digits[--i] = (char)('0' + (u % 10UL));
        u /= 10UL;
    } while (u != 0 && i > 0);
    if (v < 0) {
        digits[--i] = '-';
    }
    return emit(buf, cap, pos, &digits[i]);
}

int settings_serialize_text(const settings_t *s, char *buf, unsigned long cap)
{
    unsigned long pos = 0;

    if (s == NULL || buf == NULL || cap == 0) {
        return SETTINGS_ERR_ARG;
    }
    buf[0] = '\0';

    /* Comment header (cosmetic; parsers must ignore it). */
    if (emit(buf, cap, &pos,
             "# RECHORD.CFG - ReChord settings\n"
             "# key=value, one per line. Unknown keys are ignored.\n") != 0) {
        return SETTINGS_ERR_FULL;
    }

    for (unsigned i = 0; i < KEY_COUNT; i++) {
        const char *field = (const char *)s + k_keys[i].off;

        if (emit(buf, cap, &pos, k_keys[i].key) != 0 ||
            emit(buf, cap, &pos, "=") != 0 ||
            (k_keys[i].size == 0
                 ? emit_int(buf, cap, &pos, *(const int *)(const void *)field)
                 : emit(buf, cap, &pos, field)) != 0 ||
            emit(buf, cap, &pos, "\n") != 0)
            return SETTINGS_ERR_FULL;
    }
    return (int)pos;
}
