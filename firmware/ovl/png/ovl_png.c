/*
 * ovl_png.c -- PNG cover decoder overlay for Core B (Aerogel, AP30).
 *
 * WHY here: PNG pixels are zlib (DEFLATE) data, and inflating needs the last
 * 32 KiB of output as history plus two scanlines. The AP has no RAM left for
 * that; Core B's overlay region (152 KiB) does, whenever no track plays.
 *
 * The AP (ipc_b_target.c ipc_b_art_png) loads png.bin, serves the file that
 * holds the picture (a FLAC/MP3 with an embedded PNG, or a cover.png) through
 * the A->B file ring, puts the PNG's file offset in ovl_art_ctl_t and sends
 * IPC_C_GAME with ARG = OVL_ID_PNG. This overlay decodes the image once,
 * box-filters it to OVL_ART_SIDE x OVL_ART_SIDE RGB565 (the same thumbnail
 * jpeg_small makes) and returns; the AP copies the pixels out and caches them
 * on the card, so a cover is decoded only once.
 *
 * Supported: every PNG colour type and bit depth, PLTE + tRNS, Adam7
 * interlace (point-sampled), alpha composited over black. Sizes: up to
 * PNG_MAX_W pixels wide (and ROW_MAX bytes per scanline), any height up to
 * PNG_MAX_H. Ancillary chunks are skipped; CRCs are not checked (a corrupt
 * stream fails in the inflater or shows as a wrong picture, never a crash).
 *
 * The inflater is written for this overlay: canonical Huffman decoding with a
 * 9-bit lookup table and a bit-serial fallback for longer codes.
 *
 * The same file is the core A decoder (PNG_CORE_A: services/art_png_a.c,
 * png_a.ovl): it decodes while a track plays, a slice at a time from the AP
 * loop (png_begin, then png_step until it stops saying PNG_MORE), so the
 * inflater keeps its place between calls. Core A has less RAM: a scanline
 * is at most ROW_MAX = 16 KiB there, the output goes out in bands of
 * OUT_ROWS rows (png_band), and interlaced files are left to core B
 * (ART_ERR_SIZE, as for a scanline over the limit).
 *
 * One scanline buffer is enough: the filtered bytes of the current row are
 * still in the inflate window when the row completes (a row is at most
 * ROW_MAX + 1 < 32 KiB bytes), so row_done() unfilters them from there into
 * s_row, over the previous row, in place.
 */
#include <stdint.h>
#include <string.h>

#include "ovl_abi.h"

#define SIDE       OVL_ART_SIDE
#define PNG_MAX_W  8192u
#define PNG_MAX_H  16384u
#ifdef PNG_CORE_A
#define ROW_MAX    16384u               /* bytes of one scanline (no filter) */
#define OUT_ROWS   16u                  /* output band: 16 x 224 B = 7 sectors */
#else
#define ROW_MAX    24576u               /* bytes of one scanline (no filter) */
#define OUT_ROWS   SIDE                 /* the whole thumbnail               */
#endif
#define IN_BYTES   4096u
#define WIN_BYTES  32768u
#define WIN_MASK   (WIN_BYTES - 1u)

/* ---- state ---------------------------------------------------------------- */

static codec_io_t *s_io;

static uint8_t  s_in[IN_BYTES];         /* file read buffer                   */
static uint32_t s_ipos, s_ilen;         /* cursor / fill of s_in              */
static long     s_fpos;                 /* file offset of s_in[s_ilen]        */
static uint32_t s_chunk_left;           /* IDAT bytes left in this chunk      */
static int      s_idat_end;             /* no further IDAT chunk              */
static uint32_t s_idat_empty;           /* empty IDAT chunks in a row         */
static uint32_t s_pad;                  /* zero bytes fed past the data       */

static uint32_t s_bb;                   /* bit buffer (LSB first)             */
static unsigned s_bc;                   /* bits in s_bb                       */

static uint8_t  s_win[WIN_BYTES];       /* inflate history                    */
static uint32_t s_wp;                   /* bytes produced so far              */
static unsigned s_zst;                  /* where the inflater is (Z_*)        */
static unsigned s_last;                 /* the current block is the last one  */
static uint32_t s_left;                 /* stored bytes / match bytes to go   */
static uint32_t s_dist;                 /* distance of the match in progress  */
static int      s_rc;                   /* png_step's result once it is final */

