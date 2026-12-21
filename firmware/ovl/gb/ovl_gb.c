/*
 * ovl_gb.c -- Game Boy / Game Boy Color emulator overlay for Core B
 *             (Walnut-CGB, MIT).
 *
 * Not a codec: bb_main.c starts it with IPC_C_GAME, and its entry runs the
 * game until the AP asks it to quit (player/ovl_abi.h, ovl_game_ctl_t).
 *
 * Split of work:
 *   Core B (here)  emulates DMG / CGB at 59.73 frames/s, writes each frame as
 *                  RGB565 (160x144x2 = 46080 B) into the idle PCM ring at
 *                  IPC_RING_BASE, keeps cartridge RAM.
 *   AP (game_ap.c) reads the buttons into ctl->keys, scales the frame onto
 *                  the panel, loads/saves <rom>.sav, serves the ROM file
 *                  through the A->B file ring like a music track.
 *
 * ROM: bank 0 (16 KiB) stays resident; the switchable banks are cached in
 * 1 KiB pages (GB_SLOTS of them, round-robin replacement) and fetched from
 * the file ring on a miss. A page table maps ROM page -> slot, so a hit is
 * one table read. No sound.
 */
#include <stdint.h>
#include <string.h>

#include "ovl_abi.h"
#include "ipc_shared.h"

#define ENABLE_SOUND            1
#define ENABLE_LCD              1
#define WALNUT_FULL_GBC_SUPPORT 1
#define WALNUT_GB_12_COLOUR     1
struct gb_s; /* forward-decl so walnut_cgb.h prototypes at line 81 bind file scope */
static uint8_t audio_read(const uint16_t addr);
static void audio_write(const uint16_t addr, const uint8_t val);
#include "walnut_cgb/walnut_cgb.h"

#if WALNUT_GB_RGB565_BIGENDIAN != 0
#error "AP30 panel expects little-endian host-order RGB565 pixels"
#endif

#define PAGE_BITS     10u
#define PAGE_BYTES    (1u << PAGE_BITS)
#ifndef GB_SLOTS
#define GB_SLOTS      20u
#endif
#define MAX_ROM_PAGES 8192u            /* 8 MiB: the largest MBC5 ROM */
#define CRAM_MAX      32768u
/* One DMG/CGB frame: 70224 clocks at 4.194304 MHz = 16.742 ms, in Core B
 * cycles at 200 MHz (bb_telem.h BT_PERIOD = 1 ms). */
#define FRAME_CYC     3348540u

/* Classic DMG shades (RGB565, matching game_ap.c). */
static const uint16_t k_dmg_shade[4] = { 0xE7DAu, 0x8E0Eu, 0x3A87u, 0x0841u };

/* Header words, the emulator, then cart RAM: one contiguous block the AP
 * stores as a checkpoint file (up to cram_size of the RAM) and reads back. */
static struct {
    uint32_t hdr[GAME_ST_HDR];
    struct gb_s gb;
    uint8_t cram[CRAM_MAX];
} s_st;
#define s_gb   s_st.gb
#define s_cram s_st.cram
static uint8_t  s_bank0[16384];
static uint8_t  s_slot[GB_SLOTS][PAGE_BYTES];
static uint16_t s_slot_page[GB_SLOTS];
static uint8_t  s_map[MAX_ROM_PAGES];  /* slot + 1, 0 = not cached */
static unsigned s_hand;
#ifndef OVL_HOST
_Static_assert((uint32_t)OVL_GAME_W * (uint32_t)OVL_GAME_H * 2u <= IPC_RING_BYTES,
               "RGB565 framebuffer must fit in idle PCM ring");
static uint16_t *const s_fb = (uint16_t *)IPC_RING_BASE;
#else
static uint16_t s_fb[OVL_GAME_W * OVL_GAME_H];
#endif
static uint32_t s_cram_size;
static long     s_rom_size;
static codec_io_t *s_io;
static uint32_t s_fail;                /* GAME_ERR_* raised inside a frame */
static ovl_game_ctl_t *C;
static const ovl_svc_t *S;

/* ---- silent APU register stub -------------------------------------------- */
/* Walnut-CGB's ENABLE_SOUND==0 fallback has two bugs: it indexes ortab by
 * (addr - 0xFF00) instead of (addr - 0xFF10), and it lets games write the
 * read-only channel-active bits 0..3 of NR52 (0xFF26). Games like Zelda:
 * Oracle of Seasons/Ages loop forever polling NR52 bit 2 after disabling
 * wave channel 3 (NR30 = 0). Back APU registers in s_gb.hram_io[0x10..0x3F]
 * (0 extra RAM, preserved in checkpoints) with hardware-accurate NR52. */
