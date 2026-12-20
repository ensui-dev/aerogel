/*
 * art_png_a.c -- PNG covers decoded on core A (AP30): png_a.ovl, loaded from
 * the SD card on demand by art_png.c (see art_png.h).
 *
 * WHY: on Core B a PNG cover needs B's work buffer, so it waited until
 * playback stopped. Here it decodes while a track plays: art_png.c calls
 * pnga_run() from the AP loop, which runs the decoder for a few milliseconds
 * and returns, so the loop keeps feeding Core B's file rings and the UI keeps
 * answering keys between slices.
 *
 * The decoder is ovl_png.c itself, built with PNG_CORE_A (same inflater,
 * filters and box filter; scanlines up to 16 KiB, no interlace). This file
 * gives it the file and stores its output bands straight into the cover's
 * ARTCACHE slot, with the slot header cleared first and set last (as
 * art_png.c writes a Core B cover). The file is opened per slice and closed
 * again, so no read handle is held between slices: playback needs them, and
 * a USB session or a card swap in between invalidates them. It is opened
 * from its location (fs_target_loc()), its path is walked again only after
 * a remount: on a real card the walk cost more than half of an 8 ms slice.
 *
 * Linked to run at _ovl_png_start (firmware_ap30.ld .ovl_png, after .bss);
 * build.sh extracts .ovl_png as png_a.ovl and puts its CRC in aerogel.apx.
 */
#define PNG_CORE_A 1
#include "../ovl/png/ovl_png.c"

#include "art_png.h"
#include "fs.h"
#include "fs_target.h"
#include "log.h"
#include "rechord_files.h"
#include "startup/apx.h"

#if PNG_MORE != PNGA_MORE
#error "PNGA_MORE must match ovl_png.c's PNG_MORE"
#endif

#define PX_BYTES   (SIDE * SIDE * 2u)   /* the slot header follows them    */
#define STEP_BYTES 1024u                /* inflated bytes between pumps    */
#define MAX_MS     60000UL              /* decode time cap: battery, no hang */

extern uint8_t _ovl_png_load_end[], _ovl_png_end[];

__attribute__((section(".ovl_png_hdr"), used))
const apx_hdr_t pnga_ovl_header = {
    PNGA_OVL_MAGIC, (uint32_t)_ovl_png_load_end, (uint32_t)_ovl_png_end, 0u
};

static uint32_t   s_key;                /* cover being decoded, 0 = none    */
static uint32_t   s_failed;             /* last cover that failed here      */
static uint32_t   s_slot_off;           /* byte offset of its cache slot    */
static char       s_path[FS_NAME_MAX];
static fs_target_loc_t s_loc;           /* where it is: no path walk        */
static fs_file_t *s_f;                  /* open during a slice only         */
static long       s_pos;                /* file offset of the next read     */
static long       s_size;               /* size at the start: must not move */
static codec_io_t s_aio;                /* set up by pnga_start (no .data)  */
static unsigned long s_ms, s_t0;        /* decode time so far, start time   */
static uint32_t   s_slices;
static uint32_t   s_miss;               /* slices without a free read handle */

static long a_read(void *ctx, void *buf, long len)
{
    long r, head = s_pos & 511;

    (void)ctx;
    if (s_f == 0)
        return -1;
    /* Up to the next sector boundary once: then every refill starts on a
     * sector and fs_read() reads it with one multi-block command; from an
     * odd offset (a picture inside an MP3 tag) it went one command per
     * 512 bytes for the whole picture. */
    if (head != 0 && len > 512 - head)
        len = 512 - head;
    r = fs_read(s_f, buf, (unsigned long)len);
    if (r > 0)
        s_pos += r;
    return r;
}

static long a_seek(void *ctx, long off)
{
    (void)ctx;
    if (s_f == 0 || fs_seek(s_f, off) != off)
        return -1;
    s_pos = off;
    return off;
}

static void file_close(void)
{
    fs_close(s_f);
    s_f = 0;
}

/* 0 = open at the decoder's position, 1 = no read handle free (playback
 * holds up to two; try again next slice), -1 = the file is gone or changed. */
