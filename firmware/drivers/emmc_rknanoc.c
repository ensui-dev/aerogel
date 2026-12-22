/*
 * emmc_rknanoc.c -- eMMC on the RKNanoC DW-MMC controller (0x60030000),
 * polled.
 *
 * Clean-room implementation of FACTS extracted from the reference fw1
 * (init 0x030527ac, command 0x0305257c, data 0x030523d4, clock 0x0305235c,
 * block read 0x03052694 / write 0x0305271c, layout 0x03052a98; CRU gate
 * 0x030513e0 / reset 0x03051430).
 */
#include <stdint.h>
#include <string.h>

#include "emmc.h"
#include "rknanoc.h"

/* Two DW-MMC instances share the code below: eMMC 0x60030000, SD card
 * 0x60020000 (reference sd init 0x03062d84, read 0x03062a2c). */
static volatile uint32_t *s_mmc = (volatile uint32_t *)0x60030000u;
static int s_on_sd;
#define MMC  s_mmc
#define CARD_GATE (s_on_sd ? 0x6Bu : 0x6Cu)
#define CRU  RK_CRU
#define GRF  RK_GRF
#define delay_us  rk_delay_us
#define clk_gate  cru_gate
#define clk_reset cru_reset

enum {                       /* DW-MMC word offsets */
    CTRL = 0, PWREN = 1, CLKDIV = 2, CLKSRC = 3, CLKENA = 4, TMOUT = 5,
    CTYPE = 6, BLKSIZ = 7, BYTCNT = 8, INTMASK = 9, CMDARG = 10, CMD = 11,
    RESP0 = 12, RINTSTS = 17, STATUS = 18, FIFOTH = 19, FIFO = 0x80,
};

#define CMD_START    0x80000000u
#define STATUS_BUSY  0x200u          /* card data busy */
#define STATUS_EMPTY 0x4u            /* FIFO empty */
#define F_RESP       0x40u
#define F_LONG       0x80u
#define F_CRC        0x100u
#define F_STOP       0x4000u
#define F_INIT       0x8000u
#define RCA_ARG      0x20000u        /* RCA 2 */

static uint32_t s_sectors, s_fifo_words = 16u;
static uint32_t s_write_floor = 0xFFFFFFFFu;   /* set by emmc_layout() */
static uint32_t s_fw_sectors;                   /* ditto, 0 = no fw writes */

static void select_mmc(int sd)
{
    s_on_sd = sd;
    s_mmc = (volatile uint32_t *)(sd ? 0x60020000u : 0x60030000u);
}

static int wait_clear(unsigned reg, uint32_t mask, uint32_t tries)
{
    while (MMC[reg] & mask) {
        if (tries-- == 0)
            return -1;
        delay_us(1);
    }
    return 0;
}

static int update_clock(void)
{
    MMC[CMD] = 0x80202000u;          /* start | update clock registers only */
    return wait_clear(CMD, CMD_START, 50000);
}

/* Card clock from the 24 MHz source: CRU pre-divider, then CLKDIV. */
static int set_clock(uint32_t khz)
{
    uint32_t div = (khz + 23999u) / khz, cd;

    if (div != 1u) {
        if (div & 1u)
            div++;
        if (div > 31u)
            div = 32u;
    }
    cd = (24000u / div + khz - 1u) / khz;
    if (cd > 1u && (cd & 1u))
        cd++;
    MMC[CLKENA] = 0;
    if (update_clock())
        return -1;
    CRU[0x30 / 4] = s_on_sd ? 0x009F0080u | (div - 1u)        /* SD: low half */
                            : 0x9F008000u | (div - 1u) << 8;
    MMC[CLKDIV] = cd >> 1;
    if (update_clock())
        return -1;
    MMC[CLKENA] = 0x10001u;
    return update_clock();
}

static int send_cmd(uint32_t idx, uint32_t arg, uint32_t flags, int wait_busy)
{
    uint32_t tries = 1000001u, st;

    if (wait_clear(STATUS, STATUS_BUSY, 500000))
        return -2;
    MMC[RINTSTS] = 0xFFFFFFFFu;
    MMC[CMDARG] = arg;
    MMC[CMD] = idx | flags | 0xA0002000u;
    if (wait_clear(CMD, CMD_START, 50000))
        return -3;
    while (!(MMC[RINTSTS] & 0x4u)) {        /* command done */
        if (--tries == 0)
            return -4;
        delay_us(1);
    }
    st = MMC[RINTSTS];
    if (st & 0x1102u)                       /* resp error / timeout / HLE */
        return -5;
    if ((flags & F_CRC) && (st & 0x40u))    /* resp CRC */
        return -6;
    if (wait_busy && wait_clear(STATUS, STATUS_BUSY, 1000000))
        return -7;
    return 0;
}

