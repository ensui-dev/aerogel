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
 * packed as one LZ4 block (ap30/tools/lz4pack.py) and unpacked into HIGHRAM0.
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

extern const unsigned char _binary_bb_core_lz4_start[];
extern const unsigned char _binary_bb_core_lz4_end[];

static uint32_t s_magic;
static int s_running;

/* LZ4 block (format of ap30/tools/lz4pack.py) from s[0..slen) to d, at most
 * dmax bytes. Never reads past s + slen or writes past d + dmax. Returns the
 * bytes written, 0 if the stream is bad or does not fit. */
static unsigned lz4_unpack(const uint8_t *s, unsigned slen, uint8_t *d,
                           unsigned dmax)
{
    const uint8_t *se = s + slen;
    uint8_t *d0 = d, *de = d + dmax;

    while (s < se) {
        unsigned tok = *s++, n = tok >> 4, b;

        if (n == 15u)
            do {
                if (s >= se)
                    return 0;
                b = *s++;
                n += b;
            } while (b == 255u);
        if ((unsigned)(se - s) < n || (unsigned)(de - d) < n)
            return 0;
        while (n--)
            *d++ = *s++;
        if (s >= se)
            break;                          /* the last sequence: literals */
        {
            unsigned off;
            const uint8_t *m;

            if (se - s < 2)
                return 0;
            off = (unsigned)s[0] | ((unsigned)s[1] << 8);
            s += 2;
            n = (tok & 15u) + 4u;
            if ((tok & 15u) == 15u)
                do {
                    if (s >= se)
                        return 0;
                    b = *s++;
                    n += b;
                } while (b == 255u);
            if (off == 0u || off > (unsigned)(d - d0) || (unsigned)(de - d) < n)
                return 0;
            m = d - off;
            while (n--)
                *d++ = *m++;
        }
    }
    return (unsigned)(d - d0);
}

int ap_core_b_start(void)
{
    const unsigned char *src = _binary_bb_core_lz4_start;
    unsigned len = (unsigned)(_binary_bb_core_lz4_end -
                              _binary_bb_core_lz4_start);
    unsigned want, i;
    int tries;

    s_magic = 0;
    s_running = 0;
    if (len <= 4u)
        return -1;
    want = (unsigned)src[0] | ((unsigned)src[1] << 8) |      /* lz4pack.py */
           ((unsigned)src[2] << 16) | ((unsigned)src[3] << 24);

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

    /* 2. Assert the core reset, unpack the image, then release it. */
    cru_rst(R_CAL_CORE_SRST, 1);
    len = lz4_unpack(src + 4, len - 4u, (uint8_t *)HIGHRAM0_BASE,
                     BB_CODE_BYTES);
    __asm__ volatile("dsb" ::: "memory");
    if (len == 0 || len != want || (len & 3u) != 0u)
        return -1;                                /* stays in reset */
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
