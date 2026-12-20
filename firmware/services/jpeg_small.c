/*
 * jpeg_small.c — tiny baseline JPEG decoder for cover art (see jpeg_small.h).
 *
 * Written from ITU-T T.81 (the JPEG specification); no third-party code.
 *
 * Reduced IDCT: an 8x8 block's top-left n x n coefficients through an n-point
 * inverse DCT give the block sampled at n x n points (n = 1, 2, 4), which is
 * the image at n/8 scale. The basis is the spec's
 *   f(x,y) = 1/4 sum C(u)C(v) F(v,u) cos((2x+1)u pi/16) cos((2y+1)v pi/16)
 * evaluated at the centres of the n x n sub-areas, i.e. cos((2x+1)u pi/(2n)).
 *
 * Progressive JPEGs: only the first scan is read when it is the usual
 * interleaved DC-only scan (Ss = Se = 0, Ah = 0). DC alone is the image at
 * 1/8 scale (one sample per block), plenty for a cover thumbnail, and needs
 * no coefficient buffer; the AC refinement scans are never touched.
 *
 * Speed: a 3000x3000 cover decodes at 1/8 scale, so the IDCT is one
 * multiply per block and nearly all the time goes into the entropy data,
 * which must be read to its end. AC codes of up to 8 bits come from a
 * 256-entry table (tables 0 and 1; the rest bit by bit from 9 bits on), the
 * bits of AC values that the reduced IDCT does not use are dropped unread,
 * MCU rows that no thumbnail row samples are skipped to the next restart
 * marker when the stream has them, and decoding ends after the last sampled
 * row.
 */
#include <stddef.h>
#include <string.h>

#include "jpeg_small.h"
#ifdef BOARD_AP30
#include "workbuf.h"
#endif

#define MAX_SIDE 128

typedef struct {
    uint8_t vals[256];
    int32_t maxcode[17];         /* -1 = no code of that length            */
    uint16_t mincode[17];
    uint16_t valptr[17];
    uint8_t ok;
    int8_t lk;                   /* J.look[] row (AC tables 0, 1), else -1 */
} huff_t;

typedef struct {
    uint8_t id, h, v, tq, td, ta;
    int pred;                    /* DC predictor                           */
} comp_t;

/* All decoder state in one struct: ~7.7 KiB, no heap, a small stack. On the
 * AP30 it lives in the upper half of the shared work region, which the
 * metadata-only AP never uses (WORKBUF_UPPER_OFF). It also carries a decode
 * from one jpg_step() to the next. */
typedef struct {
    /* scalars first: the hot ones within the short load/store offsets */
    uint32_t bitbuf;
    int bitcnt;
    int pos, len, eof;
    int marker_hit;              /* a marker ended the entropy data        */
    int marker;
    int n, side, mcux, mcuy, mw, mh, mx, my, mcu, dya, dyb, dxp, dyp, skip_end;
    int hmax, vmax;
    int ncomp, width, height, ri;
    uint16_t *out;               /* the scan in progress (jpg_step)        */
    jpg_read_fn rd;
    void *user;
    uint8_t got_sof, prog, al;
    uint8_t q_ok[4];
    comp_t comp[3];
    uint8_t cbuf[3][64];         /* one MCU at reduced scale, per component */
    uint16_t q[4][64];           /* zigzag order                           */
    huff_t dc[4], ac[4];
    uint16_t look[2][256];       /* 8-bit lookahead: len << 8 | value, 0 = longer */
    uint16_t srcx[MAX_SIDE], srcy[MAX_SIDE];
    uint8_t in[2048];
    char aux[JPG_AUX_BYTES] __attribute__((aligned(4)));  /* the caller's */
} jpg_state_t;
#ifdef BOARD_AP30
#define J (*(jpg_state_t *)(void *)(workbuf_region + WORKBUF_UPPER_OFF))
#else
static jpg_state_t J;
#endif