typedef struct
{
    uint16_t cnt[16];                   /* codes per length                   */
    uint16_t sym[288];                  /* symbols in canonical order         */
    uint16_t fast[512];                 /* 9-bit lookup: len << 9 | sym, 0=no */
} huff_t;
static huff_t s_lit, s_dst;

/* image */
static uint32_t s_w, s_h;
static unsigned s_depth, s_ctype, s_chan, s_interlace;
static uint8_t  s_pal[256][4];          /* r, g, b, a                         */

/* scanline: the previous row, unfiltered; row_done() turns it into the
 * current one (its filtered bytes are the last s_rowlen of s_win) */
static uint8_t  s_row[ROW_MAX];
static uint32_t s_rp, s_rowlen;         /* bytes of this row / filter + rowbytes */
static unsigned s_bpp;                  /* filter distance in bytes           */
static unsigned s_pass;                 /* Adam7 pass 0..6 (0 = whole image)  */
static uint32_t s_pw, s_ph, s_prow;     /* current pass width/height/row      */
static int      s_done, s_bad;

/* output */
static uint16_t s_out[OUT_ROWS * SIDE];
static uint32_t s_acc[SIDE][4];         /* r, g, b, n for the current out row */
static uint32_t s_orow;                 /* next output row to flush           */
static uint16_t s_cb[SIDE];             /* first source column of out col c+1 */
#ifndef PNG_CORE_A
static uint16_t s_sx[SIDE], s_sy[SIDE]; /* interlaced: sample positions       */
#endif

#ifdef PNG_CORE_A
/* Supplied by the includer: store output rows [row0, row0 + rows), rows x
 * SIDE pixels at px. 0 = stored. */
int png_band(uint32_t row0, const uint16_t *px, uint32_t rows);
#endif

static const uint8_t k_xs[7] = { 0, 4, 0, 2, 0, 1, 0 };
static const uint8_t k_ys[7] = { 0, 0, 4, 0, 2, 0, 1 };
static const uint8_t k_dx[7] = { 8, 8, 4, 4, 2, 2, 1 };
static const uint8_t k_dy[7] = { 8, 8, 8, 4, 4, 2, 2 };

/* ---- file input ------------------------------------------------------------ */

static int in_fill(void)
{
    long r = s_io->read(s_io->ctx, s_in, (long)IN_BYTES);

    if (r <= 0)
        return -1;
    s_ipos = 0;
    s_ilen = (uint32_t)r;
    s_fpos += r;
    return 0;
}

static int in_byte(void)
{
    if (s_ipos == s_ilen && in_fill() != 0)
        return -1;
    return s_in[s_ipos++];
}

static int in_read(uint8_t *dst, uint32_t n)
{
    while (n--) {
        int c = in_byte();

        if (c < 0)
            return -1;
        *dst++ = (uint8_t)c;
    }
    return 0;
}

/* Skip n bytes: inside the buffer when they are there, else one seek. */
static int in_skip(uint32_t n)
{
    long to;

    if (n <= s_ilen - s_ipos) {
        s_ipos += n;
        return 0;
    }
    to = s_fpos + (long)(n - (s_ilen - s_ipos));
    if (s_io->seek(s_io->ctx, to) != to)
        return -1;
    s_fpos = to;
    s_ipos = s_ilen = 0;
    return 0;
}

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* Next byte of the zlib stream (IDAT payloads back to back), -1 at the end. */
static int z_byte(void)
{
    uint8_t h[8];

    while (s_chunk_left == 0u) {
        /* A run of empty IDATs costs time but yields nothing: an encoder
         * writes a few at most, so a long run ends the data (bad image). */
        if (s_idat_end || ++s_idat_empty > 64u || in_skip(4) != 0 ||
            in_read(h, 8) != 0 || memcmp(h + 4, "IDAT", 4) != 0) {
            s_idat_end = 1;
            return -1;
        }
        s_chunk_left = be32(h);
    }
    s_idat_empty = 0;
    s_chunk_left--;
    return in_byte();
}

