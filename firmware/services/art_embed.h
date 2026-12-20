/*
 * art_embed.h — cover art read from the track itself (FLAC PICTURE, JPEG),
 * decoded on the device. Takes precedence over ARTPACK.BIN.
 */
#ifndef RECHORD_SERVICES_ART_EMBED_H
#define RECHORD_SERVICES_ART_EMBED_H

#include <stdint.h>

#define ART_EMBED_SIDE 112

/* Look up the cover of `path`: 0 = shown now (art_embed_pixels()), 1 = a
 * JPEG being decoded in slices (art_jpg.h: art_jpg_run() says when it is
 * done; look it up again then), < 0 = none / unsupported. */
int art_embed_load(const char *path);
void art_embed_clear(void);
int art_embed_ok(void);
/* ART_EMBED_SIDE x ART_EMBED_SIDE RGB565 rows, or NULL when none. */
const uint16_t *art_embed_pixels(void);

#define ART_PIC_JPEG 1
#define ART_PIC_PNG  2

/* Where the track's embedded cover is: ART_PIC_* with *off / *len, or -1. */
int art_embed_locate(const char *path, uint32_t *off, uint32_t *len);
/* 4 bytes from the middle of the PNG the last lookup found (0 = none): part
 * of an embedded PNG's cache key, so two covers of the same byte length in
 * one folder do not share a cache slot (cover.png / folder.png: no part). */
extern uint32_t art_embed_sig;
/* The thumbnail buffer as scratch (the index decodes PNG covers into it);
 * drops the shown cover. */
uint16_t *art_embed_buf(void);

#endif /* RECHORD_SERVICES_ART_EMBED_H */
