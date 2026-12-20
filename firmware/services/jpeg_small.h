/*
 * jpeg_small.h — tiny baseline JPEG decoder for cover art.
 *
 * Decodes straight to a square RGB565 thumbnail (centre crop) without ever
 * holding the full image: each 8x8 block goes through a reduced IDCT that
 * yields 1, 2 or 4 pixels per side (1/8, 1/4, 1/2 scale), and every output
 * pixel samples the scaled image. A 500x500 cover decodes at 1/4 (125 px)
 * and is fitted to the requested side.
 *
 * Supported: baseline / extended Huffman (SOF0, SOF1), 8-bit samples,
 * grayscale or YCbCr, sampling factors 1..2, restart intervals.
 * Progressive: first (DC-only) scan only, at 1/8 scale.
 * Not supported (returns JPG_ERR_UNSUPPORTED): other progressive layouts, arithmetic,
 * lossless, 12-bit, CMYK.
 *
 * Written from the JPEG specification (ITU-T T.81); no third-party code.
 */
#ifndef RECHORD_SERVICES_JPEG_SMALL_H
#define RECHORD_SERVICES_JPEG_SMALL_H

#include <stdint.h>

#define JPG_OK               0
#define JPG_ERR_DATA        -1   /* corrupt / truncated stream            */
#define JPG_ERR_UNSUPPORTED -2   /* valid JPEG this decoder does not do   */
#define JPG_ERR_ARG         -3
#define JPG_MORE             1   /* jpg_begin / jpg_step: more to do      */

/* Pull up to `n` bytes into `buf`; returns the count (0 = end of data). */
typedef int (*jpg_read_fn)(void *user, uint8_t *buf, int n);

/* Decode into out[side * side] (RGB565, rows top to bottom), in steps so the
 * caller can do other work in between: jpg_begin() reads the headers up to
 * the scan (JPG_MORE, or an error), then each jpg_step() decodes up to `mcus`
 * MCUs (JPG_MORE, JPG_OK = out[] is complete, or an error). One decode at a
 * time; jpg_begin() drops the last one. `rd` reads on from where the last
 * call stopped; `out` must stay valid until the end. */
int jpg_begin(jpg_read_fn rd, void *user, uint16_t *out, int side);
int jpg_step(int mcus);

/* JPG_AUX_BYTES that live with the decoder's state and that it never
 * touches (jpg_begin() leaves them too): the caller's, e.g. a file name or
 * a struct (word-aligned). */
#define JPG_AUX_BYTES 256
char *jpg_aux(void);

#endif /* RECHORD_SERVICES_JPEG_SMALL_H */