/* ---- bits ------------------------------------------------------------------ */

/* Keep >= 25 bits buffered. Past the end of the data zeros are fed (a valid
 * stream never uses them; a truncated one fails a few symbols later). */
static void fill(void)
{
    while (s_bc <= 24u) {
        int c = z_byte();

        if (c < 0) {
            c = 0;
            s_pad++;
        }
        s_bb |= (uint32_t)c << s_bc;
        s_bc += 8u;
    }
}

static uint32_t bits(unsigned n)
{
    uint32_t v;

    if (n == 0u)
        return 0u;
    if (s_bc < n)
        fill();
    v = s_bb & ((1u << n) - 1u);
    s_bb >>= n;
    s_bc -= n;
    return v;
}

/* ---- Huffman ----------------------------------------------------------------- */

/* Canonical code from the lengths. -1 = over-subscribed. An incomplete code
 * is accepted (a lone distance code is legal); unused entries never match. */
static int build(huff_t *h, const uint8_t *len, unsigned n)
{
    uint16_t offs[16];
    unsigned l, i, code, idx;
    int left = 1;

    memset(h, 0, sizeof *h);
    for (i = 0; i < n; i++)
        h->cnt[len[i]]++;
    h->cnt[0] = 0;
    for (l = 1; l < 16; l++) {
        left <<= 1;
        left -= h->cnt[l];
        if (left < 0)
            return -1;
    }
    offs[1] = 0;
    for (l = 1; l < 15; l++)
        offs[l + 1] = (uint16_t)(offs[l] + h->cnt[l]);
    for (i = 0; i < n; i++)
        if (len[i] != 0)
            h->sym[offs[len[i]]++] = (uint16_t)i;

    /* Lookup table: the stream sends a code MSB first into an LSB-first bit
     * buffer, so the table is indexed by the bit-reversed code. */
    code = 0;
    idx = 0;
    for (l = 1; l <= 9; l++) {
        for (i = 0; i < h->cnt[l]; i++, code++, idx++) {
            unsigned rev = 0, k, f;

            for (k = 0; k < l; k++)
                rev |= ((code >> k) & 1u) << (l - 1u - k);
            for (f = rev; f < 512u; f += 1u << l)
                h->fast[f] = (uint16_t)(l << 9 | h->sym[idx]);
        }
        code <<= 1;
    }
    return 0;
}

static int decode(const huff_t *h)
{
    unsigned l, code = 0, first = 0, index = 0;
    uint16_t e;

    if (s_bc < 16u)
        fill();
    e = h->fast[s_bb & 511u];
    if (e != 0u) {
        s_bb >>= e >> 9;
        s_bc -= e >> 9;
        return e & 511;
    }
    for (l = 1; l < 16; l++) {           /* longer than 9 bits: bit by bit */
        unsigned count = h->cnt[l];

        code |= bits(1);
        if (code - first < count)
            return h->sym[index + (code - first)];
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;
}

/* ---- pixels ---------------------------------------------------------------- */

static unsigned sample(const uint8_t *x, uint32_t idx)
{
    unsigned d = s_depth, b, sh;

    if (d == 8u)
        return x[idx];
    if (d == 16u)
        return x[idx * 2u];                     /* high byte */
    b = x[(idx * d) >> 3];
    sh = 8u - d - ((idx * d) & 7u);
    return (b >> sh) & ((1u << d) - 1u);
}

/* Pixel i of an unfiltered row -> r, g, b (alpha already over black). */
static void pixel(const uint8_t *x, uint32_t i, unsigned *r, unsigned *g, unsigned *b)
{
    uint32_t s = i * s_chan;
    unsigned a = 255u, v;

    switch (s_ctype) {
    case 3:
        v = sample(x, s);
        *r = s_pal[v][0];
        *g = s_pal[v][1];
        *b = s_pal[v][2];
        a = s_pal[v][3];
        break;
    case 2:
    case 6:
        *r = sample(x, s);
        *g = sample(x, s + 1u);
        *b = sample(x, s + 2u);
        if (s_ctype == 6u)
            a = sample(x, s + 3u);
        break;
    default:                                    /* 0 gray, 4 gray + alpha */
        v = sample(x, s);
        if (s_depth < 8u)
            v = v * 255u / ((1u << s_depth) - 1u);
        *r = *g = *b = v;
        if (s_ctype == 4u)
            a = sample(x, s + 1u);
        break;
    }
    if (a != 255u) {
        *r = (*r * a + 127u) / 255u;
        *g = (*g * a + 127u) / 255u;
        *b = (*b * a + 127u) / 255u;
    }
}

static uint16_t rgb565(unsigned r, unsigned g, unsigned b)
{
    return (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3));
}