static int xfer_data(uint32_t idx, uint32_t arg, uint32_t *buf, uint32_t len, int write)
{
    uint32_t words = len >> 2, fifo_tries = 5000000u, tries = 5000001u;
    int ret = 0;

    if (wait_clear(STATUS, STATUS_BUSY, 1000000))
        return -2;
    if (!(MMC[STATUS] & STATUS_EMPTY)) {
        MMC[CTRL] |= 2u;                    /* FIFO reset */
        wait_clear(CTRL, 2u, 5000);
    }
    MMC[BLKSIZ] = 512u;
    MMC[BYTCNT] = len;
    MMC[RINTSTS] = 0xFFFFFFFFu;
    MMC[CMDARG] = arg;
    MMC[CMD] = idx | (write ? 0x400u : 0u) | 0xA0002340u;  /* data, CRC, resp */
    if (wait_clear(CMD, CMD_START, 50000))
        return -3;
    while (words) {
        uint32_t n;

        if (MMC[RINTSTS] & 0xAF82u)
            return -12;
        n = (MMC[STATUS] & 0x3FFFFFFFu) >> 17;  /* words in FIFO */
        if (write)
            n = n < s_fifo_words ? s_fifo_words - n : 0u;
        if (n == 0u) {
            if (--fifo_tries == 0u)
                return -13;
            delay_us(1);
            continue;
        }
        if (n > words)
            n = words;
        words -= n;
        if (write)
            while (n--)
                MMC[FIFO] = *buf++;
        else
            while (n--)
                *buf++ = MMC[FIFO];
    }
    while (!(MMC[RINTSTS] & 0xAE88u)) {     /* data over or error */
        if (--tries == 0u) {
            ret = -10;
            break;
        }
        delay_us(1);
    }
    if (!ret && (MMC[RINTSTS] & 0xAE80u))
        ret = -11;
    MMC[RINTSTS] = 0xFFFFFFFFu;
    return ret;
}

static int wait_tran(void)
{
    for (uint32_t i = 0; i < 100000u; i++) {
        uint32_t r;

        if (send_cmd(13, RCA_ARG, F_RESP | F_CRC, 0))
            return -1;
        r = MMC[RESP0];
        if ((r & 0x100u) && ((r & 0x1FFFu) >> 9) == 4u)   /* ready, tran */
            return 0;
        delay_us(10);
    }
    return -2;
}

#ifdef BOARD_AP30
static int s_bus_bits;   /* data bus width that verified (8/4/1) */

int emmc_bus_bits(void)
{
    return s_bus_bits;
}
#endif

#ifdef BOARD_AP30
/* AP30: the internal part is an SD NAND that ignores eMMC init (emmc.h), so
 * the eMMC side is compiled out: ~4 KiB of FW_CODE and 1.5 KiB of .bss. */
