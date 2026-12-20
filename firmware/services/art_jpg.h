/*
 * art_jpg.h -- JPEG covers decoded in slices from the AP loop (AP30), so a
 * track change never waits for its cover: art_embed.c starts the decode
 * (headers only), the screen is drawn at once without a cover, and
 * art_jpg_run() decodes a few milliseconds per loop pass until the
 * thumbnail is complete. A decode for a track that is no longer the current
 * one is dropped, never queued.
 *
 * The decoder lives in aerogel.apx: callers check apx_ok() first.
 */
#ifndef RECHORD_SERVICES_ART_JPG_H
#define RECHORD_SERVICES_ART_JPG_H

#include <stdint.h>

#include "fs.h"

/* Start decoding the JPEG at [off, off+len) of the open file `f` into
 * out[ART_EMBED_SIDE^2], as the cover of `track`. Reads the headers now (f
 * stays open, the caller closes it). 0 = out[] is complete (from the cover
 * cache, ARTCACHE, where every finished decode is stored), 1 = decoding,
 * < 0 = JPG_ERR_* (not a JPEG this decoder does). */
int art_jpg_start(fs_file_t *f, const char *track, uint32_t off,
                  uint32_t len, uint16_t *out);

/* For a cover lookup of `track`: 1 = its thumbnail is complete in `out`,
 * 2 = it is being decoded, 0 = neither (any other decode is dropped). */
int art_jpg_ready(const char *track);

/* Drop the decode and the finished thumbnail (`out` is reused). A decode
 * that was running logs "art: jpg rc 1": dropped unfinished. */
void art_jpg_cancel(void);

/* Called every AP loop pass: decodes for about `ms` milliseconds. 1 once a
 * thumbnail is complete (the UI looks the cover up again and finds it). */
int art_jpg_run(unsigned ms);

#endif
