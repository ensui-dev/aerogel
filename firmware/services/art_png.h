/*
 * art_png.h -- PNG album covers (AP30). A PNG cover is decoded ONCE and its
 * 112x112 thumbnail is kept in /.rechord/ARTCACHE; showing a cached cover is
 * a plain read. The decode runs on core A (png_a.ovl, art_png_a.c), a slice
 * per AP loop pass, also while a track plays. Interlaced PNGs, scanlines over
 * 16 KiB and a card without png_a.ovl go to Core B (png.bin,
 * firmware/ovl/png), which needs its work buffer and so waits until nothing
 * plays.
 *
 * Code lives in aerogel.apx: callers check apx_ok() first.
 */
#ifndef RECHORD_SERVICES_ART_PNG_H
#define RECHORD_SERVICES_ART_PNG_H

#include <stdint.h>

/* The thumbnail of the PNG at [off, off+len) of `path` into `dst`: from the
 * cache, else decoded and cached. 0 = ok; < 0 = none yet (decoding on core
 * A, or waiting for Core B; art_png_reload() reports when it is there) or
 * the PNG failed. */
int art_png_get(const char *path, uint32_t off, uint32_t len, uint16_t *dst);

/* Library index (media_scan.c), per new file: decode its PNG cover into the
 * cache unless already there, so covers are ready before the album is
 * played. Waits for a core A decode; Core B decodes only while nothing
 * plays. Never fails the scan. */
void art_png_index(const char *path);

/* Called every AP loop pass: runs a slice of a core A decode. 1 once: a
 * decode finished, a cover is waiting for playback to stop (pending), or the
 * index overwrote the shown thumbnail; the UI reloads the cover. `idle` = the
 * player is stopped. */
int art_png_reload(int idle);

/* The cover cache (art_png.c), also written by png_a.ovl. */
#define ART_PNG_CACHE  RECHORD_DIR "/ARTCACHE"
#define ART_PNG_MAGIC  0x31475041u      /* "APG1": slot header word 0 */

/* ---- png_a.ovl (art_png_a.c), loaded on demand by art_png.c ------------- */
#define PNGA_OVL_PATH  "/Internal/.rechord/png_a.ovl"
#define PNGA_OVL_MAGIC 0x41474E50u      /* "PNGA" */
#define PNGA_MORE      (-1)

/* Start decoding the PNG at `off` of `path` (cache `key`) into the ARTCACHE
 * slot at byte `slot_off`: reads the PNG header and clears the slot header.
 * Ends the decode of another key; the same key goes on. 0 = decoding, else
 * ART_ERR_* (ART_ERR_SIZE: interlaced, a scanline over 16 KiB, or a key
 * that failed here before: Core B's job). */
int pnga_start(const char *path, uint32_t off, uint32_t key, uint32_t slot_off);

/* Decode for about `ms` milliseconds: PNGA_MORE = not finished, 1 = the
 * cover is cached now, 0 = nothing to do (or it failed). */
int pnga_run(unsigned ms);

#endif