int emmc_init(void) { return -3; }
#else
int emmc_init(void)
{
    static uint32_t ext_csd[128];
    uint32_t i;

    select_mmc(0);
    clk_gate(0x19, 1);
    clk_gate(0x6C, 1);
    clk_reset(0x11, 0);
    CRU[0x30 / 4] = 0x9F009F00u;
    GRF[0] = 0xFFFF5555u;                   /* eMMC pinmux */
    GRF[1] = 0x003F0015u;
    GRF[9] = 0x00C00040u;
    delay_us(10);

    MMC[CTRL] = 7u;                         /* controller/FIFO/DMA reset */
    if (wait_clear(CTRL, 7u, 1000))
        return -1;
    i = (MMC[FIFOTH] & 0x0FFFFFFFu) >> 16;  /* reset RX watermark = depth-1 */
    s_fifo_words = (i - 7u < 0x3F9u) ? i + 1u : 16u;
    MMC[FIFOTH] = 0x300F0010u;
    MMC[CTYPE] = 0;
    MMC[CLKSRC] = 0;
    MMC[TMOUT] = 0xFFFFFF40u;
    MMC[RINTSTS] = 0xFFFFFFFFu;
    MMC[INTMASK] = 0;
    MMC[PWREN] = 1;
    if (set_clock(400))
        return -2;
    MMC[PWREN] = 0;
    delay_us(10);
    MMC[PWREN] = 1;
    delay_us(600);

    send_cmd(0, 0, F_INIT, 0);
    delay_us(100);
    for (i = 0; ; i++) {
        int r;

        if (i == 8000u)
            return -3;
        r = send_cmd(1, 0x40FF8000u, F_RESP, 0);
        if (r == 0 && (MMC[RESP0] & 0x80000000u))
            break;
        if (r == -3 || r == -4)             /* controller, not card, stuck */
            return -15;
        delay_us(1000);
    }
    if (!(MMC[RESP0] & 0x40000000u))        /* sector addressing required */
        return -4;
    if (send_cmd(2, 0, F_RESP | F_LONG | F_CRC, 0))
        return -5;
    if (send_cmd(3, RCA_ARG, F_RESP | F_CRC, 0))
        return -6;
    if (send_cmd(9, RCA_ARG, F_RESP | F_LONG | F_CRC, 0))
        return -7;
    if (set_clock(24000))
        return -8;
    if (send_cmd(7, RCA_ARG, F_RESP | F_CRC, 1))
        return -9;
    if (send_cmd(16, 512, F_RESP | F_CRC, 0))
        return -10;
    if (xfer_data(8, 0, ext_csd, 512, 0))   /* EXT_CSD */
        return -11;
    s_sectors = ext_csd[212 / 4];           /* SEC_COUNT */
#ifdef BOARD_AP30
    /* AP30: 480 MB part, 0xF0000 sectors (loader rfi: 983040). Not reached
     * on the AP30: the part is an SD NAND, which ignores CMD1 (-3 above). */
    if (s_sectors < 0x80000u)
        return -12;
    /* Bus width is not traced on the AP30: try 8, then 4, then 1 bit and
     * keep the first one that reads EXT_CSD back with the same SEC_COUNT. */
    {
        static const uint32_t arg[3]   = { 0x03B70200u, 0x03B70100u, 0x03B70000u };
        static const uint32_t ctype[3] = { 0x10000u, 0x1u, 0x0u };
        uint32_t want = s_sectors;
        int w;

        for (w = 0; w < 3; w++) {
            if (send_cmd(6, arg[w], F_RESP | F_CRC, 1) || wait_tran())
                continue;
            MMC[CTYPE] = ctype[w];
            ext_csd[212 / 4] = 0;
            if (xfer_data(8, 0, ext_csd, 512, 0) == 0 &&
                ext_csd[212 / 4] == want)
                break;
        }
        if (w == 3)
            return -13;
        s_bus_bits = (w == 0) ? 8 : (w == 1) ? 4 : 1;
    }
#else
    if (s_sectors < 0x100000u)
        return -12;
    if (send_cmd(6, 0x03B70200u, F_RESP | F_CRC, 1))   /* BUS_WIDTH = 8 */
        return -13;
    if (wait_tran())
        return -14;
    MMC[CTYPE] = 0x10000u;
#endif
    clk_gate(0x6C, 0);
    return 0;
}

#endif

uint32_t emmc_sectors(void)
{
    return s_sectors;
}

/* CMD17/CMD18 (+CMD12) on the selected instance; arg = card address. */
static int block_read(uint32_t arg, uint32_t count, void *buf)
{
    int ret, stop;

    clk_gate(CARD_GATE, 1);
    if (count == 1u) {
        ret = xfer_data(17, arg, buf, 512, 0);
    } else {
        ret = xfer_data(18, arg, buf, count << 9, 0);
        stop = send_cmd(12, RCA_ARG, F_RESP | F_CRC | F_STOP, 1);
        if (!ret)
            ret = stop;
    }
    clk_gate(CARD_GATE, 0);
    return ret;
}

#ifdef BOARD_AP30
int emmc_read(uint32_t lba, uint32_t count, void *buf)
{
    (void)lba; (void)buf;
    return count ? -30 : 0;
}
#else
int emmc_read(uint32_t lba, uint32_t count, void *buf)
{
    if (count == 0u)
        return 0;
    if (lba + count < lba || lba + count > s_sectors)
        return -30;
    select_mmc(0);
    return block_read(lba, count, buf);
}

