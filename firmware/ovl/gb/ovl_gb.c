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
 * ROM: bank 0 (16 KiB) stays resident; switchable banks are cached in 1 KiB
 * L1 pages (78-110 KiB depending on cart RAM size) across OVL .bss, the
 * IPC_RING_BASE tail, IPC_FILE2_BASE, unused IPC_SHARED_BASE tail, unused
 * s_st.cram tail, and -- once AP switches to L2 page-cache mode at C->go --
 * the 30 KiB tail of IPC_FILE_BASE, backed by AP's 112 KiB (28x4 KiB) L2.
 * Sound: 4-channel integer GB/GBC APU (gb_apu.h) at 22,050 Hz stereo PCM,
 * 2x linearly upsampled to 44,100 Hz on the AP's I2S TX ISR.
 */
#include <stdint.h>
#include <string.h>

#include "ovl_abi.h"
#include "ipc_shared.h"
#include "gb_apu.h"

#define ENABLE_SOUND            1
#define ENABLE_LCD              1
#define WALNUT_FULL_GBC_SUPPORT 1
#define WALNUT_GB_12_COLOUR     1
#ifndef GB_HIGH_LCD_ACCURACY
#define GB_HIGH_LCD_ACCURACY    1
#endif
#define WALNUT_GB_HIGH_LCD_ACCURACY GB_HIGH_LCD_ACCURACY
#ifndef GB_DUALFETCH
#define GB_DUALFETCH            0
#endif

#ifndef PAGE_BITS
#define PAGE_BITS     10u              /* 1 KiB L1 pages (won Zelda seek sweep) */
#endif
#define PAGE_BYTES    (1u << PAGE_BITS)
#define MAX_ROM_BYTES (8u * 1024u * 1024u) /* 8 MiB: largest MBC5 ROM */
#define MAX_ROM_PAGES (MAX_ROM_BYTES >> PAGE_BITS)
#define MAP_PAGES     4096u            /* 4 KiB direct map covers 0..4 MiB */
#define FB_BYTES      ((uint32_t)OVL_GAME_W * (uint32_t)OVL_GAME_H * 2u)
#define GB_PCM_FRAMES 2048u            /* 93 ms @ 22050 Hz stereo int16 */
#define GB_PCM_TARGET 1792u            /* ~81 ms target fill */
#define GB_PCM_BYTES  (GB_PCM_FRAMES * 4u)
#define GB_PCM_BASE   (IPC_RING_BASE + FB_BYTES)
#define GB_RING_BASE  (GB_PCM_BASE + GB_PCM_BYTES)
#define GB_RING_AVAIL (IPC_RING_BYTES - FB_BYTES - GB_PCM_BYTES)
#define GB_RING_SLOTS (GB_RING_AVAIL / PAGE_BYTES)
#define GB_FILE2_SLOTS (IPC_FILE2_BYTES / PAGE_BYTES)
#define GB_SH_BASE    (IPC_SHARED_BASE + 1024u)
#define GB_SH_SLOTS   3u               /* unused tail of control block */
#ifndef GB_OVL_SLOTS
# if PAGE_BITS == 10u
#  define GB_OVL_SLOTS 18u
# elif PAGE_BITS == 11u
#  define GB_OVL_SLOTS 12u
# else
#  define GB_OVL_SLOTS 6u
# endif
#endif
#ifndef L2_ALIGN
#define L2_ALIGN      2048u            /* match AP bfs.c 2 KiB page cache */
#endif
#define GB_FILE_BASE  (IPC_FILE_BASE + L2_ALIGN)
#define GB_FILE_AVAIL (IPC_FILE_BYTES - L2_ALIGN)
#define GB_FILE_SLOTS (GB_FILE_AVAIL / PAGE_BYTES)
#define CRAM_MAX      32768u
#define GB_FIXED_SLOTS (GB_OVL_SLOTS + GB_RING_SLOTS + GB_FILE2_SLOTS + GB_SH_SLOTS)
#define GB_MAX_SLOTS  (GB_FIXED_SLOTS + (CRAM_MAX >> PAGE_BITS) + GB_FILE_SLOTS)
#define CTRL          ((volatile uint32_t *)IPC_SHARED_BASE)

_Static_assert(GB_PCM_TARGET <= GB_PCM_FRAMES && GB_PCM_TARGET >= 768u,
               "PCM target fill within ring");
