/*
 * core_b.c — start the second Cortex-M3 with our own heartbeat image.
 *
 * Sequence taken from the reference fw1 core-start (REA 0x0305B93C) and the
 * SDK BBSystemInit: power the "high" domain, clock the core/RAM, de-assert
 * HIGHRAM0_SRST, assert CAL_CORE_SRST, copy the image to HIGHRAM0
 * (0x01000000), release the core, then poll the shared block at 0x01020000
 * for the readiness magic. Non-blocking: a timeout just returns -1.
 *
 * The B blob is linked into the AP image as rodata (objcopy -I binary),
 * packed as a raw LZMA stream (ap30/tools/lzmapack.py) and unpacked into
 * HIGHRAM0.
 */
#include <stdint.h>

#include "ao_regs.h"
#include "core_b.h"
#include "rknano_i2s.h"      /* cru_gate(), cru_rst(), dac_delay_ms() */
#include "player/ipc_shared.h"  /* IPC_BB_CODE_END: the file rings start there */

#define PMU_PWRDN_CN   REG32(0x50020000u + 0x0Cu)
#define PMU_PD_HIGH    (1u << 1)

#define SHARED         ((volatile uint32_t *)0x01020000u)
#define BB_MAGIC       0x42524459u          /* 'BRDY' */

#define HIGHRAM0_BASE  0x01000000u
#define BB_CODE_BYTES  (IPC_BB_CODE_END - HIGHRAM0_BASE)  /* bb.ld BCODE */

/* Gate IDs (Hw_cru.h eCLOCK_GATE). */
#define G_HCLK_CAL_CORE     2
#define G_HDRAM0            48          /* 48..55 HDRAM0..7, 56 IFACE */
#define G_HIRAM0            64          /* 64..67 HIRAM0..3, 72 IFACE */
#define G_HCLK_HIGH         73
#define G_HCLK_HIGH_MATRIX  74
#define G_HCLK_ASYNC_BRG    76
#define G_PCLK_MAILBOX      146

/* Soft-reset IDs (Hw_cru.h eSOFT_RST). */
#define R_MAILBOX_SRST      30
#define R_HIGHRAM0_SRST     34
#define R_CAL_CORE_SRST     50

/* The unpacker's state: the top 6 KiB of Core B's stack (bb.ld
 * __bb_stack_top), dead while the core is held in reset and never touched
 * by the AP otherwise. bb.ld keeps B's .bss below it. */
#define BB_STACK_TOP   0x01060000u
#define LZ_STATE       ((uint16_t *)(BB_STACK_TOP - 0x1800u))

extern const unsigned char _binary_bb_core_lzma_start[];
extern const unsigned char _binary_bb_core_lzma_end[];

static uint32_t s_magic;
static int s_running;
static uint8_t s_bb_in_ram;             /* HIGHRAM0 holds the image */

/* Raw LZMA stream (lc=0, lp=1, pb=1, end marker; ap30/tools/lzmapack.py)
 * -> d[0..want), then the ARM-Thumb BL filter undone. Own code, written from
 * the LZMA format description; GPL-3.0 like the rest of Aerogel.
 *
 * Bounds: reads only s[0..slen), writes only d[0..want), uses p[LZ_NPROB]
 * as its state. Returns want, or 0 if the stream is bad: a read past the
 * end, a distance before the start, a match past want, no end marker right
 * after want bytes, or a range coder that does not end at 0 with every
 * input byte used. Each loop step writes at least one byte or ends, so the
 * time is bounded by want. */