/* Write the accumulated row to output rows [s_orow, to) and clear it. */
static void flush_to(uint32_t to)
{
    unsigned c;

    if (to > SIDE)
        to = SIDE;
    for (; s_orow < to; s_orow++) {
        uint16_t *o = &s_out[(s_orow % OUT_ROWS) * SIDE];

        for (c = 0; c < SIDE; c++) {
            uint32_t n = s_acc[c][3];

            o[c] = n == 0u ? 0u :
                rgb565(s_acc[c][0] / n, s_acc[c][1] / n, s_acc[c][2] / n);
        }
#ifdef PNG_CORE_A
        if (s_orow % OUT_ROWS == OUT_ROWS - 1u &&
            png_band(s_orow + 1u - OUT_ROWS, s_out, OUT_ROWS) != 0) {
            s_bad = 1;                          /* the band was not stored */
            s_done = 1;
        }
#endif
    }
    memset(s_acc, 0, sizeof s_acc);
}

/* Box filter (non-interlaced): source row y covers output rows [ra, rb). */
static void emit_box(const uint8_t *x, uint32_t y)
{
    uint32_t ra = y * SIDE / s_h, i, col = 0;
    unsigned r, g, b;

    if (ra > s_orow)
        flush_to(ra);
    for (i = 0; i < s_w; i++) {
        uint32_t ca, cb;

        pixel(x, i, &r, &g, &b);
        if (s_w >= SIDE) {
            if (i == s_cb[col])                 /* = i * SIDE / s_w */
                col++;
            ca = col;
            cb = ca + 1u;
        } else {
            ca = i * SIDE / s_w;
            cb = (i + 1u) * SIDE / s_w;
        }
        for (; ca < cb; ca++) {
            s_acc[ca][0] += r;
            s_acc[ca][1] += g;
            s_acc[ca][2] += b;
            s_acc[ca][3]++;
        }
    }
}

#ifndef PNG_CORE_A
/* Interlaced: take the pixels that sit on the output sample grid. */
static void emit_points(const uint8_t *x, uint32_t y)
{
    unsigned oy, ox, xs = k_xs[s_pass], dx = k_dx[s_pass];

    for (oy = 0; oy < SIDE; oy++) {
        if (s_sy[oy] != y)
            continue;
        for (ox = 0; ox < SIDE; ox++) {
            unsigned sx = s_sx[ox], r, g, b;

            if (sx >= xs && (sx - xs) % dx == 0u) {
                pixel(x, (sx - xs) / dx, &r, &g, &b);
                s_out[oy * SIDE + ox] = rgb565(r, g, b);
            }
        }
    }
}
#endif

/* ---- scanlines --------------------------------------------------------------- */

static uint32_t row_bytes(uint32_t w)
{
    return (w * s_chan * s_depth + 7u) / 8u;
}

/* Set up the next pass that has pixels; s_done when none is left. */
static void pass_begin(void)
{
    for (; s_pass < 7u; s_pass++) {
        if (!s_interlace) {
            s_pw = s_w;
            s_ph = s_h;
        } else {
            s_pw = s_w > k_xs[s_pass] ? (s_w - k_xs[s_pass] + k_dx[s_pass] - 1u) / k_dx[s_pass] : 0u;
            s_ph = s_h > k_ys[s_pass] ? (s_h - k_ys[s_pass] + k_dy[s_pass] - 1u) / k_dy[s_pass] : 0u;
        }
        if (s_pw != 0u && s_ph != 0u) {
            s_rowlen = 1u + row_bytes(s_pw);
            s_prow = 0;
            s_rp = 0;
            memset(s_row, 0, s_rowlen - 1u);
            return;
        }
        if (!s_interlace)
            break;
    }
    s_done = 1;
}