static uint8_t audio_read(const uint16_t addr)
{
    static const uint8_t ortab[48] = {
        /* 0xFF10..0xFF14 (Ch1) */ 0x80, 0x3F, 0x00, 0xFF, 0xBF,
        /* 0xFF15..0xFF19 (Ch2) */ 0xFF, 0x3F, 0x00, 0xFF, 0xBF,
        /* 0xFF1A..0xFF1E (Ch3) */ 0x7F, 0xFF, 0x9F, 0xFF, 0xBF,
        /* 0xFF1F..0xFF23 (Ch4) */ 0xFF, 0xFF, 0x00, 0x00, 0xBF,
        /* 0xFF24..0xFF26 (Ctl) */ 0x00, 0x00, 0x70,
        /* 0xFF27..0xFF2F (---) */ 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
        /* 0xFF30..0xFF3F (Wav) */ 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                   0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };

    if (addr < 0xFF10u || addr > 0xFF3Fu)
        return 0xFF;
    if (addr == 0xFF26u)
        return (uint8_t)((s_gb.hram_io[0x26] & 0x80u) | 0x70u);
    return (uint8_t)(s_gb.hram_io[addr - 0xFF00u] | ortab[addr - 0xFF10u]);
}

static void audio_write(const uint16_t addr, const uint8_t val)
{
    if (addr < 0xFF10u || addr > 0xFF3Fu)
        return;
    if (addr == 0xFF26u) {
        if ((val & 0x80u) == 0) {
            memset(&s_gb.hram_io[0x10], 0, 0x16u);
            s_gb.hram_io[0x26] = 0x00;
        } else {
            s_gb.hram_io[0x26] = 0x80u;
        }
        return;
    }
    if (addr >= 0xFF30u || (s_gb.hram_io[0x26] & 0x80u) != 0)
        s_gb.hram_io[addr - 0xFF00u] = val;
}

static inline void dmb(void)
{
#ifndef OVL_HOST
    __asm__ volatile("dmb" ::: "memory");
#endif
}

/* ---- ROM ----------------------------------------------------------------- */

static int rom_fetch(uint32_t off, uint8_t *dst, uint32_t n)
{
    if (s_io->seek(s_io->ctx, (long)off) != (long)off)
        return -1;
    while (n > 0) {
        long r = s_io->read(s_io->ctx, dst, (long)n);

        if (r <= 0)
            return -1;
        dst += r;
        n -= (uint32_t)r;
    }
    return 0;
}

static uint8_t rom_miss(uint32_t page, uint32_t addr)
{
    unsigned s = s_hand;
    uint32_t off = page << PAGE_BITS, n = PAGE_BYTES;

    s_hand = (s_hand + 1u) % GB_SLOTS;
    if (s_slot_page[s] != 0xFFFFu)
        s_map[s_slot_page[s]] = 0;
    s_slot_page[s] = 0xFFFFu;
    if ((long)(off + n) > s_rom_size)
        n = (uint32_t)(s_rom_size - (long)off);
    if (rom_fetch(off, s_slot[s], n) != 0) {
        s_fail = GAME_ERR_ROM;
        return 0xFF;
    }
    s_slot_page[s] = (uint16_t)page;
    s_map[page] = (uint8_t)(s + 1u);
    C->misses++;
    return s_slot[s][addr & (PAGE_BYTES - 1u)];
}

static uint8_t gb_rom_read(struct gb_s *gb, const uint_fast32_t addr)
{
    uint32_t page;
    unsigned m;

    (void)gb;
    if (addr < sizeof s_bank0)
        return s_bank0[addr];
    if ((long)addr >= s_rom_size)
        return 0xFF;
    page = (uint32_t)addr >> PAGE_BITS;
    m = s_map[page];
    if (m != 0)
        return s_slot[m - 1u][addr & (PAGE_BYTES - 1u)];
    return rom_miss(page, (uint32_t)addr);
}

static uint16_t gb_rom_read_16bit(struct gb_s *gb, const uint_fast32_t addr)
{
    uint32_t a = (uint32_t)addr;

    if (a + 1u < sizeof s_bank0)
        return (uint16_t)((uint16_t)s_bank0[a] |
                          ((uint16_t)s_bank0[a + 1u] << 8));
    if ((long)(a + 1u) < s_rom_size) {
        uint32_t off = a & (PAGE_BYTES - 1u);
        if (off <= PAGE_BYTES - 2u) {
            unsigned m = s_map[a >> PAGE_BITS];
            if (m != 0) {
                const uint8_t *p = &s_slot[m - 1u][off];
                return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
            }
        }
    }
    return (uint16_t)((uint16_t)gb_rom_read(gb, a) |
                      ((uint16_t)gb_rom_read(gb, a + 1u) << 8));
}