#endif

static int raw_write(uint32_t lba, uint32_t count, const void *buf)
{
    int ret, r;

#ifdef BOARD_AP30
    /* AP30: writes only inside the user FAT32 volume (MBR at loader LBA
     * 0x83000 = physical 0x85000 on one unit, 0x84000 on another; ~214 MB,
     * docs/ap30/Hardware.md). The IDB (physical 0..0x1FFF, the boot loader:
     * never write it) and fw1/fw2 all end below 0x22000, so a floor under
     * AP30_WRITE_MIN means the layout probe went wrong: refuse everything,
     * including emmc_fw_write(). */
#define AP30_WRITE_MIN 0x40000u
    if (s_write_floor < AP30_WRITE_MIN || lba < s_write_floor)
        return -40;
#endif
    select_mmc(0);
    clk_gate(0x6C, 1);
    if (count == 1u) {
        ret = xfer_data(24, lba, (uint32_t *)buf, 512, 1);
    } else {
        ret = xfer_data(25, lba, (uint32_t *)buf, count << 9, 1);
        r = send_cmd(12, RCA_ARG, F_RESP | F_CRC | F_STOP, 1);
        if (!ret)
            ret = r;
    }
    r = wait_tran();                        /* programming done */
    if (!ret && r)
        ret = -31;
    clk_gate(0x6C, 0);
    return ret;
}

/* Fault path (startup/crash.c): the interrupted code may have left the eMMC
 * controller mid-transfer. Reset its state machine and FIFO (the registers
 * keep their values), re-latch the clock, stop any open card transfer, then
 * do a normal floor-checked write. Never returns to the interrupted code. */
int emmc_panic_write(uint32_t lba, uint32_t count, const void *buf)
{
#ifdef BOARD_AP30
    /* AP30: /.rechord lives on the SD card, so the CRASH sectors are card
     * LBAs. Same controller recovery, then an SD write. */
    select_mmc(1);
    clk_gate(0x19, 1);
    clk_gate(0x6C, 1);
    clk_gate(0x6B, 1);
    MMC[CTRL] = 3u;
    (void)wait_clear(CTRL, 3u, 5000);
    MMC[RINTSTS] = 0xFFFFFFFFu;
    (void)update_clock();
    (void)send_cmd(12, 0, F_RESP | F_CRC | F_STOP, 1);
    return sd_write(lba, count, buf);
#endif
    select_mmc(0);
    clk_gate(0x19, 1);
    clk_gate(0x6C, 1);
    MMC[CTRL] = 3u;                         /* controller + FIFO reset */
    (void)wait_clear(CTRL, 3u, 5000);
    MMC[RINTSTS] = 0xFFFFFFFFu;
    (void)update_clock();
    (void)send_cmd(12, RCA_ARG, F_RESP | F_CRC | F_STOP, 1);
    (void)wait_tran();
    return emmc_write(lba, count, buf);
}

#ifdef BOARD_AP30
int emmc_write(uint32_t lba, uint32_t count, const void *buf)
{
    (void)lba; (void)buf;
    return count ? -30 : 0;
}

uint32_t emmc_fw_sectors(void) { return 0; }

int emmc_fw_write(uint32_t rel, uint32_t count, const void *buf)
{
    (void)rel; (void)buf;
    return count ? -30 : 0;
}
#else
/* Refuses anything below the user volume: IDB and firmware slots are
 * never writable from here (also not before emmc_layout() succeeded). */
int emmc_write(uint32_t lba, uint32_t count, const void *buf)
{
    if (count == 0u)
        return 0;
    if (lba < s_write_floor || lba + count < lba || lba + count > s_sectors)
        return -30;
    return raw_write(lba, count, buf);
}

uint32_t emmc_fw_sectors(void)
{
    return s_fw_sectors;
}

/* Firmware area only: [EMMC_FW_BASE, EMMC_FW_BASE + emmc_fw_sectors()). */
int emmc_fw_write(uint32_t rel, uint32_t count, const void *buf)
{
    if (count == 0u || rel + count < rel || rel + count > s_fw_sectors)
        return -30;
    return raw_write(EMMC_FW_BASE + rel, count, buf);
}