_Static_assert(IPC_SH_COUNT * 4u <= 1024u,
               "CTRL block must stay below GB_SH_BASE");
_Static_assert(GB_SH_BASE + GB_SH_SLOTS * PAGE_BYTES <= IPC_RING_BASE,
               "L1 shared pool must fit below IPC_RING_BASE");
_Static_assert(GB_MAX_SLOTS > 0u && GB_MAX_SLOTS <= 255u,
               "s_map holds 1-based uint8_t slot");
_Static_assert(FB_BYTES + GB_PCM_BYTES + GB_RING_SLOTS * PAGE_BYTES <= IPC_RING_BYTES,
               "RGB565 fb + PCM ring + L1 ring pool must fit in IPC_RING_BASE");
_Static_assert(GB_FILE2_SLOTS * PAGE_BYTES <= IPC_FILE2_BYTES,
               "L1 file2 pool must fit in IPC_FILE2_BASE");
_Static_assert(L2_ALIGN >= 512u && (L2_ALIGN & (L2_ALIGN - 1u)) == 0u,
               "L2_ALIGN must be a power of two >= 512");
_Static_assert(L2_ALIGN + GB_FILE_SLOTS * PAGE_BYTES <= IPC_FILE_BYTES,
               "L2 transfer window + L1 file pool must fit in IPC_FILE_BASE");

/* Forward-declared hot cache state for OVL_GB_DIRECT_MEM inline accessors. */
static uint8_t  s_bank0[16384];
static uint8_t *s_slot_ptr[GB_MAX_SLOTS + 1];  /* 1-based; index 0 unused */
static uint8_t  s_ref[GB_MAX_SLOTS + 1];       /* Clock second-chance bit */
static uint8_t  s_map[MAP_PAGES];              /* 1-based slot index, 0 = miss */
static uint8_t *s_cram_ptr;
static uint32_t s_cram_size;
static ovl_game_ctl_t *C;

static uint8_t rom_miss(uint32_t page, uint32_t addr);

static uint8_t gb_rom_read_slow(uint32_t addr);

static inline uint8_t ovl_rom_read_bank0(uint16_t addr)
{
    return s_bank0[addr];
}

static inline uint8_t ovl_rom_read_bankN(uint32_t rom_addr)
{
    uint32_t page = rom_addr >> PAGE_BITS;
    if (__builtin_expect(page < MAP_PAGES, 1)) {
        unsigned m = s_map[page];
        if (__builtin_expect(m != 0u, 1)) {
            s_ref[m] = 1u;
            return s_slot_ptr[m][rom_addr & (PAGE_BYTES - 1u)];
        }
    }
    return gb_rom_read_slow(rom_addr);
}

static inline uint8_t ovl_cram_read(uint32_t addr)
{
    return addr < s_cram_size ? s_cram_ptr[addr] : 0xFF;
}

static inline void ovl_cram_write(uint32_t addr, uint8_t val)
{
    if (addr < s_cram_size && s_cram_ptr[addr] != val) {
        s_cram_ptr[addr] = val;
        C->cram_gen++;
    }
}

#define OVL_GB_DIRECT_MEM 1
struct gb_s; /* forward-decl so walnut_cgb.h prototypes at line 81 bind file scope */
static uint8_t audio_read(const uint16_t addr);
static void audio_write(const uint16_t addr, const uint8_t val);
#include "walnut_cgb/walnut_cgb.h"

#if WALNUT_GB_RGB565_BIGENDIAN != 0
#error "AP30 panel expects little-endian host-order RGB565 pixels"
#endif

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
#ifndef OVL_HOST
static uint8_t  s_ovl_pool[GB_OVL_SLOTS][PAGE_BYTES];
static uint16_t *const s_fb = (uint16_t *)IPC_RING_BASE;
static int16_t  *const s_pcm = (int16_t *)GB_PCM_BASE;
#else
#define AP_L2_SLOTS 56u                /* mirror AP 112 KiB display_fb cache */
static uint8_t  s_host_pool[GB_MAX_SLOTS][PAGE_BYTES];
static uint8_t  s_l2_data[AP_L2_SLOTS][L2_ALIGN];
static uint32_t s_l2_tag[AP_L2_SLOTS];
static uint16_t s_l2_len[AP_L2_SLOTS];
static uint8_t  s_l2_ref[AP_L2_SLOTS];
static uint32_t s_l2_hand;
static __attribute__((aligned(4))) uint16_t s_fb[OVL_GAME_W * OVL_GAME_H];
static int16_t  s_pcm_tmp[384 * 2];
#endif
static gb_apu_t s_apu;
static uint32_t s_pcm_rem;
static uint16_t s_slot_page[GB_MAX_SLOTS + 1]; /* 1-based ROM page tag */
static unsigned s_hand;
static unsigned s_perm_slots;
static unsigned s_active_slots;
static int      s_l2_valid;
static uint32_t s_l1_misses;
static long     s_rom_size;
static codec_io_t *s_io;
static uint32_t s_fail;                /* GAME_ERR_* raised inside a frame */
static const ovl_svc_t *S;