#define LZ_PB          1u                       /* pos bits (pb) */
#define LZ_NPS         (1u << LZ_PB)
#define LZ_IS_MATCH    0u                       /* [12 << pb]    */
#define LZ_IS_REP      (LZ_IS_MATCH + (12u << LZ_PB))
#define LZ_IS_G0       (LZ_IS_REP + 12u)
#define LZ_IS_G1       (LZ_IS_G0 + 12u)
#define LZ_IS_G2       (LZ_IS_G1 + 12u)
#define LZ_IS_R0LONG   (LZ_IS_G2 + 12u)         /* [12 << pb]    */
#define LZ_SLOT        (LZ_IS_R0LONG + (12u << LZ_PB)) /* [4][64] */
#define LZ_SPEC        (LZ_SLOT + 256u)         /* [115]         */
#define LZ_ALIGN       (LZ_SPEC + 115u)         /* [16]          */
#define LZ_LENSZ       (2u + (LZ_NPS << 4) + 256u)
#define LZ_LEN         (LZ_ALIGN + 16u)
#define LZ_REPLEN      (LZ_LEN + LZ_LENSZ)
#define LZ_LIT         (LZ_REPLEN + LZ_LENSZ)   /* [2][0x300]: lc=0, lp=1 */
#define LZ_NPROB       (LZ_LIT + 2u * 0x300u)

struct lz_rc {
    const uint8_t *s;
    unsigned n, bad;                            /* bytes left, read past end */
    uint32_t range, code;
};

static inline __attribute__((always_inline)) void lz_norm(struct lz_rc *r)
{
    if (r->range < (1u << 24)) {
        r->range <<= 8;
        r->code <<= 8;
        if (r->n) {
            r->code |= *r->s++;
            r->n--;
        } else
            r->bad = 1;
    }
}

static unsigned lz_bit(struct lz_rc *r, uint16_t *p)
{
    uint32_t bound = (r->range >> 11) * *p;
    unsigned b = r->code >= bound;

    if (b) {
        r->range -= bound;
        r->code -= bound;
        *p -= *p >> 5;
    } else {
        r->range = bound;
        *p += (2048u - *p) >> 5;
    }
    lz_norm(r);
    return b;
}

/* n bits through a binary tree p[1..2^n), most significant first. */
static unsigned lz_tree(struct lz_rc *r, uint16_t *p, unsigned n)
{
    unsigned m = 1, i = n;

    while (i--)
        m = (m << 1) | lz_bit(r, p + m);
    return m - (1u << n);
}

/* The same tree, the bits read least significant first. */
static unsigned lz_rtree(struct lz_rc *r, uint16_t *p, unsigned n)
{
    unsigned m = lz_tree(r, p, n), v = 0;

    while (n--) {
        v = (v << 1) | (m & 1u);
        m >>= 1;
    }
    return v;
}

static unsigned lz_len(struct lz_rc *r, uint16_t *p, unsigned ps)
{
    if (!lz_bit(r, p))
        return lz_tree(r, p + 2u + (ps << 3), 3);
    if (!lz_bit(r, p + 1))
        return 8u + lz_tree(r, p + 2u + (LZ_NPS << 3) + (ps << 3), 3);
    return 16u + lz_tree(r, p + 2u + (LZ_NPS << 4), 8);
}

