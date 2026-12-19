/*
 * png_host.c -- run ovl_png.c on the host: decode a PNG at a file offset and
 * write the 112x112 RGB565 thumbnail as raw little-endian words.
 *
 *   png_host <file> <offset> <out.raw>      exit 0 = decoded, else ART_ERR_*
 *
 * Built with -DOVL_HOST; png_check.py drives it and compares the output
 * with a Pillow reference. With -DPNG_CORE_A as well it is the core A
 * decoder (services/art_png_a.c): the thumbnail arrives in bands and the
 * decode runs in slices of 1..700 bytes, which exercises the resumable
 * inflater (png_check.py --core-a).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ovl_abi.h"

int png_decode(codec_io_t *io, long off);
const uint16_t *png_pixels(void);
uint32_t png_width(void);
uint32_t png_height(void);

#ifdef PNG_CORE_A
#define PNG_MORE (-1)
int png_begin(codec_io_t *io, long off);
int png_step(uint32_t budget);

static uint16_t s_thumb[OVL_ART_SIDE * OVL_ART_SIDE];

int png_band(uint32_t row0, const uint16_t *px, uint32_t rows)
{
    if (row0 + rows > OVL_ART_SIDE)
        return -1;
    memcpy(&s_thumb[row0 * OVL_ART_SIDE], px, rows * OVL_ART_SIDE * 2u);
    return 0;
}

static int decode_sliced(codec_io_t *io, long off)
{
    uint32_t seed = 12345u;
    int rc = png_begin(io, off);

    while (rc == 0) {
        seed = seed * 1103515245u + 12345u;
        if ((rc = png_step(1u + (seed >> 16) % 700u)) != PNG_MORE)
            break;
        rc = 0;
    }
    return rc;
}
#endif

static long f_read(void *ctx, void *buf, long len)
{
    /* Short reads like the file ring: at most 1500 bytes per call. */
    if (len > 1500)
        len = 1500;
    return (long)fread(buf, 1, (size_t)len, (FILE *)ctx);
}

static long f_seek(void *ctx, long off)
{
    return fseek((FILE *)ctx, off, SEEK_SET) == 0 ? off : -1;
}

int main(int argc, char **argv)
{
    codec_io_t io = { 0 };
    FILE *f, *o;
    int rc;

    if (argc != 4)
        return 100;
    f = fopen(argv[1], "rb");
    if (f == 0)
        return 101;
    io.ctx = f;
    io.read = f_read;
    io.seek = f_seek;
#ifdef PNG_CORE_A
    rc = decode_sliced(&io, strtol(argv[2], 0, 0));
#else
    rc = png_decode(&io, strtol(argv[2], 0, 0));
#endif
    fclose(f);
    printf("%ux%u rc %d\n", (unsigned)png_width(), (unsigned)png_height(), rc);
    if (rc != 0)
        return rc;
    o = fopen(argv[3], "wb");
    if (o == 0)
        return 102;
#ifdef PNG_CORE_A
    fwrite(s_thumb, 2, OVL_ART_SIDE * OVL_ART_SIDE, o);
#else
    fwrite(png_pixels(), 2, OVL_ART_SIDE * OVL_ART_SIDE, o);
#endif
    fclose(o);
    return 0;
}