/* ---- 4-channel integer GB/GBC APU (gb_apu.h) ----------------------------- */
static uint8_t audio_read(const uint16_t addr)
{
    return gb_apu_read(&s_apu, s_gb.hram_io, addr);
}

static void audio_write(const uint16_t addr, const uint8_t val)
{
    gb_apu_write(&s_apu, s_gb.hram_io, addr, val);
}

static inline void dmb(void)
{
#ifndef OVL_HOST
    __asm__ volatile("dmb" ::: "memory");
#endif
}

/* ---- ROM ----------------------------------------------------------------- */

static void copy_from_ring(uint8_t *dst, uint32_t pos, uint32_t n)
{
    uint32_t first = IPC_FILE_BYTES - pos;
    uint32_t m = n < first ? n : first;
    uint32_t i;

    if ((((pos | (uint32_t)(uintptr_t)dst | m) & 3u) == 0u)) {
        const volatile uint32_t *s32 =
            (const volatile uint32_t *)(IPC_FILE_BASE + pos);
        uint32_t *d32 = (uint32_t *)dst;
        uint32_t w = m >> 2;
        for (i = 0; i < w; i++)
            d32[i] = s32[i];
    } else {
        const volatile uint8_t *s8 =
            (const volatile uint8_t *)(IPC_FILE_BASE + pos);
        for (i = 0; i < m; i++)
            dst[i] = s8[i];
    }
    if (n > m) {
        uint32_t rem = n - m;
        uint8_t *d2 = dst + m;
        if ((((uint32_t)(uintptr_t)d2 | rem) & 3u) == 0u) {
            const volatile uint32_t *s32 =
                (const volatile uint32_t *)IPC_FILE_BASE;
            uint32_t *d32 = (uint32_t *)d2;
            uint32_t w = rem >> 2;
            for (i = 0; i < w; i++)
                d32[i] = s32[i];
        } else {
            const volatile uint8_t *s8 =
                (const volatile uint8_t *)IPC_FILE_BASE;
            for (i = 0; i < rem; i++)
                d2[i] = s8[i];
        }
    }
}