static unsigned lzma_unpack(const uint8_t *s, unsigned slen, uint8_t *d,
                            unsigned want, uint16_t *p)
{
    struct lz_rc r;
    uint32_t rep0 = 0, rep1 = 0, rep2 = 0, rep3 = 0, dist;
    unsigned state = 0, pos = 0, len, i, ps;

    for (i = 0; i < LZ_NPROB; i++)
        p[i] = 1024;
    r.s = s;
    r.n = slen;
    r.bad = 0;
    r.range = 0xFFFFFFFFu;
    r.code = 0;
    for (i = 0; i < 5; i++) {                   /* 5 bytes, the 1st is 0 */
        r.range = 0;
        lz_norm(&r);
    }
    r.range = 0xFFFFFFFFu;

    for (;;) {
        ps = pos & (LZ_NPS - 1u);
        if (r.bad)
            return 0;
        if (!lz_bit(&r, p + LZ_IS_MATCH + (state << LZ_PB) + ps)) {
            uint16_t *lp = p + LZ_LIT + 0x300u * (pos & 1u);
            unsigned sym = 1, offs = 0, mb = 0, m, b;

            if (pos >= want)
                return 0;
            if (state >= 7) {                   /* after a match: the byte */
                mb = d[pos - rep0 - 1u];        /* at rep0 guides the bits */
                offs = 0x100u;                  /* while they agree        */
            }
            do {
                mb <<= 1;
                m = mb & offs;
                b = lz_bit(&r, lp + offs + m + sym);
                sym = (sym << 1) | b;
                offs = b ? m : offs & ~m;
            } while (sym < 0x100u);
            d[pos++] = (uint8_t)sym;
            state = state < 4 ? 0 : state < 10 ? state - 3u : state - 6u;
            continue;
        }
        if (lz_bit(&r, p + LZ_IS_REP + state)) {
            if (!lz_bit(&r, p + LZ_IS_G0 + state)) {
                if (!lz_bit(&r, p + LZ_IS_R0LONG + (state << LZ_PB) + ps)) {
                    state = state < 7 ? 9u : 11u;   /* one byte at rep0 */
                    len = 1;
                    goto copy;
                }
            } else {
                if (!lz_bit(&r, p + LZ_IS_G1 + state))
                    dist = rep1;
                else {
                    if (!lz_bit(&r, p + LZ_IS_G2 + state))
                        dist = rep2;
                    else {
                        dist = rep3;
                        rep3 = rep2;
                    }
                    rep2 = rep1;
                }
                rep1 = rep0;
                rep0 = dist;
            }
            len = lz_len(&r, p + LZ_REPLEN, ps);
            state = state < 7 ? 8u : 11u;
        } else {
            unsigned slot;

            rep3 = rep2;
            rep2 = rep1;
            rep1 = rep0;
            len = lz_len(&r, p + LZ_LEN, ps);
            state = state < 7 ? 7u : 10u;
            slot = lz_tree(&r, p + LZ_SLOT + ((len < 3 ? len : 3u) << 6), 6);
            if (slot < 4)
                rep0 = slot;
            else {
                unsigned nd = (slot >> 1) - 1u;

                rep0 = (2u | (slot & 1u)) << nd;
                if (slot < 14)
                    rep0 += lz_rtree(&r, p + LZ_SPEC + rep0 - slot, nd);
                else {
                    dist = 0;
                    for (i = nd - 4u; i; i--) { /* direct bits */
                        r.range >>= 1;
                        ps = r.code >= r.range; /* ps: free here */
                        if (ps)
                            r.code -= r.range;
                        dist = (dist << 1) | ps;
                        lz_norm(&r);
                    }
                    rep0 += dist << 4;
                    rep0 += lz_rtree(&r, p + LZ_ALIGN, 4);
                }
            }
            if (rep0 == 0xFFFFFFFFu)            /* end marker */
                return pos == want && !r.bad && r.n == 0 && r.code == 0
                       ? pos : 0;
        }
        len += 2;
copy:
        if (rep0 >= pos || len > want - pos)
            return 0;
        do {
            d[pos] = d[pos - rep0 - 1u];
            pos++;
        } while (--len);
    }
}

/* Undo the packer's ARM-Thumb BL filter: the 22-bit halfword offset of each
 * BL pair (F000-F7FF, F800-FFFF) was stored as an absolute target. */
static void thumb_bl_unfilter(uint8_t *d, unsigned n)
{
    unsigned i;
    uint32_t v;

    for (i = 0; i + 4u <= n; i += 2) {
        if ((d[i + 1] & 0xF8u) != 0xF0u || (d[i + 3] & 0xF8u) != 0xF8u)
            continue;
        v = ((uint32_t)(d[i + 1] & 7u) << 19) | ((uint32_t)d[i] << 11) |
            ((uint32_t)(d[i + 3] & 7u) << 8) | d[i + 2];
        v -= (i + 4u) >> 1;
        d[i + 1] = (uint8_t)(0xF0u | ((v >> 19) & 7u));
        d[i] = (uint8_t)(v >> 11);
        d[i + 3] = (uint8_t)(0xF8u | ((v >> 8) & 7u));
        d[i + 2] = (uint8_t)v;
        i += 2;
    }
}

_Static_assert(LZ_NPROB * 2u <= 0x1800u, "LZ_STATE: 6 KiB");

/* CRC-32 (zlib.crc32) a nibble at a time, 64 bytes of table: checks the
 * unpacked image, and at a restart whether HIGHRAM0 still holds it (Core B
 * only reads its code area; the AP never writes it outside this file). */
static const uint32_t k_crc_tab[16] = {
    0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
    0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
    0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
    0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
};

