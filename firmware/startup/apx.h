/*
 * apx.h -- Aerogel extension code loaded from the SD card.
 *
 * The AP30's code windows are full, so features that do not have to work
 * before the card is mounted (games, playlists, the quick-settings extras)
 * are linked to run from AP RAM at APX_BASE (the free span above .bss) and
 * shipped as /.rechord/aerogel.apx. The installer's SD step copies it.
 *
 * apx_load() runs at every card mount (crash_arm) until it succeeds; the
 * file must match this firmware build exactly (CRC patched in by
 * ap30/tools/build.sh), so a card from another release is refused instead of
 * running foreign code. Callers check apx_ok() before using anything in it.
 */
#ifndef AEROGEL_APX_H
#define AEROGEL_APX_H

#include <stdint.h>

#define APX_BASE   0x03041400u
#define APX_BYTES  0x0000EC00u          /* to 0x03050000 (firmware_ap30.ld) */
#define APX_MAGIC  0x58504141u          /* "AAPX" */
#define APX_PATH   "/Internal/.rechord/aerogel.apx"

typedef struct {
    uint32_t magic;
    uint32_t load_end;                  /* absolute: end of the file image */
    uint32_t bss_end;                   /* absolute: end of zeroed data    */
    uint32_t crc;                       /* CRC-32 of the bytes after this  */
} apx_hdr_t;

extern unsigned char g_apx_ok;
static inline int apx_ok(void) { return g_apx_ok; }

int apx_load(void);                     /* 0 = loaded (or already) */

/* Read the image file `path` (want bytes, an apx_hdr_t first) to `base` and
 * check it: magic, load_end == base + want, and the CRC of the bytes after the
 * header against `crc` (patched into the firmware by build.sh). 0 = loaded,
 * -1 missing, -2 wrong file. Used for aerogel.apx and sort.ovl. */
int apx_image_load(const char *path, uint8_t *base, uint32_t want,
                   uint32_t magic, uint32_t crc);

/* Shown when a feature needs the file: a short message and a key. */
void apx_missing(void);

#endif