#endif

/* ---- SD card (read-only, like the reference) ---- */

static uint32_t s_sd_sectors, s_sd_rca;
static int s_sd_hc, s_sd_4bit, s_cd_ready;

/* Card detect GPIO0.11, pulled up, 0 = card in (reference 0x03062c34). */
int sd_present(void)
{
    volatile uint32_t *gpio0 = (volatile uint32_t *)0x40160000u;

    if (!s_cd_ready) {
        GRF[1] = 0x00C00000u;                   /* GPIO0.11 -> GPIO */
        gpio0[1] &= ~(1u << 11);                /* input */
        GRF[5] = 0x00080008u;                   /* pull-up */
        delay_us(100);
        s_cd_ready = 1;
    }
    return !((gpio0[0x50 / 4] >> 11) & 1u);
}

static int sd_cmd(uint32_t idx, uint32_t arg, uint32_t flags)
{
    return send_cmd(idx, arg, flags, 0);
}

static int sd_acmd(uint32_t idx, uint32_t arg, uint32_t flags)
{
    if (sd_cmd(55, s_sd_rca << 16, F_RESP | F_CRC))
        return -1;
    return sd_cmd(idx, arg, flags);
}

static int sd_try_init(void)
{
    int v2 = 1;
    uint32_t i, r;

    s_sd_sectors = s_sd_rca = 0;
    s_sd_hc = s_sd_4bit = 0;
    if (!sd_present())
        return -1;
    select_mmc(1);
    clk_gate(0x18, 1);
    clk_gate(0x6B, 1);
    clk_reset(0x12, 0);
    CRU[0x30 / 4] = 0x009F009Fu;
    GRF[8] = 0xFC005400u;                       /* SD pinmux GPIO1.5..10 */
    GRF[9] = 0x003F0015u;
    delay_us(10);

    MMC[CTRL] = 7u;
    if (wait_clear(CTRL, 7u, 1000))
        return -20;
    MMC[FIFOTH] = 0x300F0010u;
    MMC[CTYPE] = 0;
    MMC[CLKSRC] = 0;
    MMC[TMOUT] = 0xFFFFFF40u;
    MMC[RINTSTS] = 0xFFFFFFFFu;
    MMC[INTMASK] = 0;
    MMC[PWREN] = 1;
    if (set_clock(400))
        return -2;
    delay_us(1000);

    sd_cmd(0, 0, F_INIT);
    delay_us(100);
    if (sd_cmd(8, 0x1AAu, F_RESP | F_CRC) == 0) {
        if ((MMC[RESP0] & 0xFFFu) != 0x1AAu)
            return -3;
    } else {
        v2 = 0;                                 /* SD 1.x */
    }
    for (i = 0; ; i++) {
        if (!sd_present())
            return -4;
        if (sd_cmd(55, 0, F_RESP | F_CRC))
            return -5;
        if (sd_cmd(41, v2 ? 0x40FF8000u : 0x00FF8000u, F_RESP) == 0 &&
            (MMC[RESP0] & 0x80000000u))
            break;
        if (i == 100u)
            return -6;
        delay_us(10000);
    }
    s_sd_hc = v2 && (MMC[RESP0] & 0x40000000u);
    if (sd_cmd(2, 0, F_RESP | F_LONG | F_CRC))
        return -7;
    for (i = 0; i < 3u && !s_sd_rca; i++) {
        if (sd_cmd(3, 0, F_RESP | F_CRC))
            return -8;
        s_sd_rca = MMC[RESP0] >> 16;
    }
    if (!s_sd_rca)
        return -9;
    if (sd_cmd(9, s_sd_rca << 16, F_RESP | F_LONG | F_CRC))
        return -10;
    if (MMC[RESP0 + 3] >> 30 == 0) {            /* CSD 1.0 (SDSC) */
        uint32_t c_size = ((MMC[RESP0 + 2] & 0x3FFu) << 2 | MMC[RESP0 + 1] >> 30) + 1u;
        uint32_t mult = (MMC[RESP0 + 1] >> 15) & 7u, bl = (MMC[RESP0 + 2] >> 16) & 15u;
        s_sd_sectors = (uint32_t)(((uint64_t)c_size << (mult + 2u) << bl) >> 9);
    } else {                                    /* CSD 2.0: (C_SIZE+1) * 512 KiB */
        r = ((MMC[RESP0 + 2] & 0x3Fu) << 16 | MMC[RESP0 + 1] >> 16) + 1u;
        s_sd_sectors = r >> 22 ? 0xFFFFFFFFu : r << 10;
    }
    if (s_sd_sectors == 0u)
        return -11;
    if (set_clock(24000))
        return -12;
    if (send_cmd(7, s_sd_rca << 16, F_RESP | F_CRC, 1))
        return -13;
    if (!s_sd_hc && sd_cmd(16, 512, F_RESP | F_CRC))
        return -14;
    sd_acmd(42, 0, F_RESP | F_CRC);             /* card-detect pull-up off */
    if (sd_acmd(6, 2, F_RESP | F_CRC) == 0) {   /* 4-bit bus */
        MMC[CTYPE] = 1;
        s_sd_4bit = 1;
    }
    clk_gate(0x6B, 0);
    return 0;
}

