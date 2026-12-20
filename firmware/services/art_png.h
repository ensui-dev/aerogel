/*
 * art_png.h -- PNG album covers (AP30). The AP cannot inflate PNG data (no
 * RAM for the 32 KiB window), so a PNG cover is decoded ONCE on Core B
 * (png.bin, firmware/ovl/png) while nothing plays, and its 112x112 thumbnail
 * is kept in /.rechord/ARTCACHE. Showing a cached cover is a plain read.
 *
 * Code lives in aerogel.apx: callers check apx_ok() first.
 */
#ifndef RECHORD_SERVICES_ART_PNG_H
#define RECHORD_SERVICES_ART_PNG_H

#include <stdint.h>

/* The cover cache, shared with JPEG covers (art_jpg.c, which stores its
 * finished thumbnails there the way art_png.c does): ART_CACHE_SLOT_BYTES
 * per slot, the 112x112 pixels, then { ART_CACHE_MAGIC, key }.
 * art_png_probe(): 1 = `key` cached (pixels read into dst when dst !=
 * NULL), 0 = not cached (*slot = where to store it), -1 = no cache file. */
#define ART_CACHE_PATH       RECHORD_DIR "/ARTCACHE"
#define ART_CACHE_MAGIC      0x31475041u
#define ART_CACHE_SLOT_BYTES 25600u
int art_png_probe(uint32_t key, uint32_t *slot, uint16_t *dst);

/* The thumbnail of the PNG at [off, off+len) of `path` into `dst`: from the
 * cache, else decoded on Core B now (then cached). 0 = ok; < 0 = none yet
 * (a track is playing: art_png_pending() turns on and the decode happens
 * once playback stops) or the PNG failed. */
int art_png_get(const char *path, uint32_t off, uint32_t len, uint16_t *dst);

/* Library index (media_scan.c), per new file: decode its PNG cover into the
 * cache unless already there, so covers are ready before the album is
 * played. Only while nothing plays; never fails the scan. */
void art_png_index(const char *path);

/* 1 once: a cover is waiting for playback to stop (pending), or the index
 * overwrote the shown thumbnail; the UI reloads the cover. `idle` = the
 * player is stopped. */
int art_png_reload(int idle);

#endif