static uint32_t gb_rom_read_32bit(struct gb_s *gb, const uint_fast32_t addr)
{
    uint32_t a = (uint32_t)addr;

    if (a + 3u < sizeof s_bank0)
        return (uint32_t)s_bank0[a] |
               ((uint32_t)s_bank0[a + 1u] << 8) |
               ((uint32_t)s_bank0[a + 2u] << 16) |
               ((uint32_t)s_bank0[a + 3u] << 24);
    if ((long)(a + 3u) < s_rom_size) {
        uint32_t off = a & (PAGE_BYTES - 1u);
        if (off <= PAGE_BYTES - 4u) {
            unsigned m = s_map[a >> PAGE_BITS];
            if (m != 0) {
                const uint8_t *p = &s_slot[m - 1u][off];
                return (uint32_t)p[0] |
                       ((uint32_t)p[1] << 8) |
                       ((uint32_t)p[2] << 16) |
                       ((uint32_t)p[3] << 24);
            }
        }
    }
    return (uint32_t)gb_rom_read(gb, a) |
           ((uint32_t)gb_rom_read(gb, a + 1u) << 8) |
           ((uint32_t)gb_rom_read(gb, a + 2u) << 16) |
           ((uint32_t)gb_rom_read(gb, a + 3u) << 24);
}

/* ---- cartridge RAM, LCD, errors -------------------------------------------- */

static uint8_t gb_cram_read(struct gb_s *gb, const uint_fast32_t addr)
{
    (void)gb;
    return addr < s_cram_size ? s_cram[addr] : 0xFF;
}

static void gb_cram_write(struct gb_s *gb, const uint_fast32_t addr, const uint8_t val)
{
    (void)gb;
    if (addr < s_cram_size && s_cram[addr] != val) {
        s_cram[addr] = val;
        C->cram_gen++;
    }
}

static void gb_err(struct gb_s *gb, const enum gb_error_e e, const uint16_t addr)
{
    (void)gb;
    (void)e;
    (void)addr;
    s_fail = GAME_ERR_CPU;
}

/* Write one 160-pixel RGB565 scanline into the shared framebuffer. */
static void gb_line(struct gb_s *gb, const uint8_t *px, const uint_fast8_t line)
{
    uint16_t *d;
    int x;

    if (line >= OVL_GAME_H)
        return;
    d = s_fb + (uint32_t)line * OVL_GAME_W;
    if (gb->cgb.cgbMode) {
        for (x = 0; x < OVL_GAME_W; x++)
            d[x] = gb->cgb.fixPalette[px[x] & 0x3Fu];
    } else {
        for (x = 0; x < OVL_GAME_W; x++)
            d[x] = k_dmg_shade[px[x] & 3u];
    }
    if (line == OVL_GAME_H - 1) {
        dmb();
        C->shown++;                     /* a complete new picture */
    }
}

/* ---- entry ------------------------------------------------------------------- */

static void finish(uint32_t err)
{
    if (s_io != 0)
        S->io_close(s_io);
    s_io = 0;
    C->error = err;
    dmb();
    C->state = err ? GAME_ST_ERROR : GAME_ST_DONE;
    dmb();
}

#ifdef OVL_HOST
void gb_host_idle(void);                  /* harness: plays the AP's part */
const uint16_t *const gb_host_fb16 = s_fb; /* ctl->fb is 32-bit */
uint8_t *const gb_host_cram = s_cram;      /* ctl->cram is 32-bit */
#endif

static void idle_wait(void)
{
#ifndef OVL_HOST
    __asm__ volatile("wfi" ::: "memory");   /* SysTick wakes every 1 ms */
#else
    gb_host_idle();
#endif
}

#ifdef OVL_HOST
uint8_t *gb_host_st(void) { return (uint8_t *)&s_st; }  /* ctl->st is 32-bit */
#endif

/* After the AP read a checkpoint over s_st (C->restore): the stored
 * function pointers belong to whichever gb.bin saved it, so set them again. */
static void relink(void)
{
    if (!C->restore)
        return;
    s_gb.gb_rom_read = gb_rom_read;
    s_gb.gb_rom_read_16bit = gb_rom_read_16bit;
    s_gb.gb_rom_read_32bit = gb_rom_read_32bit;
    s_gb.gb_cart_ram_read = gb_cram_read;
    s_gb.gb_cart_ram_write = gb_cram_write;
    s_gb.gb_error = gb_err;
    s_gb.gb_serial_tx = 0;
    s_gb.gb_serial_rx = 0;
    s_gb.gb_bootrom_read = 0;
    s_gb.display.lcd_draw_line = gb_line;
    C->restore = 0;
}