/* Zigzag index -> natural (row * 8 + col) index. */
static const uint8_t k_natural[64] = {
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

/* T_n[x][u] = C(u) * cos((2x+1) u pi / (2n)) * 2^11, C(0) = 1/sqrt(2). */
static const int16_t k_t1[1] = { 1448 };
static const int16_t k_t2[4] = { 1448, 1448,
                                 1448, -1448 };
static const int16_t k_t4[16] = { 1448,  1892,  1448,   784,
                                  1448,   784, -1448, -1892,
                                  1448,  -784, -1448,  1892,
                                  1448, -1892,  1448,  -784 };

/* ---- byte / bit input ---------------------------------------------------- */

static int rdbyte(void)
{
    if (J.pos >= J.len) {
        if (J.eof)
            return -1;
        J.len = J.rd(J.user, J.in, (int)sizeof J.in);
        J.pos = 0;
        if (J.len <= 0) {
            J.len = 0;
            J.eof = 1;
            return -1;
        }
    }
    return J.in[J.pos++];
}

static int rd16(void)
{
    int a = rdbyte(), b = rdbyte();

    return (a < 0 || b < 0) ? -1 : (a << 8) | b;
}

/* Next entropy-coded byte; 0 once a marker (or the end) is reached. */
static int ent_byte(void)
{
    int b, c;

    if (J.marker_hit)
        return 0;
    b = rdbyte();
    if (b < 0) {
        J.marker_hit = 1;
        J.marker = -1;
        return 0;
    }
    if (b != 0xFF)
        return b;
    do
        c = rdbyte();
    while (c == 0xFF);
    if (c == 0)
        return 0xFF;            /* stuffed byte */
    J.marker_hit = 1;
    J.marker = c;
    return 0;
}

/* At least n (<= 24) bits in the buffer. A plain byte straight from the
 * input buffer; markers, stuffing and refills through ent_byte(). */
static void fill_more(int n)
{
    do {
        uint32_t b;

        if (!J.marker_hit && J.pos < J.len && J.in[J.pos] != 0xFF)
            b = J.in[J.pos++];
        else
            b = (uint32_t)ent_byte();
        J.bitbuf = (J.bitbuf << 8) | b;
        J.bitcnt += 8;
    } while (J.bitcnt < n);
}
#define fill(n) do { if (J.bitcnt < (n)) fill_more(n); } while (0)

static int getbits(int n)
{
    fill(n);
    J.bitcnt -= n;
    return (int)((J.bitbuf >> J.bitcnt) & ((1u << n) - 1u));
}

static int extend(int v, int s)
{
    return v < (1 << (s - 1)) ? v - (1 << s) + 1 : v;
}

static int huff_decode(const huff_t *h)
{
    int code, l;

    fill(16);
    code = (int)((J.bitbuf >> (J.bitcnt - 8)) & 0xFFu);
    if (h->lk >= 0) {
        unsigned e = J.look[h->lk][code];

        if (e != 0u) {
            J.bitcnt -= (int)(e >> 8);
            return (int)(e & 0xFFu);
        }
        l = 9;                   /* no code of up to 8 bits matches */
        code = (int)((J.bitbuf >> (J.bitcnt - 9)) & 0x1FFu);
    } else {
        l = 1;
        code = (int)((J.bitbuf >> (J.bitcnt - 1)) & 1u);
    }
    for (;; l++) {
        if (code <= h->maxcode[l]) {
            J.bitcnt -= l;
            return h->vals[h->valptr[l] + code - h->mincode[l]];
        }
        if (l == 16)
            return -1;
        code = (code << 1) | (int)((J.bitbuf >> (J.bitcnt - l - 1)) & 1u);
    }
}

/* ---- segments ------------------------------------------------------------ */

static int skip(int n)
{
    while (n-- > 0)
        if (rdbyte() < 0)
            return JPG_ERR_DATA;
    return JPG_OK;
}

static int seg_dqt(void)
{
    int len = rd16() - 2;

    while (len > 0) {
        int pt = rdbyte(), k, t;

        if (pt < 0)
            return JPG_ERR_DATA;
        t = pt & 3;
        for (k = 0; k < 64; k++) {
            int v = (pt >> 4) ? rd16() : rdbyte();

            if (v < 0)
                return JPG_ERR_DATA;
            J.q[t][k] = (uint16_t)v;
        }
        J.q_ok[t] = 1;
        len -= 1 + ((pt >> 4) ? 128 : 64);
    }
    return len == 0 ? JPG_OK : JPG_ERR_DATA;
}

static int seg_dht(void)
{
    int len = rd16() - 2;

    while (len > 0) {
        int tc = rdbyte(), total = 0, l, k, code;
        uint8_t counts[17];
        huff_t *h;

        if (tc < 0 || (tc & 0x0F) > 3 || (tc >> 4) > 1)
            return JPG_ERR_DATA;
        h = (tc >> 4) ? &J.ac[tc & 3] : &J.dc[tc & 3];
        for (l = 1; l <= 16; l++) {
            int c = rdbyte();

            if (c < 0)
                return JPG_ERR_DATA;
            counts[l] = (uint8_t)c;
            total += c;
        }
        if (total > 256)
            return JPG_ERR_DATA;
        for (k = 0; k < total; k++) {
            int c = rdbyte();

            if (c < 0)
                return JPG_ERR_DATA;
            h->vals[k] = (uint8_t)c;
        }
        code = 0;
        k = 0;
        for (l = 1; l <= 16; l++) {
            h->valptr[l] = (uint16_t)k;
            h->mincode[l] = (uint16_t)code;
            code += counts[l];
            k += counts[l];
            h->maxcode[l] = counts[l] ? code - 1 : -1;
            code <<= 1;
        }
        h->lk = -1;
        if ((tc >> 4) && (tc & 0x0F) < 2) {
            uint16_t *lt = J.look[tc & 1];

            memset(lt, 0, sizeof J.look[0]);
            for (l = 1; l <= 8; l++)
                for (k = 0; k < counts[l]; k++) {
                    int c = (h->mincode[l] + k) << (8 - l), e = c + (1 << (8 - l));

                    while (c < e)
                        lt[c++] = (uint16_t)(l << 8 | h->vals[h->valptr[l] + k]);
                }
            h->lk = (int8_t)(tc & 1);
        }
        h->ok = 1;
        len -= 17 + total;
    }
    return len == 0 ? JPG_OK : JPG_ERR_DATA;
}

static int seg_sof(void)
{
    int len = rd16(), p = rdbyte(), i;

    J.height = rd16();
    J.width = rd16();
    J.ncomp = rdbyte();
    if (len < 0 || p < 0 || J.height <= 0 || J.width <= 0)
        return JPG_ERR_DATA;
    if (p != 8 || (J.ncomp != 1 && J.ncomp != 3))
        return JPG_ERR_UNSUPPORTED;
    for (i = 0; i < J.ncomp; i++) {
        int id = rdbyte(), hv = rdbyte(), tq = rdbyte();

        if (id < 0 || hv < 0 || tq < 0)
            return JPG_ERR_DATA;
        J.comp[i].id = (uint8_t)id;
        J.comp[i].h = (uint8_t)(hv >> 4);
        J.comp[i].v = (uint8_t)(hv & 15);
        J.comp[i].tq = (uint8_t)(tq & 3);
        if (J.comp[i].h < 1 || J.comp[i].h > 2 ||
            J.comp[i].v < 1 || J.comp[i].v > 2)
            return JPG_ERR_UNSUPPORTED;
    }
    J.got_sof = 1;
    return JPG_OK;
}

/* ---- scan ---------------------------------------------------------------- */

/* One block -> n x n samples into dst (row stride `stride`). */
static int decode_block(comp_t *c, int n, uint8_t *dst, int stride)
{
    int32_t f[16];               /* F[v][u] for v,u < n, row-major n x n   */
    int32_t tmp[16];
    const int16_t *t = n == 1 ? k_t1 : n == 2 ? k_t2 : k_t4;
    const uint16_t *q = J.q[c->tq];
    int s, k, x, y, u, v;

    memset(f, 0, sizeof f);
    s = huff_decode(&J.dc[c->td]);
    if (s < 0 || s > 11)
        return JPG_ERR_DATA;
    if (s)
        c->pred += extend(getbits(s), s);
    f[0] = c->pred * (1 << J.al) * q[0];
    k = J.prog ? 64 : 1;
    if (n == 1 && k == 1 && J.ac[c->ta].lk >= 0) {
        /* 1/8 scale: every AC value is dropped unread. The same bits as
         * the loop below, without its per-symbol call and position test. */
        const huff_t *h = &J.ac[c->ta];
        const uint16_t *lt = J.look[h->lk];

        for (k = 1; k < 64; k++) {
            int rs;
            unsigned e;

            fill(24);
            e = lt[(J.bitbuf >> (J.bitcnt - 8)) & 0xFFu];
            if (e != 0u) {
                J.bitcnt -= (int)(e >> 8);
                rs = (int)(e & 0xFFu);
            } else if ((rs = huff_decode(h)) < 0) {
                return JPG_ERR_DATA;
            }
            s = rs & 15;
            if (s == 0) {
                if (rs != 0xF0)
                    break;               /* EOB */
                k += 15;
                continue;
            }
            k += rs >> 4;
            if (k > 63)
                return JPG_ERR_DATA;
            fill(s);
            J.bitcnt -= s;
        }
        k = 64;                          /* the IDCT below: DC only */
    }
    while (k < 64) {
        int rs = huff_decode(&J.ac[c->ta]), r, nat;

        if (rs < 0)
            return JPG_ERR_DATA;
        r = rs >> 4;
        s = rs & 15;
        if (s == 0) {
            if (r != 15)
                break;           /* EOB */
            k += 16;
            continue;
        }
        k += r;
        if (k > 63)
            return JPG_ERR_DATA;
        nat = k_natural[k];
        if ((nat >> 3) < n && (nat & 7) < n) {
            v = extend(getbits(s), s);
            f[(nat >> 3) * n + (nat & 7)] = v * q[k];
        } else {
            fill(s);             /* a value the reduced IDCT never uses */
            J.bitcnt -= s;
        }
        k++;
    }
    /* rows: tmp[v][x] = sum_u T[x][u] F[v][u] */
    for (v = 0; v < n; v++)
        for (x = 0; x < n; x++) {
            int32_t acc = 0;

            for (u = 0; u < n; u++)
                acc += t[x * n + u] * f[v * n + u];
            tmp[v * n + x] = (acc + 1024) >> 11;
        }
    /* columns, the 1/4 and the level shift */
    for (y = 0; y < n; y++)
        for (x = 0; x < n; x++) {
            int32_t acc = 0;

            for (v = 0; v < n; v++)
                acc += t[y * n + v] * tmp[v * n + x];
            acc = ((acc + 4096) >> 13) + 128;
            dst[y * stride + x] = (uint8_t)(acc < 0 ? 0 : acc > 255 ? 255 : acc);
        }
    return JPG_OK;
}

static int restart(void)
{
    int i;

    J.bitcnt = 0;
    J.bitbuf = 0;
    if (!J.marker_hit) {         /* find the RSTn marker */
        int c;

        for (;;) {
            c = rdbyte();
            if (c < 0)
                return JPG_ERR_DATA;
            if (c != 0xFF)
                continue;
            do
                c = rdbyte();
            while (c == 0xFF);
            if (c != 0)
                break;
        }
        J.marker = c;
    }
    if (J.marker < 0xD0 || J.marker > 0xD7)
        return JPG_ERR_DATA;
    J.marker_hit = 0;
    for (i = 0; i < J.ncomp; i++)
        J.comp[i].pred = 0;
    return JPG_OK;
}

static uint16_t to565(int y, int cb, int cr)
{
    int r, g, b;

    cb -= 128;
    cr -= 128;
    r = y + ((91881 * cr) >> 16);
    g = y - ((22554 * cb + 46802 * cr) >> 16);
    b = y + ((116130 * cb) >> 16);
    r = r < 0 ? 0 : r > 255 ? 255 : r;
    g = g < 0 ? 0 : g > 255 ? 255 : g;
    b = b < 0 ? 0 : b > 255 ? 255 : b;
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

/* Is any output row sampled from MCU row `row`? */
static int row_used(int row)
{
    int lo = 0, hi = J.side;     /* first dy with srcy[dy] >= row * mh */

    while (lo < hi) {
        int mid = (lo + hi) / 2;

        if (J.srcy[mid] < row * J.mh)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < J.side && J.srcy[lo] < (row + 1) * J.mh;
}

/* SOS header and the scan's geometry; the MCUs follow in scan_mcus(). */
static int scan_begin(void)
{
    int ns = rd16(), i, j, n, s, offx, offy, side = J.side;

    ns = rdbyte();
    if (ns != J.ncomp)
        return JPG_ERR_UNSUPPORTED;     /* non-interleaved scans */
    for (i = 0; i < ns; i++) {
        int id = rdbyte(), t = rdbyte();

        if (id < 0 || t < 0)
            return JPG_ERR_DATA;
        for (j = 0; j < J.ncomp && J.comp[j].id != id; j++)
            ;
        if (j == J.ncomp || j != i)
            return JPG_ERR_UNSUPPORTED;
        J.comp[j].td = (uint8_t)((t >> 4) & 3);
        J.comp[j].ta = (uint8_t)(t & 3);
        if (!J.dc[J.comp[j].td].ok || (!J.prog && !J.ac[J.comp[j].ta].ok) ||
            !J.q_ok[J.comp[j].tq])
            return JPG_ERR_DATA;
        J.comp[j].pred = 0;
    }
    {
        int ss = rdbyte(), se = rdbyte(), a = rdbyte();

        if (a < 0)
            return JPG_ERR_DATA;
        if (J.prog && (ss != 0 || se != 0 || (a >> 4) != 0))
            return JPG_ERR_UNSUPPORTED;     /* first scan is not DC-first */
        J.al = J.prog ? (uint8_t)(a & 15) : 0;
    }
    if (J.ncomp == 1) {
        J.comp[0].h = J.comp[0].v = 1;      /* single component: no MCU groups */
    }
    J.hmax = J.vmax = 1;
    for (i = 0; i < J.ncomp; i++) {
        if (J.comp[i].h > J.hmax)
            J.hmax = J.comp[i].h;
        if (J.comp[i].v > J.vmax)
            J.vmax = J.comp[i].v;
    }

    /* Scale: the smallest of 1/8, 1/4, 1/2 that still covers `side`. */
    s = J.width < J.height ? J.width : J.height;
    for (n = 1; !J.prog && n < 4 && (s * n) / 8 < side; n <<= 1)
        ;
    J.n = n;
    {
        int ws = (J.width * n + 7) / 8, hs = (J.height * n + 7) / 8;

        s = ws < hs ? ws : hs;
        offx = (ws - s) / 2;
        offy = (hs - s) / 2;
    }
    for (i = 0; i < side; i++) {
        J.srcx[i] = (uint16_t)(offx + i * s / side);
        J.srcy[i] = (uint16_t)(offy + i * s / side);
    }
    J.mw = J.hmax * n;
    J.mh = J.vmax * n;
    J.mcux = (J.width + 8 * J.hmax - 1) / (8 * J.hmax);
    J.mcuy = (J.height + 8 * J.vmax - 1) / (8 * J.vmax);
    J.bitcnt = 0;
    J.bitbuf = 0;
    J.marker_hit = 0;
    return JPG_MORE;
}

/* Up to `count` MCUs. JPG_MORE = more to do, JPG_OK = done. */
static int scan_mcus(int count)
{
    int i, n = J.n, side = J.side;
    uint16_t *out = J.out;

    for (; count > 0; count--) {
        int x0, dxe, dy, dx;

        if (J.mx == 0) {                /* a new MCU row: its output rows */
            int y0 = J.my * J.mh;

            if (J.my >= J.mcuy || J.dyp >= side)
                return JPG_OK;          /* after the last sampled row */
            J.dya = J.dyp;
            while (J.dya < side && J.srcy[J.dya] < y0)
                J.dya++;
            J.dyb = J.dya;
            while (J.dyb < side && J.srcy[J.dyb] < y0 + J.mh)
                J.dyb++;
            J.dxp = 0;
        }
        if (J.ri && J.mcu % J.ri == 0) {
            if (J.mcu && restart() != JPG_OK)
                return JPG_ERR_DATA;
            /* An interval that no output row samples: left unread, the
             * next restart() finds the marker after it. Not the last one
             * (no marker follows that). */
            J.skip_end = J.mcu;
            if (J.mcu + J.ri < J.mcux * J.mcuy) {
                int r = J.mcu / J.mcux, last = (J.mcu + J.ri - 1) / J.mcux;

                while (r <= last && !row_used(r))
                    r++;
                if (r > last)
                    J.skip_end = J.mcu + J.ri;
            }
        }
        x0 = J.mx * J.mw;
        if (J.mcu >= J.skip_end) {
            for (i = 0; i < J.ncomp; i++) {
                comp_t *c = &J.comp[i];
                int stride = c->h * n, by, bx;

                for (by = 0; by < c->v; by++)
                    for (bx = 0; bx < c->h; bx++)
                        if (decode_block(c, n, &J.cbuf[i][by * n * stride + bx * n],
                                         stride) != JPG_OK)
                            return JPG_ERR_DATA;
            }
            while (J.dxp < side && J.srcx[J.dxp] < x0)
                J.dxp++;
            dxe = J.dxp;
            while (dxe < side && J.srcx[dxe] < x0 + J.mw)
                dxe++;
            for (dy = J.dya; dy < J.dyb; dy++) {
                int ly = J.srcy[dy] - J.my * J.mh;

                for (dx = J.dxp; dx < dxe; dx++) {
                    int lx = J.srcx[dx] - x0;
                    int yv = J.cbuf[0][ly * (J.comp[0].h * n) + lx];

                    if (J.ncomp == 3) {
                        const comp_t *b = &J.comp[1], *r = &J.comp[2];
                        int cb = J.cbuf[1][(ly * b->v / J.vmax) * (b->h * n) +
                                           lx * b->h / J.hmax];
                        int cr = J.cbuf[2][(ly * r->v / J.vmax) * (r->h * n) +
                                           lx * r->h / J.hmax];

                        out[dy * side + dx] = to565(yv, cb, cr);
                    } else {
                        out[dy * side + dx] = to565(yv, 128, 128);
                    }
                }
            }
            J.dxp = dxe;
        }
        J.mcu++;
        if (++J.mx == J.mcux) {
            J.mx = 0;
            J.my++;
            J.dyp = J.dyb;
        }
    }
    return JPG_MORE;
}

int jpg_begin(jpg_read_fn rd, void *user, uint16_t *out, int side)
{
    if (rd == 0 || out == 0 || side < 1 || side > MAX_SIDE)
        return JPG_ERR_ARG;
#ifdef BOARD_AP30
    _Static_assert(sizeof(jpg_state_t) <= WORKBUF_UPPER_BYTES,
                   "jpeg state exceeds the work region's upper half");
#endif
    memset(&J, 0, offsetof(jpg_state_t, aux));
    J.rd = rd;
    J.user = user;
    J.out = out;
    J.side = side;
    memset(out, 0, (size_t)side * (size_t)side * sizeof *out);
    for (;;) {
        int c = rdbyte(), r;

        if (c < 0)
            return JPG_ERR_DATA;
        if (c != 0xFF)
            continue;
        do
            c = rdbyte();
        while (c == 0xFF);
        switch (c) {
        case -1:
            return JPG_ERR_DATA;
        case 0xD8:                          /* SOI */
        case 0x01:                          /* TEM */
            continue;
        case 0xD9:                          /* EOI before any scan */
            return JPG_ERR_DATA;
        case 0xC0:
        case 0xC1:
        case 0xC2:                          /* progressive: DC scan only */
            J.prog = c == 0xC2;
            r = seg_sof();
            break;
        case 0xC4:
            r = seg_dht();
            break;
        case 0xDB:
            r = seg_dqt();
            break;
        case 0xDD:
            r = rd16() == 4 ? (J.ri = rd16(), J.ri < 0 ? JPG_ERR_DATA : JPG_OK)
                            : JPG_ERR_DATA;
            break;
        case 0xDA:
            if (!J.got_sof)
                return JPG_ERR_DATA;
            return scan_begin();
        default:
            if (c >= 0xC2 && c <= 0xCF)     /* progressive, lossless, arith. */
                return JPG_ERR_UNSUPPORTED;
            {
                int len = rd16();

                r = len < 2 ? JPG_ERR_DATA : skip(len - 2);
            }
            break;
        }
        if (r != JPG_OK)
            return r;
    }
}

int jpg_step(int mcus)
{
    return scan_mcus(mcus);
}

char *jpg_aux(void)
{
    return J.aux;
}