static uint32_t bb_crc32(const uint8_t *p, unsigned n)
{
    uint32_t c = 0xFFFFFFFFu;

    while (n--) {
        c ^= *p++;
        c = k_crc_tab[c & 15u] ^ (c >> 4);
        c = k_crc_tab[c & 15u] ^ (c >> 4);
    }
    return ~c;
}

int ap_core_b_start(void)
{
    const unsigned char *src = _binary_bb_core_lzma_start;
    unsigned len = (unsigned)(_binary_bb_core_lzma_end -
                              _binary_bb_core_lzma_start);
    uint8_t *img = (uint8_t *)HIGHRAM0_BASE;
    unsigned want, i;
    uint32_t crc;
    int tries;

    s_magic = 0;
    s_running = 0;
    if (len <= 8u)
        return -1;
    want = (unsigned)src[0] | ((unsigned)src[1] << 8) |    /* lzmapack.py */
           ((unsigned)src[2] << 16) | ((unsigned)src[3] << 24);
    crc = (uint32_t)src[4] | ((uint32_t)src[5] << 8) |
          ((uint32_t)src[6] << 16) | ((uint32_t)src[7] << 24);
    if (want == 0 || want > BB_CODE_BYTES || (want & 3u) != 0u)
        return -1;

    /* 1. Power the high domain and clock the core / high RAM (SDK). */
    PMU_PWRDN_CN &= ~PMU_PD_HIGH;
    cru_gate(G_HCLK_ASYNC_BRG, 1);
    cru_gate(G_HCLK_HIGH_MATRIX, 1);
    cru_gate(G_HCLK_CAL_CORE, 1);
    cru_gate(G_HCLK_HIGH, 1);
    for (i = G_HDRAM0; i <= G_HDRAM0 + 8u; i++)   /* incl. HDRAM_INTERFACE */
        cru_gate((int)i, 1);
    for (i = G_HIRAM0; i <= G_HIRAM0 + 3u; i++)
        cru_gate((int)i, 1);
    cru_gate(G_HIRAM0 + 8u, 1);                   /* HIRAM_INTERFACE = 72 */
    cru_gate(G_PCLK_MAILBOX, 1);

    cru_rst(R_HIGHRAM0_SRST, 0);
    cru_rst(R_MAILBOX_SRST, 0);

    /* 2. Assert the core reset, unpack the image (unless HIGHRAM0 still
     * holds it from an earlier start: HIGHRAM stays powered), release it. */
    cru_rst(R_CAL_CORE_SRST, 1);
    if (!s_bb_in_ram || bb_crc32(img, want) != crc) {
        s_bb_in_ram = 0;
        if (lzma_unpack(src + 8, len - 8u, img, want, LZ_STATE) != want)
            return -1;                            /* stays in reset */
        thumb_bl_unfilter(img, want);
        if (bb_crc32(img, want) != crc)
            return -1;
        s_bb_in_ram = 1;
    }
    __asm__ volatile("dsb" ::: "memory");
    dac_delay_ms(5);

    SHARED[0] = 0;
    cru_rst(R_CAL_CORE_SRST, 0);

    /* 3. Poll the heartbeat (bounded, non-blocking). */
    dac_delay_ms(5);
    for (tries = 0; tries < 200; tries++) {       /* ~200 ms */
        s_magic = SHARED[0];
        if (s_magic == BB_MAGIC) {
            s_running = 1;
            return 0;
        }
        dac_delay_ms(1);
    }
    return -1;
}

/* Stop Core B the way the vendor SDK does (BcoreDev_ShutOff): hold the core
 * in reset and gate its clock. Its RAM stays intact, but the AP re-copies the
 * image and resets the IPC block on the next start, so no state is assumed. */
void ap_core_b_stop(void)
{
    cru_rst(R_CAL_CORE_SRST, 1);
    cru_gate(G_HCLK_CAL_CORE, 0);
    SHARED[0] = 0;
    s_magic = 0;
    s_running = 0;
}

int ap_core_b_running(void)
{
    return s_running;
}

uint32_t ap_core_b_magic(void)
{
    return s_magic;
}