/* The row's filtered bytes are s_win[at .. at + n) (masked), its filter byte
 * the one before. x holds the previous row (zeros on a pass's first row) and
 * is overwritten with this one: x[i - bpp] is already the new byte (a), x[i]
 * still the old one (b); Paeth's c, the old x[i - bpp], is kept in up[]. */
#define RAW(i) s_win[(at + (i)) & WIN_MASK]
__attribute__((noinline))               /* keeps out(), run per byte, small */
static void row_done(void)
{
    uint8_t *x = s_row, up[8];
    uint32_t n = s_rowlen - 1u, i, bpp = s_bpp, at = s_wp - n, k = 0;

    switch (s_win[(at - 1u) & WIN_MASK]) {
    case 0:
        for (i = 0; i < n; i++)
            x[i] = RAW(i);
        break;
    case 1:
        for (i = 0; i < n; i++)
            x[i] = (uint8_t)(RAW(i) + (i >= bpp ? x[i - bpp] : 0u));
        break;
    case 2:
        for (i = 0; i < n; i++)
            x[i] = (uint8_t)(RAW(i) + x[i]);
        break;
    case 3:
        for (i = 0; i < n; i++)
            x[i] = (uint8_t)(RAW(i) + (((i >= bpp ? x[i - bpp] : 0u) + x[i]) >> 1));
        break;
    case 4:
        memset(up, 0, sizeof up);
        for (i = 0; i < n; i++) {
            int a = i >= bpp ? x[i - bpp] : 0, b = x[i], c = up[k];
            int pp = a + b - c;
            int pa = pp > a ? pp - a : a - pp;
            int pb = pp > b ? pp - b : b - pp;
            int pc = pp > c ? pp - c : c - pp;

            up[k] = (uint8_t)b;
            if (++k == bpp)
                k = 0;
            x[i] = (uint8_t)(RAW(i) + (pa <= pb && pa <= pc ? a : pb <= pc ? b : c));
        }
        break;
    default:
        s_bad = 1;
        s_done = 1;
        return;
    }
#ifndef PNG_CORE_A
    if (s_interlace)
        emit_points(x, k_ys[s_pass] + s_prow * k_dy[s_pass]);
    else
#endif
        emit_box(x, s_prow);
    if (++s_prow == s_ph) {
        s_pass++;
        if (s_interlace)
            pass_begin();
        else
            s_done = 1;
    }
}

static void out(uint8_t c)
{
    s_win[s_wp++ & WIN_MASK] = c;
    if (s_done)
        return;
    if (++s_rp == s_rowlen) {
        s_rp = 0;
        row_done();
    }
}

/* ---- inflate ----------------------------------------------------------------- */