static int file_open(void)
{
    unsigned long size;

    if (s_loc.gen == fs_target_mount_gen) {
        s_f = fs_target_open_loc(&s_loc);
        if (s_f == 0)
            return 1;
    } else {                            /* remounted: by its path, once */
        s_f = fs_open_read(s_path);
        if (s_f == 0)
            return fs_size_file(s_path, &size) == FS_OK ? 1 : -1;
        fs_target_loc(s_f, &s_loc);
    }
    if (fs_file_size(s_f) != s_size || fs_seek(s_f, s_pos) != s_pos) {
        file_close();
        return -1;
    }
    return 0;
}

static int slot_header(uint32_t magic)
{
    uint32_t hdr[2] = { magic, s_key };

    return fs_patch(ART_PNG_CACHE, s_slot_off + PX_BYTES, hdr, 8) == FS_OK ? 0 : -1;
}

/* Store output rows straight into the cache slot: 16 rows = 7 sectors. */
int png_band(uint32_t row0, const uint16_t *px, uint32_t rows)
{
    int rc = fs_patch(ART_PNG_CACHE, s_slot_off + row0 * SIDE * 2u, px,
                      rows * SIDE * 2u) == FS_OK ? 0 : -1;

    if (fs_pump != 0)                   /* a short PNG flushes 7 bands at once */
        fs_pump();
    return rc;
}

int pnga_start(const char *path, uint32_t off, uint32_t key, uint32_t slot_off)
{
    size_t n = strlen(path);
    int rc;

    if (key == s_key)
        return 0;                       /* already on it */
    s_key = 0;
    if (key == s_failed)
        return (int)ART_ERR_SIZE;       /* not again: Core B's turn       */
    if (n >= sizeof s_path)
        return (int)ART_ERR_READ;
    memcpy(s_path, path, n + 1u);
    s_aio.read = a_read;
    s_aio.seek = a_seek;
    s_pos = 0;
    s_f = fs_open_read(s_path);
    if (s_f == 0)
        return (int)ART_ERR_READ;
    s_size = fs_file_size(s_f);
    fs_target_loc(s_f, &s_loc);
    rc = png_begin(&s_aio, (long)off);  /* reads up to the first IDAT */
    file_close();
    if (rc != 0)
        return rc;
    s_key = key;
    s_slot_off = slot_off;
    if (slot_header(0u) != 0) {         /* the slot is not valid until set */
        s_key = 0;
        return (int)ART_ERR_READ;
    }
    s_ms = 0;
    s_slices = 0;
    s_miss = 0;
    s_t0 = log_now_ms();
    return 0;
}

int pnga_run(unsigned ms)
{
    unsigned long t0 = log_now_ms(), t;
    int rc;

    if (s_key == 0u)
        return 0;
    rc = file_open();
    if (rc > 0) {
        if (++s_miss < 1000u)
            return PNG_MORE;
        rc = -1;
    }
    if (rc < 0) {
        rc = (int)ART_ERR_READ;         /* card gone or file changed */
    } else {
        do {
            rc = png_step(STEP_BYTES);
            if (fs_pump != 0)
                fs_pump();
            t = log_now_ms() - t0;
        } while (rc == PNG_MORE && t < ms);
        fs_target_loc(s_f, &s_loc);     /* the cluster reached, for the next */
        file_close();
        s_ms += t;
        s_slices++;
        if (rc == PNG_MORE && s_ms < MAX_MS)
            return PNG_MORE;
        if (rc == PNG_MORE)
            rc = (int)ART_ERR_SIZE;     /* too big to finish here */
    }
    log_printf("art: png %lux%lu on core A, rc %d, %lu ms in %lu slices, "
               "%lu ms total", (unsigned long)s_w, (unsigned long)s_h, rc,
               s_ms, (unsigned long)s_slices, log_now_ms() - s_t0);
    if (rc != 0)
        s_failed = s_key;
    rc = rc == 0 && slot_header(ART_PNG_MAGIC) == 0;
    s_key = 0;
    return rc;
}