static int rom_fetch(uint32_t off, uint8_t *dst, uint32_t n)
{
#ifndef OVL_HOST
    uint32_t base = CTRL[IPC_F_BASE];
    uint32_t rd = CTRL[IPC_F_RD];
    uint32_t wr = CTRL[IPC_F_WR];
    uint32_t lo = base + rd;
    uint32_t hi = base + wr;
    uint32_t need_wr, spins;

    /* Never call s_io->read(): keeping CTRL[IPC_F_RD] at 0 keeps the active
     * ring window intact (2 KiB AP page cache or boot stream). */
    if (!(s_l2_valid && off >= lo && (off + n) <= hi)) {
        uint32_t anchor = off & ~(L2_ALIGN - 1u);

        if (s_io->seek(s_io->ctx, (long)anchor) != (long)anchor)
            return -1;
        base = CTRL[IPC_F_BASE];
        rd = CTRL[IPC_F_RD];
        lo = base + rd;
        s_l2_valid = 1;
        C->misses++;
    }
    need_wr = (off + n) - base;
    for (spins = 0; ; spins++) {
        if (CTRL[IPC_F_WR] >= need_wr)
            break;
        if (C->quit || CTRL[IPC_F_EOF] || !CTRL[IPC_F_OPEN] || spins >= 20000000u)
            return -1;
        dmb();
    }
    dmb();
    copy_from_ring(dst, (off - base) & IPC_FILE_MASK, n);
    return 0;
#else
    /* Mirror the AP's 112 KiB (56 x 2 KiB) Clock page cache so gb_host.exe
     * reports real cold SD reads in C->misses. */
    uint32_t anchor = off & ~(L2_ALIGN - 1u);
    uint32_t in_off = off - anchor;
    uint32_t i, got = 0u;
    uint8_t *src = 0;

    if (in_off + n > L2_ALIGN)
        return -1;
    for (i = 0u; i < AP_L2_SLOTS; i++) {
        if (s_l2_tag[i] == anchor) {
            s_l2_ref[i] = 1u;
            got = s_l2_len[i];
            src = s_l2_data[i];
            break;
        }
    }
    if (src == 0) {
        uint32_t v = s_l2_hand;
        uint32_t want = L2_ALIGN;

        while (s_l2_ref[v] != 0u) {
            s_l2_ref[v] = 0u;
            v++;
            if (v >= AP_L2_SLOTS)
                v = 0u;
        }
        s_l2_hand = (v + 1u >= AP_L2_SLOTS) ? 0u : (v + 1u);
        src = s_l2_data[v];
        if ((long)(anchor + want) > s_rom_size)
            want = (uint32_t)(s_rom_size - (long)anchor);
        if (s_io->seek(s_io->ctx, (long)anchor) != (long)anchor)
            return -1;
        while (got < want) {
            long r = s_io->read(s_io->ctx, src + got, (long)(want - got));
            if (r <= 0)
                break;
            got += (uint32_t)r;
        }
        if (got == 0u)
            return -1;
        s_l2_tag[v] = anchor;
        s_l2_len[v] = (uint16_t)got;
        s_l2_ref[v] = 1u;
        C->misses++;
    }
    if (in_off + n > got)
        return -1;
    memcpy(dst, src + in_off, n);
    return 0;
#endif
}

static uint8_t gb_rom_read_slow(uint32_t addr)
{
    uint32_t page;

    if (addr < sizeof s_bank0)
        return s_bank0[addr];
    if ((long)addr >= s_rom_size)
        return 0xFF;
    page = addr >> PAGE_BITS;
    if (page >= MAP_PAGES) {
        unsigned i;

        for (i = 1u; i <= s_active_slots; i++) {
            if (s_slot_page[i] == page) {
                s_ref[i] = 1u;
                return s_slot_ptr[i][addr & (PAGE_BYTES - 1u)];
            }
        }
    }
    return rom_miss(page, addr);
}