static void run(void)
{
    char title[17];
    size_t ram = 0;
    uint32_t next;
    unsigned i;

    for (i = 0; i < GB_SLOTS; i++)
        s_slot_page[i] = 0xFFFFu;
    s_io = S->io_open();
    if (s_io == 0) {
        finish(GAME_ERR_ROM);
        return;
    }
    s_rom_size = s_io->size(s_io->ctx);
    if (s_rom_size < 0x150 || s_rom_size > (long)MAX_ROM_PAGES * (long)PAGE_BYTES ||
        rom_fetch(0, s_bank0, s_rom_size < (long)sizeof s_bank0
                                  ? (uint32_t)s_rom_size : (uint32_t)sizeof s_bank0) != 0) {
        finish(GAME_ERR_ROM);
        return;
    }
    if (gb_init(&s_gb, gb_rom_read, gb_rom_read_16bit, gb_rom_read_32bit,
                gb_cram_read, gb_cram_write, gb_err, 0) != GB_INIT_NO_ERROR) {
        finish(GAME_ERR_CART);
        return;
    }
    if (gb_get_save_size_s(&s_gb, &ram) != 0 || ram > CRAM_MAX) {
        finish(GAME_ERR_RAM);
        return;
    }
    s_cram_size = (uint32_t)ram;
    gb_init_lcd(&s_gb, gb_line);
    memset(title, 0, sizeof title);
    gb_get_rom_name(&s_gb, title);
    memcpy(C->title, title, sizeof C->title);

    C->fb = (uint32_t)(uintptr_t)s_fb;
    C->fb_fmt = GAME_FB_RGB565;
    C->cram = (uint32_t)(uintptr_t)s_cram;
    C->cram_size = s_cram_size;
    C->st = (uint32_t)(uintptr_t)&s_st;
    C->st_size = (uint32_t)((uintptr_t)s_cram - (uintptr_t)&s_st) + s_cram_size;
    dmb();
    C->state = GAME_ST_READY;           /* AP: load the save, then go */
    dmb();
    while (!C->go && !C->quit)
        idle_wait();
    if (C->quit) {
        finish(0);
        return;
    }
    relink();
    C->state = GAME_ST_RUN;

    next = S->now();
    while (!C->quit) {
        uint32_t t0, late;

        if (C->pause) {                 /* AP menu: hold, then resume in step */
            C->state = GAME_ST_PAUSED;  /* between frames: s_st is stable */
            while (C->pause && !C->quit)
                idle_wait();
            relink();                   /* a checkpoint may have been loaded */
            C->state = GAME_ST_RUN;
            next = S->now();
            continue;
        }
        t0 = S->now();

        if (C->reset) {
            gb_reset(&s_gb);
            C->reset = 0;
        }
        s_gb.direct.joypad = (uint8_t)~C->keys;     /* active low */
        gb_run_frame(&s_gb);
        C->frame_cyc = S->now() - t0;
        C->frame++;
        if (s_fail) {
            finish(s_fail);
            return;
        }
        /* Real-time pacing; a run of slow frames (ROM page loads) does not
         * make the emulator race afterwards. */
        next += FRAME_CYC;
        late = S->now() - next;
        if ((int32_t)late > (int32_t)(3u * FRAME_CYC))
            next = S->now();
        /* Behind real time: skip rendering every other frame (the LCD
         * drawing is a large part of a frame's cost); back on schedule:
         * draw every frame again. */
        s_gb.direct.frame_skip = (int32_t)late > 0;
        while ((int32_t)(S->now() - next) < 0 && !C->quit)
            idle_wait();
#ifdef OVL_HOST
        if (C->quit)
            break;
#endif
    }
    finish(0);
}

#ifndef OVL_HOST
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
    C = (ovl_game_ctl_t *)OVL_GAME_CTL;
    S = svc;
    if (svc == 0 || svc->abi != OVL_ABI)
        return 0;
    C->state = GAME_ST_BOOT;
    if ((uintptr_t)_ovl_bss_end > OVL_GAME_CTL) {
        finish(GAME_ERR_MEM);
        return 0;
    }
    run();
    return 0;                           /* not a codec: B goes back to idle */
}

/* libc pieces the emulator needs (no ovl_rt.c in this overlay). */
void abort(void)
{
    s_fail = GAME_ERR_CPU;
    for (;;)
        ;
}
#else
void gb_host_run(ovl_game_ctl_t *ctl, const ovl_svc_t *svc)
{
    C = ctl;
    S = svc;
    C->state = GAME_ST_BOOT;
    run();
}
#endif