static void sd_off(void)
{
    select_mmc(1);
    clk_gate(0x6B, 1);
    MMC[CLKENA] = 0;
    update_clock();
    clk_gate(0x6B, 0);
    clk_gate(0x18, 0);
}

int sd_init(void)
{
    int r = sd_try_init();

    if (r) {
        if (r != -1)
            sd_off();
        s_sd_sectors = 0;
    }
    return r;
}

uint32_t sd_sectors(void) { return s_sd_sectors; }
int sd_is_hc(void)        { return s_sd_hc; }
int sd_bus_width(void)    { return s_sd_4bit ? 4 : 1; }

/* Diagnostics: the last failed SD block transfer (code, LBA, 'r'/'w'). */
int sd_last_err;
uint32_t sd_last_lba;
char sd_last_op;

static int sd_note(int ret, uint32_t lba, char op)
{
    if (ret) {
        sd_last_err = ret;
        sd_last_lba = lba;
        sd_last_op = op;
    }
    return ret;
}

/* A card that browns out for a moment (the backlight switching on at a
 * wake is the suspect) drops back to idle and forgets its address: card
 * detect still reads "in", but every command after that fails until the card
 * is set up again. One failed transfer re-initialises the SAME card (same
 * size) and the caller retries once; a card that will not come back reads as
 * unmounted, which the UI's SD watcher then re-probes. */
unsigned sd_reinits;

static int sd_reinit(void)
{
    uint32_t sec = s_sd_sectors;

    sd_reinits++;
    if (sd_init() == 0 && s_sd_sectors == sec)   /* failed: clocks off too */
        return 0;
    s_sd_sectors = 0;
    return -1;
}

int sd_read(uint32_t lba, uint32_t count, void *buf)
{
    int ret;

    if (count == 0u)
        return 0;
    if (!s_sd_sectors || lba + count < lba || lba + count > s_sd_sectors)
        return sd_note(-30, lba, 'r');
    select_mmc(1);
    ret = block_read(s_sd_hc ? lba : lba << 9, count, buf);
    /* Note the failure that set the reinit off: the "sd: reinit" line shows
     * it, also when the retry then succeeds (sd_note keeps only errors). */
    if (sd_note(ret, lba, 'r') && sd_reinit() == 0)
        ret = block_read(s_sd_hc ? lba : lba << 9, count, buf);
    return sd_note(ret, lba, 'r');
}

#ifdef BOARD_AP30
/* SD block write (CMD24/CMD25 + CMD12), then CMD13 until the card is back in
 * TRAN. The AP30's internal storage (an SD NAND on the EMMC host) has no
 * driver yet, so Aerogel keeps its files on the card. Bounds = the card. */
static int sd_write_once(uint32_t lba, uint32_t count, const void *buf)
{
    uint32_t arg, i;
    int ret, r;

    select_mmc(1);
    clk_gate(0x6B, 1);
    arg = s_sd_hc ? lba : lba << 9;
    if (count == 1u) {
        ret = xfer_data(24, arg, (uint32_t *)buf, 512, 1);
    } else {
        ret = xfer_data(25, arg, (uint32_t *)buf, count << 9, 1);
        r = send_cmd(12, 0, F_RESP | F_CRC | F_STOP, 1);
        if (!ret)
            ret = r;
    }
    for (i = 0; ; i++) {                    /* programming done: TRAN, ready */
        uint32_t st;

        if (send_cmd(13, s_sd_rca << 16, F_RESP | F_CRC, 0)) {
            if (!ret)
                ret = -31;
            break;
        }
        st = MMC[RESP0];
        if ((st & 0x100u) && ((st >> 9) & 0xFu) == 4u)
            break;
        if (i == 500000u) {                 /* ~5 s */
            if (!ret)
                ret = -32;
            break;
        }
        delay_us(10);
    }
    clk_gate(0x6B, 0);
    return ret;
}