static uint8_t rom_miss(uint32_t page, uint32_t addr)
{
    unsigned s;
    uint32_t off = page << PAGE_BITS, n = PAGE_BYTES;
    uint8_t *slot;

    /* Clock (second-chance) eviction keeps hot code pages pinned while
     * streaming cutscene graphics cycle through unreferenced slots. */
    for (;;) {
        s = s_hand;
        s_hand = (s >= s_active_slots) ? 1u : (s + 1u);
        if (s_ref[s] == 0u)
            break;
        s_ref[s] = 0u;
    }
    if (s_slot_page[s] != 0xFFFFu && s_slot_page[s] < MAP_PAGES)
        s_map[s_slot_page[s]] = 0;
    s_slot_page[s] = 0xFFFFu;
    slot = s_slot_ptr[s];
    if ((long)(off + n) > s_rom_size)
        n = (uint32_t)(s_rom_size - (long)off);
    if (rom_fetch(off, slot, n) != 0) {
        s_fail = GAME_ERR_ROM;
        return 0xFF;
    }
    s_slot_page[s] = (uint16_t)page;
    s_ref[s] = 1u;
    if (page < MAP_PAGES)
        s_map[page] = (uint8_t)s;
    s_l1_misses++;
    return slot[addr & (PAGE_BYTES - 1u)];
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
    if (page >= MAP_PAGES)
        return gb_rom_read_slow((uint32_t)addr);
    m = s_map[page];
    if (m != 0) {
        s_ref[m] = 1u;
        return s_slot_ptr[m][addr & (PAGE_BYTES - 1u)];
    }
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
        uint32_t pg = a >> PAGE_BITS;
        if (off <= PAGE_BYTES - 2u && pg < MAP_PAGES) {
            unsigned m = s_map[pg];
            if (m != 0) {
                const uint8_t *p = &s_slot_ptr[m][off];
                s_ref[m] = 1u;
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
        uint32_t pg = a >> PAGE_BITS;
        if (off <= PAGE_BYTES - 4u && pg < MAP_PAGES) {
            unsigned m = s_map[pg];
            if (m != 0) {
                const uint8_t *p = &s_slot_ptr[m][off];
                s_ref[m] = 1u;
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
    uint32_t *d32;
    int x;

    if (line >= OVL_GAME_H)
        return;
    d32 = (uint32_t *)(s_fb + (uint32_t)line * OVL_GAME_W);
    if (gb->cgb.cgbMode) {
        const uint16_t *pal = gb->cgb.fixPalette;
        for (x = 0; x < OVL_GAME_W; x += 4) {
            uint32_t p0 = pal[px[x] & 0x3Fu];
            uint32_t p1 = pal[px[x + 1] & 0x3Fu];
            uint32_t p2 = pal[px[x + 2] & 0x3Fu];
            uint32_t p3 = pal[px[x + 3] & 0x3Fu];
            d32[0] = p0 | (p1 << 16);
            d32[1] = p2 | (p3 << 16);
            d32 += 2;
        }
    } else {
        for (x = 0; x < OVL_GAME_W; x += 4) {
            uint32_t p0 = k_dmg_shade[px[x] & 3u];
            uint32_t p1 = k_dmg_shade[px[x + 1] & 3u];
            uint32_t p2 = k_dmg_shade[px[x + 2] & 3u];
            uint32_t p3 = k_dmg_shade[px[x + 3] & 3u];
            d32[0] = p0 | (p1 << 16);
            d32[1] = p2 | (p3 << 16);
            d32 += 2;
        }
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
void gb_host_audio(const int16_t *pcm, uint32_t frames);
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
    gb_apu_sync(&s_apu, s_gb.hram_io);
    C->restore = 0;
}

static void invalidate_file_pool(void)
{
    unsigned i;

    for (i = s_perm_slots + 1u; i <= s_active_slots; i++) {
        if (s_slot_page[i] != 0xFFFFu) {
            if (s_slot_page[i] < MAP_PAGES)
                s_map[s_slot_page[i]] = 0u;
            s_slot_page[i] = 0xFFFFu;
        }
        s_ref[i] = 0u;
    }
    if (s_hand > s_active_slots || s_hand == 0u)
        s_hand = 1u;
    s_l2_valid = 0;
}

static void run(void)
{
    char title[17];
    size_t ram = 0;
    uint32_t next;
    unsigned i, slot = 1u;
#ifndef OVL_HOST
    unsigned skip_rem = 0u;
#endif

    s_slot_ptr[0] = 0;
    memset(s_map, 0, sizeof s_map);
    for (i = 1u; i <= GB_MAX_SLOTS; i++) {
        s_slot_page[i] = 0xFFFFu;
        s_ref[i] = 0u;
    }
#ifndef OVL_HOST
    for (i = 0; i < GB_OVL_SLOTS; i++)
        s_slot_ptr[slot++] = s_ovl_pool[i];
    for (i = 0; i < GB_RING_SLOTS; i++)
        s_slot_ptr[slot++] = (uint8_t *)(GB_RING_BASE + i * PAGE_BYTES);
    for (i = 0; i < GB_FILE2_SLOTS; i++)
        s_slot_ptr[slot++] = (uint8_t *)(IPC_FILE2_BASE + i * PAGE_BYTES);
    for (i = 0; i < GB_SH_SLOTS; i++)
        s_slot_ptr[slot++] = (uint8_t *)(GB_SH_BASE + i * PAGE_BYTES);
    s_perm_slots = slot - 1u;
#else
    for (i = 0; i < GB_MAX_SLOTS; i++)
        s_slot_ptr[slot++] = s_host_pool[i];
    s_perm_slots = GB_FIXED_SLOTS;
#endif
    s_cram_ptr = s_cram;
    s_hand = 1u;
    /* Pool 3 shares IPC_FILE_BASE tail: keep it inactive until C->go (after
     * game_ap.c switches bfs.c into 2 KiB page-cache mode). */
    s_active_slots = s_perm_slots;
    s_l1_misses = 0u;
    s_l2_valid = 0;
#ifdef OVL_HOST
    for (i = 0u; i < AP_L2_SLOTS; i++) {
        s_l2_tag[i] = 0xFFFFFFFFu;
        s_l2_len[i] = 0u;
        s_l2_ref[i] = 0u;
    }
    s_l2_hand = 0u;
#endif
    s_io = S->io_open();
    if (s_io == 0) {
        finish(GAME_ERR_ROM);
        return;
    }
    s_rom_size = s_io->size(s_io->ctx);
#ifndef OVL_HOST
    /* bfs_open() leaves ring 0 based at offset 0 with RD=0; reuse it directly
     * to avoid a redundant seek and keep Bank 1 warm in IPC_FILE_BASE. */
    if (CTRL[IPC_F_BASE] == 0u && CTRL[IPC_F_RD] == 0u)
        s_l2_valid = 1;
#endif
    if (s_rom_size < 0x150 || s_rom_size > (long)MAX_ROM_PAGES * (long)PAGE_BYTES) {
        finish(GAME_ERR_ROM);
        return;
    }
    {
        uint32_t want = s_rom_size < (long)sizeof s_bank0
                            ? (uint32_t)s_rom_size : (uint32_t)sizeof s_bank0;
        uint32_t pos = 0u;

        while (pos < want) {
            uint32_t chunk = want - pos;
            if (chunk > L2_ALIGN)
                chunk = L2_ALIGN;
            if (rom_fetch(pos, s_bank0 + pos, chunk) != 0) {
                finish(GAME_ERR_ROM);
                return;
            }
            pos += chunk;
        }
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
    {
        /* Reclaim unused tail of s_st.cram (never saved/loaded) as L1 slots. */
        uint32_t cram_used = (s_cram_size + PAGE_BYTES - 1u) & ~(PAGE_BYTES - 1u);
        uint32_t cram_extra = (CRAM_MAX > cram_used)
                                  ? ((CRAM_MAX - cram_used) >> PAGE_BITS) : 0u;
#ifndef OVL_HOST
        for (i = 0; i < cram_extra; i++)
            s_slot_ptr[slot++] = s_cram + cram_used + i * PAGE_BYTES;
        s_perm_slots = slot - 1u;
        s_active_slots = s_perm_slots;
        for (i = 0; i < GB_FILE_SLOTS; i++)
            s_slot_ptr[slot++] = (uint8_t *)(GB_FILE_BASE + i * PAGE_BYTES);
#else
        s_perm_slots = GB_FIXED_SLOTS + cram_extra;
        s_active_slots = s_perm_slots;
#endif
    }
    gb_apu_init(&s_apu);
    s_pcm_rem = 0u;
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
#ifndef OVL_HOST
    C->pcm = (uint32_t)(uintptr_t)s_pcm;
    C->pcm_frames = GB_PCM_FRAMES;
    C->pcm_rate = GB_APU_RATE;
#else
    C->pcm = 0u;
    C->pcm_frames = GB_PCM_FRAMES;
    C->pcm_rate = GB_APU_RATE;
#endif
    C->pcm_wr = 0u;
    C->pcm_rd = 0u;
    dmb();
    C->state = GAME_ST_READY;           /* AP: load the save, then go */
    dmb();
    while (!C->go && !C->quit)
        idle_wait();
    if (C->quit) {
        finish(0);
        return;
    }
    /* AP has switched bfs.c to 2 KiB page-cache mode: discard stale boot
     * streaming state and bring the IPC_FILE_BASE tail pool (30 KiB) online. */
    s_l2_valid = 0;
#ifdef GB_SLOTS
    s_active_slots = (GB_SLOTS <= GB_MAX_SLOTS) ? GB_SLOTS : GB_MAX_SLOTS;
#else
    s_active_slots = s_perm_slots + GB_FILE_SLOTS;
#endif
    relink();
    C->state = GAME_ST_RUN;

    next = S->now();
    while (!C->quit) {
        uint32_t t0, late;

        if (C->pause) {                 /* AP menu: hold, then resume in step */
            C->state = GAME_ST_PAUSED;  /* between frames: s_st is stable */
            while (C->pause && !C->quit)
                idle_wait();
            /* Pause menu turns page-cache mode off; drop Pool 3 before resume. */
            invalidate_file_pool();
            relink();                   /* a checkpoint may have been loaded */
            C->pcm_wr = C->pcm_rd;
            C->state = GAME_ST_RUN;
#ifndef OVL_HOST
            skip_rem = 0u;
#endif
            next = S->now();
            continue;
        }
        t0 = S->now();

        if (C->reset) {
            gb_reset(&s_gb);
            gb_apu_init(&s_apu);
            s_pcm_rem = 0u;
            C->reset = 0;
        }
        s_gb.direct.joypad = (uint8_t)~C->keys;     /* active low */
#ifndef OVL_HOST
        if (skip_rem > 0u) {
            s_gb.direct.frame_skip = 1;
            s_gb.display.frame_skip_count = 0;
            skip_rem--;
        } else {
            s_gb.direct.frame_skip = 0;
        }
#else
        s_gb.direct.frame_skip = 0;
#endif
#if GB_DUALFETCH
        gb_run_frame_dualfetch(&s_gb);
#else
        gb_run_frame(&s_gb);
#endif
        /* Render stereo PCM for this GB frame (exact 59.7275 Hz lock). */
        {
            uint32_t nf;

            s_pcm_rem += 70224u * GB_APU_RATE;
            nf = s_pcm_rem / GB_APU_CLOCK;
            s_pcm_rem -= nf * GB_APU_CLOCK;
            if (nf > 384u)
                nf = 384u;
#ifndef OVL_HOST
            if (C->pcm_rate != 0u) {
                uint32_t wr, pos, first;

                while ((C->pcm_wr - C->pcm_rd) > (GB_PCM_TARGET - nf) &&
                       !C->quit && !C->pause && C->pcm_rate != 0u)
                    idle_wait();
                if (!C->quit && !C->pause && C->pcm_rate != 0u) {
                    wr = C->pcm_wr;
                    pos = wr & (GB_PCM_FRAMES - 1u);
                    first = GB_PCM_FRAMES - pos;
                    if (first >= nf) {
                        gb_apu_render(&s_apu, s_gb.hram_io, s_pcm + pos * 2u, nf);
                    } else {
                        gb_apu_render(&s_apu, s_gb.hram_io, s_pcm + pos * 2u, first);
                        gb_apu_render(&s_apu, s_gb.hram_io, s_pcm, nf - first);
                    }
                    dmb();
                    C->pcm_wr = wr + nf;
                    dmb();
                }
            }
#else
            gb_apu_render(&s_apu, s_gb.hram_io, s_pcm_tmp, nf);
            gb_host_audio(s_pcm_tmp, nf);
#endif
        }
        C->frame_cyc = S->now() - t0;
        C->frame++;
        if (s_fail) {
            finish(s_fail);
            return;
        }
#ifndef OVL_HOST
        if (C->pcm_rate != 0u) {
            /* PCM ring wait is the sole real-time pacer: locks speed to the
             * DAC crystal (zero drift) and keeps the 46 ms ring topped up for
             * screen-transition page loads. Drive skip_rem from ring fill. */
            if (s_gb.direct.frame_skip == 0) {
                uint32_t fill = C->pcm_wr - C->pcm_rd;

                if (fill >= 768u)
                    skip_rem = 0u;
                else if (fill >= 384u)
                    skip_rem = 1u;
                else
                    skip_rem = 2u;
            }
            next = S->now();
        } else {
            /* Fallback cycle-counter pacing when audio output is inactive. */
            next += FRAME_CYC;
            late = S->now() - next;
            if ((int32_t)late > (int32_t)(3u * FRAME_CYC))
                next = S->now();
            if (s_gb.direct.frame_skip == 0) {
                int32_t l = (int32_t)late;

                if (l <= (int32_t)(FRAME_CYC / 2u))
                    skip_rem = 0u;
                else if (l <= (int32_t)(2u * FRAME_CYC))
                    skip_rem = 1u;
                else if (l <= (int32_t)(3u * FRAME_CYC))
                    skip_rem = 2u;
                else
                    skip_rem = 3u;
            }
            while ((int32_t)(S->now() - next) < 0 && !C->quit)
                idle_wait();
        }
#else
        /* Real-time pacing; a run of slow frames (ROM page loads) does not
         * make the emulator race afterwards. */
        next += FRAME_CYC;
        late = S->now() - next;
        if ((int32_t)late > (int32_t)(3u * FRAME_CYC))
            next = S->now();
        while ((int32_t)(S->now() - next) < 0 && !C->quit)
            idle_wait();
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
