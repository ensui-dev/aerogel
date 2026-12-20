/*
 * art_jpg.c -- JPEG covers decoded in slices (AP30; see art_jpg.h). Lives
 * in FW_CODE; the decoder it drives is in aerogel.apx.
 *
 * The decoder (jpeg_small.c) keeps its state from one jpg_step() to the
 * next, the picture's path with it (jpg_aux()); this file feeds it the
 * picture bytes. As with png_a (art_png_a.c), the file is opened per slice
 * and closed again, so no read handle is held between slices: playback
 * needs them, and a USB session or a card swap in between invalidates them.
 */
#include <string.h>

#include "art_embed.h"
#include "art_jpg.h"
#include "jpeg_small.h"
#include "log.h"

#define MCUS     16                  /* MCUs between clock checks           */
#define MAX_MS   60000UL             /* decode time cap: battery, no hang   */

static struct {
    uint32_t sig;                    /* track of the decode, 0 = none       */
    uint32_t done;                   /* track of the finished thumbnail     */
    uint32_t pos, left;              /* next picture byte in the file, left */
    unsigned long t0, ms;            /* start, decode time so far           */
    uint32_t miss;                   /* slices without a free read handle   */
} s_j;
static fs_file_t *s_f;               /* open during a slice / the start only */

static uint32_t sig_of(const char *path)
{
    uint32_t h = 2166136261u;

    while (*path)
        h = (h ^ (uint8_t)*path++) * 16777619u;
    return h != 0u ? h : 1u;
}

static int rd(void *user, uint8_t *buf, int n)
{
    uint32_t want = (uint32_t)n, head = s_j.pos & 511u;
    long got;

    (void)user;
    if (s_j.left == 0u)
        return 0;
    if (head != 0u && want > 512u - head)
        want = 512u - head;              /* align once: the rest is multi-block */
    if (want > s_j.left)
        want = s_j.left;
    got = fs_read(s_f, buf, want);
    if (got <= 0)
        return 0;
    s_j.pos += (uint32_t)got;
    s_j.left -= (uint32_t)got;
    return (int)got;
}

int art_jpg_start(fs_file_t *f, const char *track, const char *path,
                  uint32_t off, uint32_t len, uint16_t *out)
{
    size_t n = strlen(path);
    int rc;

    art_jpg_cancel();
    if (n >= JPG_AUX_BYTES || fs_seek(f, (long)off) != (long)off)
        return JPG_ERR_DATA;
    s_f = f;
    s_j.pos = off;
    s_j.left = len;
    rc = jpg_begin(rd, 0, out, ART_EMBED_SIDE);
    if (rc != JPG_MORE)
        return rc < 0 ? rc : JPG_ERR_DATA;
    memcpy(jpg_aux(), path, n + 1u);
    s_j.sig = sig_of(track);
    s_j.ms = 0;
    s_j.miss = 0;
    s_j.t0 = log_now_ms();
    return 1;
}

int art_jpg_ready(const char *track)
{
    uint32_t sig = sig_of(track);

    if (s_j.done == sig)
        return 1;
    if (s_j.sig == sig)
        return 2;
    art_jpg_cancel();
    return 0;
}

void art_jpg_cancel(void)
{
    s_j.sig = 0;
    s_j.done = 0;
}

int art_jpg_run(unsigned ms)
{
    unsigned long t0, t;
    int rc = JPG_ERR_DATA;

    if (s_j.sig == 0u)
        return 0;
    t0 = log_now_ms();
    s_f = fs_open_read(jpg_aux());
    if (s_f == 0) {
        if (++s_j.miss < 1000u)         /* no read handle free: next pass */
            return 0;
    } else {
        if (fs_seek(s_f, (long)s_j.pos) == (long)s_j.pos) {
            do {
                rc = jpg_step(MCUS);
                t = log_now_ms() - t0;
            } while (rc == JPG_MORE && t < ms);
            s_j.ms += t;
            if (rc == JPG_MORE && s_j.ms > MAX_MS)
                rc = JPG_ERR_DATA;
        }
        fs_close(s_f);
    }
    if (rc == JPG_MORE)
        return 0;
    log_printf("art: jpg rc %d, %lu ms in slices, %lu ms total", rc, s_j.ms,
               log_now_ms() - s_j.t0);
    s_j.done = rc == JPG_OK ? s_j.sig : 0u;
    s_j.sig = 0;
    return rc == JPG_OK;
}