int sd_write(uint32_t lba, uint32_t count, const void *buf)
{
    int ret;

    if (count == 0u)
        return 0;
    if (!s_sd_sectors || lba + count < lba || lba + count > s_sd_sectors)
        return sd_note(-30, lba, 'w');
    if (!sd_present())
        return sd_note(-33, lba, 'w');
    ret = sd_write_once(lba, count, buf);
    if (sd_note(ret, lba, 'w') && sd_reinit() == 0)
        ret = sd_write_once(lba, count, buf);   /* whole sectors: safe to redo */
    return sd_note(ret, lba, 'w');
}
#endif

#ifdef BOARD_AP30
int emmc_layout(uint32_t *user_start)
{
    (void)user_start;
    return -3;
}
#else
static uint32_t s_buf[256];

/* exFAT/FAT boot sector or an MBR with a first partition (reference
 * 0x03052a1c). */
static int is_volume_start(uint32_t lba)
{
    const uint8_t *b = (const uint8_t *)s_buf;

    if (lba >= s_sectors || emmc_read(lba, 1, s_buf) ||
        b[0x1FE] != 0x55 || b[0x1FF] != 0xAA)
        return 0;
    if (memcmp(b + 3, "EXFAT   ", 8) == 0 ||
        ((b[0] & 0xFD) == 0xE9 && (b[0x0B] | b[0x0C] << 8) == 0x200))
        return 1;
    return (b[0x1BE] & 0x7F) == 0 && b[0x1C2] != 0 &&
           (b[0x1C6] | b[0x1C7] | b[0x1C8] | b[0x1C9]) != 0;
}

/* IDB copies at LBA 0x40 + n*0x400: sector 0 magic (RC4'd 0x0FF0AA55),
 * "NANO" chip tag at +0x20A, system size in MiB at +0x202. The volume
 * normally starts right after the firmware area; otherwise the reference
 * scans forward in 1 MiB steps (this unit: 0x24000 holds a "SAVE" block,
 * the volume is at 0x88000). */
int emmc_layout(uint32_t *user_start)
{
    const uint8_t *b = (const uint8_t *)s_buf;

#ifdef BOARD_AP30
    /* AP30: no IDB walk. The user volume's MBR sits on a 1 MiB boundary
     * (backup: absolute LBA 0x85000; 0x84000 on a unit whose IDB system
     * zone is 60 MiB, not 62); the search starts at AP30_WRITE_MIN so
     * nothing in the firmware area can ever become the write floor.
     * Caution: the stock reserved partition before the user volume can hold
     * a stale MBR + FAT32 (one unit: absolute LBA 0x73000), which this scan
     * would take first. Stock computes the start instead: 0x2000 + IDB
     * system zone + 200 MiB. */
    (void)b;
    for (uint32_t lba = 0x40000u; lba < s_sectors; lba += 0x800u) {
        if (is_volume_start(lba)) {
            *user_start = s_write_floor = lba;
            s_fw_sectors = 0;           /* firmware area: never writable */
            return 0;
        }
    }
    return -3;
#endif
    for (uint32_t n = 0; n < 5u; n++) {
        uint32_t fw;

        if (emmc_read(0x40u + n * 0x400u, 2, s_buf) || s_buf[0] != 0xFCDC8C3Bu ||
            memcmp(b + 0x20A, "NANO", 4) != 0)
            continue;
        fw = (uint32_t)(b[0x202] | b[0x203] << 8) * 0x800u;
        if (fw == 0u || fw > s_sectors - 0x2000u)
            continue;
        for (uint32_t off = fw; off < 0x100000u; off += 0x800u) {
            if (is_volume_start(0x2000u + off)) {
                *user_start = s_write_floor = 0x2000u + off;
                s_fw_sectors = fw;
                return 0;
            }
        }
        return -2;
    }
    return -1;
}
#endif