static const uint16_t k_lbase[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const uint8_t k_lext[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const uint16_t k_dbase[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
    8193, 12289, 16385, 24577 };
static const uint8_t k_dext[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

/* png_step: more to do (the budget ran out), not an ART_ERR_* value. */
#define PNG_MORE (-1)

/* A Huffman block, until its end code, the image is complete, or *budget
 * output bytes are spent (PNG_MORE; a match in progress is kept in
 * s_left / s_dist). 0 = done, -2 = bad data. */
static int codes(uint32_t *budget)
{
    for (;;) {
        int sym;

        if (s_left != 0u) {                     /* copy what the budget allows */
            uint32_t n = s_left < *budget ? s_left : *budget, d = s_dist;

            s_left -= n;
            *budget -= n;
            while (n--)
                out(s_win[(s_wp - d) & WIN_MASK]);
            if (s_left != 0u && !s_done)
                return PNG_MORE;
        }
        if (s_done)
            return 0;
        if (*budget == 0u)
            return PNG_MORE;
        sym = decode(&s_lit);
        if (sym < 0 || s_pad > 8u)
            return -2;
        if (sym < 256) {
            out((uint8_t)sym);
            (*budget)--;
        } else if (sym == 256) {
            return 0;
        } else {
            uint32_t len, dist;
            int d;

            sym -= 257;
            if (sym >= 29)
                return -2;
            len = k_lbase[sym] + bits(k_lext[sym]);
            d = decode(&s_dst);
            if (d < 0 || d >= 30)
                return -2;
            dist = k_dbase[d] + bits(k_dext[d]);
            if (dist > s_wp)
                return -2;
            s_left = len;
            s_dist = dist;
        }
    }
}

static int fixed_tables(void)
{
    uint8_t l[288];
    unsigned i;

    for (i = 0; i < 144; i++) l[i] = 8;
    for (; i < 256; i++) l[i] = 9;
    for (; i < 280; i++) l[i] = 7;
    for (; i < 288; i++) l[i] = 8;
    if (build(&s_lit, l, 288) != 0)
        return -1;
    for (i = 0; i < 30; i++) l[i] = 5;
    return build(&s_dst, l, 30);
}

static int dynamic_tables(void)
{
    static const uint8_t k_ord[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    uint8_t l[320];
    unsigned nlen = bits(5) + 257u, ndist = bits(5) + 1u, ncode = bits(4) + 4u, i;

    if (nlen > 286u || ndist > 30u)
        return -1;
    memset(l, 0, 19);
    for (i = 0; i < ncode; i++)
        l[k_ord[i]] = (uint8_t)bits(3);
    if (build(&s_lit, l, 19) != 0)             /* code-length code */
        return -1;
    for (i = 0; i < nlen + ndist; ) {
        int sym = decode(&s_lit);
        unsigned rep, v = 0;

        if (sym < 0)
            return -1;
        if (sym < 16) {
            l[i++] = (uint8_t)sym;
            continue;
        }
        if (sym == 16) {
            if (i == 0u)
                return -1;
            v = l[i - 1u];
            rep = 3u + bits(2);
        } else if (sym == 17) {
            rep = 3u + bits(3);
        } else {
            rep = 11u + bits(7);
        }
        if (i + rep > nlen + ndist)
            return -1;
        while (rep--)
            l[i++] = (uint8_t)v;
    }
    if (l[256] == 0u)                           /* no end-of-block code */
        return -1;
    if (build(&s_lit, l, nlen) != 0)
        return -1;
    return build(&s_dst, l + nlen, ndist);
}

/* Inflater states: zlib header, block header, stored data, Huffman data,
 * end (last block done or image complete). */
enum { Z_HDR, Z_BLOCK, Z_STORED, Z_CODES, Z_END };

/* A block header (and its table build) is charged as this many output
 * bytes, so a stream of empty blocks cannot hold one step for long. */
#define BLOCK_COST 128u

/* Inflate on for at most `budget` output bytes: 0 = the stream (or the
 * image) is complete, PNG_MORE, -2 = bad data. Every call gets at least one
 * block header, so a small budget still makes progress. */
static int inflate_step(uint32_t budget)
{
    int hdr = 0;

    for (;;) {
        int r = 0;

        switch (s_zst) {
        case Z_HDR: {
            uint32_t cmf = bits(8), flg = bits(8);

            if ((cmf & 15u) != 8u || (cmf >> 4) > 7u ||
                ((cmf << 8) | flg) % 31u != 0u || (flg & 0x20u))
                return -2;
            s_zst = Z_BLOCK;
            continue;
        }
        case Z_BLOCK: {
            unsigned type;

            if (hdr && budget < BLOCK_COST)
                return PNG_MORE;
            hdr = 1;
            budget = budget > BLOCK_COST ? budget - BLOCK_COST : 0u;
            s_last = bits(1);
            type = bits(2);
            if (type == 0u) {                   /* stored */
                uint32_t len, nlen;

                bits(s_bc & 7u);                /* to a byte boundary */
                len = bits(16);
                nlen = bits(16);
                if ((len ^ 0xFFFFu) != nlen)
                    return -2;
                s_left = len;
                s_zst = Z_STORED;
            } else if (type == 1u || type == 2u) {
                if ((type == 1u ? fixed_tables() : dynamic_tables()) != 0)
                    return -2;
                s_left = 0;
                s_zst = Z_CODES;
            } else {
                return -2;
            }
            continue;
        }
        case Z_STORED:
            for (; s_left != 0u && !s_done; s_left--, budget--) {
                if (budget == 0u)
                    return PNG_MORE;
                out((uint8_t)bits(8));
            }
            break;
        case Z_CODES:
            r = codes(&budget);
            if (r != 0)
                return r;
            break;
        default:
            return 0;
        }
        /* a block is complete */
        if (s_pad > 8u)
            return -2;
        s_zst = s_last || s_done ? Z_END : Z_BLOCK;
    }
}

/* ---- PNG ----------------------------------------------------------------------- */

static int header_ok(void)
{
    unsigned d = s_depth;

    switch (s_ctype) {
    case 0: s_chan = 1; return d == 1 || d == 2 || d == 4 || d == 8 || d == 16;
    case 2: s_chan = 3; return d == 8 || d == 16;
    case 3: s_chan = 1; return d == 1 || d == 2 || d == 4 || d == 8;
    case 4: s_chan = 2; return d == 8 || d == 16;
    case 6: s_chan = 4; return d == 8 || d == 16;
    default: return 0;
    }
}

/* Start on the PNG at file offset `off` of `io`: read the chunks up to the
 * first IDAT. 0 = ok (png_step goes on), else ART_ERR_*. */
int png_begin(codec_io_t *io, long off)
{
    uint8_t h[13];
    uint32_t i, chunks = 0;
    int have_hdr = 0;

    s_io = io;
    s_zst = Z_HDR;
    s_left = 0;
    s_rc = PNG_MORE;
    s_ipos = s_ilen = 0;
    s_chunk_left = 0;
    s_idat_end = 0;
    s_idat_empty = 0;
    s_pad = 0;
    s_bb = 0;
    s_bc = 0;
    s_wp = 0;
    s_orow = 0;
    s_pass = 0;
    s_done = s_bad = 0;
    memset(s_acc, 0, sizeof s_acc);
    memset(s_out, 0, sizeof s_out);
    for (i = 0; i < 256u; i++) {
        s_pal[i][0] = s_pal[i][1] = s_pal[i][2] = (uint8_t)i;
        s_pal[i][3] = 255u;
    }
    if (io->seek(io->ctx, off) != off)
        return (int)ART_ERR_READ;
    s_fpos = off;
    if (in_read(h, 8) != 0)
        return (int)ART_ERR_READ;
    if (memcmp(h, "\x89PNG\r\n\x1a\n", 8) != 0)
        return (int)ART_ERR_FORMAT;

    for (;;) {                                  /* chunks up to the first IDAT */
        uint32_t len;

        if (in_read(h, 8) != 0)
            return (int)ART_ERR_READ;
        if (++chunks > 1024u)                   /* no real PNG has that many */
            return (int)ART_ERR_FORMAT;
        len = be32(h);
        if (len > 0x7FFFFFFFu)
            return (int)ART_ERR_FORMAT;
        if (memcmp(h + 4, "IHDR", 4) == 0) {
            if (len != 13u || in_read(h, 13) != 0)
                return (int)ART_ERR_FORMAT;
            s_w = be32(h);
            s_h = be32(h + 4);
            s_depth = h[8];
            s_ctype = h[9];
            s_interlace = h[12];
            if (!header_ok() || h[10] != 0u || h[11] != 0u || s_interlace > 1u ||
                s_w == 0u || s_h == 0u)
                return (int)ART_ERR_FORMAT;
            if (s_w > PNG_MAX_W || s_h > PNG_MAX_H || row_bytes(s_w) > ROW_MAX)
                return (int)ART_ERR_SIZE;
#ifdef PNG_CORE_A
            if (s_interlace)                    /* needs the whole picture */
                return (int)ART_ERR_SIZE;
#endif
            have_hdr = 1;
            len = 0;
        } else if (memcmp(h + 4, "PLTE", 4) == 0 && len <= 768u && len % 3u == 0u) {
            for (i = 0; i < len / 3u; i++)
                if (in_read(s_pal[i], 3) != 0)
                    return (int)ART_ERR_READ;
            len = 0;
        } else if (memcmp(h + 4, "tRNS", 4) == 0 && s_ctype == 3u && len <= 256u) {
            for (i = 0; i < len; i++)
                if (in_read(&s_pal[i][3], 1) != 0)
                    return (int)ART_ERR_READ;
            len = 0;
        } else if (memcmp(h + 4, "IDAT", 4) == 0) {
            if (!have_hdr)
                return (int)ART_ERR_FORMAT;
            s_chunk_left = len;
            break;
        } else if (memcmp(h + 4, "IEND", 4) == 0) {
            return (int)ART_ERR_FORMAT;
        }
        if (in_skip(len + 4u) != 0)             /* rest of the chunk + CRC */
            return (int)ART_ERR_READ;
    }

    s_bpp = (s_chan * s_depth + 7u) / 8u;
    for (i = 0; i < SIDE; i++) {
        /* source column i goes to output column i * SIDE / s_w (s_w >= SIDE) */
        s_cb[i] = (uint16_t)(((i + 1u) * s_w + SIDE - 1u) / SIDE);
#ifndef PNG_CORE_A
        s_sx[i] = (uint16_t)((2u * i + 1u) * s_w / (2u * SIDE));
        s_sy[i] = (uint16_t)((2u * i + 1u) * s_h / (2u * SIDE));
#endif
    }
    pass_begin();
    return 0;
}

/* Decode on for at most `budget` bytes of inflated data. PNG_MORE = call
 * again; 0 = the thumbnail is complete; else ART_ERR_* (final, repeated by
 * every later call). */
int png_step(uint32_t budget)
{
    int r;

    if (s_rc != PNG_MORE)
        return s_rc;
    r = inflate_step(budget);
    if (r == PNG_MORE)
        return PNG_MORE;
    if (r == 0 && !s_bad && s_done) {           /* else: stream ended early */
        if (!s_interlace)
            flush_to(SIDE);
        r = s_bad ? -2 : 0;
    } else {
        r = -2;
    }
    s_rc = r == 0 ? 0 : (int)ART_ERR_DATA;
    return s_rc;
}

/* Decode the PNG at file offset `off` of `io` into s_out in one go.
 * 0 = ok, else ART_ERR_*. */
int png_decode(codec_io_t *io, long off)
{
    int rc = png_begin(io, off);

    while (rc == 0 && (rc = png_step(0xFFFFFFFFu)) == PNG_MORE)
        ;
    return rc;
}

const uint16_t *png_pixels(void)
{
    return s_out;
}

uint32_t png_width(void)
{
    return s_w;
}

uint32_t png_height(void)
{
    return s_h;
}

#if !defined(OVL_HOST) && !defined(PNG_CORE_A)
extern uint8_t _ovl_bss_start[], _ovl_bss_end[];

const codec_t *ovl_entry(const ovl_svc_t *svc);

/* id, image_bytes, crc32 and name are filled in by ap30/tools/ovl_pack.py. */
__attribute__((section(".ovl_hdr"), used))
const ovl_hdr_t ovl_header = {
    OVL_MAGIC, OVL_ABI, 0u, 0u,
    (uint32_t)_ovl_bss_start, (uint32_t)_ovl_bss_end,
    0u, ovl_entry, { 0 }
};

const codec_t *ovl_entry(const ovl_svc_t *svc)
{
    ovl_art_ctl_t *c = (ovl_art_ctl_t *)OVL_GAME_CTL;
    codec_io_t *io;
    int rc = (int)ART_ERR_READ;

    if (svc == 0 || svc->abi != OVL_ABI)
        return 0;
    if ((uintptr_t)_ovl_bss_end > OVL_GAME_CTL) {
        rc = (int)ART_ERR_MEM;
    } else if ((io = svc->io_open()) != 0) {
        rc = png_decode(io, (long)c->off);
        svc->io_close(io);
    }
    c->w = s_w;
    c->h = s_h;
    if (rc == 0) {
        c->out = (uint32_t)(uintptr_t)s_out;
        __asm__ volatile("dmb" ::: "memory");
        c->state = ART_ST_DONE;
    } else {
        c->error = (uint32_t)rc;
        __asm__ volatile("dmb" ::: "memory");
        c->state = ART_ST_ERROR;
    }
    return 0;                           /* not a codec: B goes back to idle */
}
#endif
