/*
 * core_b.c — start the second Cortex-M3 with our own heartbeat image.
 *
 * Sequence taken from the reference fw1 core-start (REA 0x0305B93C) and the
 * SDK BBSystemInit: power the "high" domain, clock the core/RAM, de-assert
 * HIGHRAM0_SRST, assert CAL_CORE_SRST, copy the image to HIGHRAM0
 * (0x01000000), release the core, then poll the shared block at 0x01020000
 * for the readiness magic. Non-blocking: a timeout just returns -1.
 *
 * The B blob is linked into the AP image as rodata (objcopy -I binary).
 * AP30: it is /.rechord/bbcore.bin on the SD card instead (74 KB less in
 * the flashed image), checked like aerogel.apx.
 */
#include <stdint.h>

#include "ao_regs.h"
#include "core_b.h"
#include "rknano_i2s.h"      /* cru_gate(), cru_rst(), dac_delay_ms() */
#ifdef BOARD_AP30
#include "startup/apx.h"     /* apx_image_load() */
#include "player/ovl_abi.h"  /* OVL_BASE */
#endif

#define PMU_PWRDN_CN   REG32(0x50020000u + 0x0Cu)
#define PMU_PD_HIGH    (1u << 1)

#define SHARED         ((volatile uint32_t *)0x01020000u)
#define BB_MAGIC       0x42524459u          /* 'BRDY' */

#define HIGHRAM0_BASE  0x01000000u
#define BB_MAX_BYTES   (128u * 1024u)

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

#ifdef BOARD_AP30
/* /.rechord/bbcore.bin: an apx_hdr_t, then the image. It is read into the
 * overlay RAM (Core B is held in reset, so nothing there is in use), checked,
 * then copied to HIGHRAM0. build.sh patches the image length and the CRC of
 * this build's file into these two words, as for aerogel.apx. */
#define BB_PATH        "/Internal/.rechord/bbcore.bin"
#define BB_FILE_MAGIC  0x524F4342u          /* "BCOR" */
__attribute__((used)) const volatile uint32_t bb_expect_len = 0u;
__attribute__((used)) const volatile uint32_t bb_expect_crc = 0u;
#else
extern const unsigned char _binary_bb_core_bin_start[];
extern const unsigned char _binary_bb_core_bin_end[];
#endif

#ifdef BOARD_AP30
/* CRC-32 (zlib.crc32, = ovl_crc32()) of the image in HIGHRAM0 at every Core B
 * restart, a nibble at a time: about 4x faster than the bitwise loop for
 * 64 bytes of table. apx_image_load() uses it too (core_b.h). */
static const uint32_t k_crc_tab[16] = {
    0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
    0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
    0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
    0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
};

uint32_t bb_crc32(const uint8_t *p, uint32_t n)
{
    uint32_t c = 0xFFFFFFFFu;

    while (n--) {
        c ^= *p++;
        c = k_crc_tab[c & 15u] ^ (c >> 4);
        c = k_crc_tab[c & 15u] ^ (c >> 4);
    }
    return ~c;
}
#endif

static uint32_t s_magic;
#ifdef BOARD_AP30
static uint8_t s_bb_in_ram;             /* HIGHRAM0 got this build's image */
#endif
static int s_running;

/* 1. Power the high domain and clock the core / high RAM (SDK). Also what
 * the AP needs before it touches the shared block at 0x01020000. */
void ap_core_b_power(void)
{
    unsigned i;

    /* Hold the core before its clock goes on: at boot (AP30) nothing else
     * asserts this reset until the first track. */
    cru_rst(R_CAL_CORE_SRST, 1);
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
}

int ap_core_b_start(void)
{
#ifdef BOARD_AP30
    const unsigned char *src = (const unsigned char *)OVL_BASE +
                               sizeof(apx_hdr_t);
    unsigned len = bb_expect_len;
#else
    const unsigned char *src = _binary_bb_core_bin_start;
    unsigned len = (unsigned)(_binary_bb_core_bin_end -
                              _binary_bb_core_bin_start);
#endif
    volatile uint32_t *dst = (volatile uint32_t *)HIGHRAM0_BASE;
    unsigned i;
    int tries;

    s_magic = 0;
    s_running = 0;
    if (len == 0 || len > BB_MAX_BYTES || (len & 3u) != 0u)
        return -1;

    ap_core_b_power();

    /* 2. The core is held in reset (step 1): copy the image, release it. */
#ifdef BOARD_AP30
    /* PD_HIGH stays powered and Core B never writes its image, so after the
     * first copy HIGHRAM0 normally still holds it: check it instead of
     * reading 74 KB from the card again (no card or no free file handle at
     * a later Play then still starts Core B). */
    if (!s_bb_in_ram ||
        bb_crc32((const uint8_t *)HIGHRAM0_BASE, len) != bb_expect_crc) {
        s_bb_in_ram = 0;
        if (apx_image_load(BB_PATH, (uint8_t *)OVL_BASE,
                           (uint32_t)sizeof(apx_hdr_t) + len, BB_FILE_MAGIC,
                           bb_expect_crc) != 0)
            return -2;                            /* stays in reset */
        for (i = 0; i < len / 4u; i++)
            dst[i] = ((const uint32_t *)src)[i];
        s_bb_in_ram = 1;
    }
#else
    for (i = 0; i < len / 4u; i++)
        dst[i] = ((const uint32_t *)src)[i];
#endif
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
