/*
 * settings.h — ReChord settings service: the key=value "\RECHORD.CFG" schema.
 *
 * Format (drop-in compatible with the documented on-device config format):
 *   - plain text, one "key=value" per line,
 *   - lines starting with '#' are comments, blank lines are ignored,
 *   - unknown keys are ignored on load (forward compatibility),
 *   - CRLF and LF line endings both accepted.
 *
 * The keys (fixed schema, stable order on save):
 *   play, brightness, screen_off, auto_off, usb, resume,
 *   strip, tags, cpu, volume, browse, cursor, shuffle, repeat_mode,
 *   fade, theme, replaygain, vol_orient, hold_vol, dac_filter, bt_level,
 *   theme_opts (per-theme option selections, e.g. "glifo:10;")
 *
 * API contract (other modules code against exactly this):
 *   settings_load   — read and parse \RECHORD.CFG into a settings_t
 *   settings_save   — serialize a settings_t back to \RECHORD.CFG
 *   settings_defaults — fill sane default values
 */
#ifndef RECHORD_SERVICES_SETTINGS_H
#define RECHORD_SERVICES_SETTINGS_H

typedef struct { char play[16]; int brightness; int screen_off_min; int auto_off_min; char usb[8]; char resume[8]; char strip[8]; char tags[8]; char cpu[8]; int volume; char browse[64]; int cursor; char shuffle[8]; char repeat_mode[8]; char fade[8]; char theme[32]; char replaygain[8]; char vol_orient[8]; char hold_vol[8]; char dac_filter[16]; char bt_level[12]; char theme_opts[96]; char gain[8]; char hidden[8]; char sort[4]; char vol_show[4]; char vol_step[4]; char battery[8]; char scrobble[4]; char clock[4]; char lr[8]; } settings_t;

/* Config file location: the internal eMMC volume, in the user-visible
 * .rechord folder (BRNOMT-71). Plain text, so it can be edited/copied from a
 * PC; on the target it is rewritten IN PLACE (no FAT-table writes) by
 * settings_store.c. Override at compile time if a build needs another name. */
#ifndef SETTINGS_PATH
#define SETTINGS_PATH "/Internal/.rechord/rechord.cfg"
#endif

/* Return codes. */
#define SETTINGS_OK          0
#define SETTINGS_ERR_ARG   (-1)  /* NULL pointer argument */
#define SETTINGS_ERR_OPEN  (-2)  /* config file missing/unopenable; defaults applied */
#define SETTINGS_ERR_IO    (-3)  /* read or write failure */
#define SETTINGS_ERR_FULL  (-4)  /* serialization buffer too small */

/* Room for the whole serialized config + its NUL: the buffer size for every
 * read and write of the file (settings_store.c, settings_fs.c save, the
 * first-boot defaults in rechord_files.c). Every field at its maximum length
 * comes to 759 B; tests/test_settings_store.c serializes exactly that case,
 * so a new key or a longer field that no longer fits fails the test instead
 * of being cut off on load. */
#define SETTINGS_TEXT_MAX 768

/* Read SETTINGS_PATH and fill *s. Unknown keys and malformed lines are
 * ignored. On any failure *s still holds defaults, so callers can always use
 * the struct. Returns SETTINGS_OK or an error code. */
int settings_load(settings_t *s);

/* Write *s to SETTINGS_PATH (create/truncate), all keys in schema order with a
 * short comment header. The schema table covers 16 keys; theme and the two
 * controls keys are stored in this struct as well and serialized alongside it.
 * Returns SETTINGS_OK or an error code. */
int settings_save(const settings_t *s);

/* Fill *s with default values (the documented sample configuration). */
void settings_defaults(settings_t *s);

/* Helpers (pure, no I/O) — used by the UI and by host tests. */
int settings_parse_text(const char *text, settings_t *s);      /* 0 or ERR */
/* The store field for `key`: its address in `s` and *size = its text capacity
 * (0 = an int field). NULL for an unknown key. */
void *settings_field(settings_t *s, const char *key, unsigned *size);

int settings_serialize_text(const settings_t *s, char *buf,
                            unsigned long cap);                /* length or ERR */

#endif /* RECHORD_SERVICES_SETTINGS_H */
