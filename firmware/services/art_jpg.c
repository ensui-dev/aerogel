/*
 * art_jpg.c -- JPEG covers decoded in slices (AP30; see art_jpg.h). Lives
 * in FW_CODE; the decoder it drives is in aerogel.apx.
 *
 * The decoder (jpeg_small.c) keeps its state from one jpg_step() to the
 * next; this file feeds it the picture bytes. As with png_a (art_png_a.c),
 * the file is opened per slice and closed again, so no read handle is held
 * between slices (playback needs them). It is opened from its location
 * (fs_target_loc()), not its path: on a real card the path walk of a track
 * deep in a big folder cost more than the 20 ms slice. A remount (USB
 * session, card swap) in between starts the decode again from the path.
 */
#include "art_embed.h"
#include "art_jpg.h"
#include "fs_target.h"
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
    uint32_t slices;
} s_j;
static fs_file_t *s_f;               /* open during a slice / the start only */

/* Where the file is (fs_target_loc()), kept in the decoder's spare bytes:
 * they live as long as the decode, and cost no RAM. */
#define LOC ((fs_target_loc_t *)(void *)jpg_aux())
_Static_assert(sizeof(fs_target_loc_t) <= JPG_AUX_BYTES, "jpg_aux() too small");

static uint32_t sig_of(const char *path)
{
    uint32_t h = 2166136261u;

    while (*path)
        h = (h ^ (uint8_t)*path++) * 16777619u;
    return h != 0u ? h : 1u;
}

/* The one LOG line of a decode: rc 0 done, < 0 failed (JPG_ERR_*), 1 =
 * dropped unfinished (another track, a remount). */
static void end_log(int rc)
{
    log_printf("art: jpg rc %d, %lu ms in %lu slices, %lu ms total", rc,
               s_j.ms, (unsigned long)s_j.slices, log_now_ms() - s_j.t0);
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

int art_jpg_start(fs_file_t *f, const char *track, uint32_t off,
                  uint32_t len, uint16_t *out)
{
    int rc;

    art_jpg_cancel();
    if (fs_seek(f, (long)off) != (long)off)
        return JPG_ERR_DATA;
    s_f = f;
    s_j.pos = off;
    s_j.left = len;
    s_j.ms = 0;
    s_j.miss = 0;
    s_j.slices = 0;
    s_j.t0 = log_now_ms();
    rc = jpg_begin(rd, 0, out, ART_EMBED_SIDE);
    if (rc != JPG_MORE) {
        end_log(rc);                    /* not a JPEG this decoder does */
        return rc < 0 ? rc : JPG_ERR_DATA;
    }
    fs_target_loc(f, LOC);
    s_j.sig = sig_of(track);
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
    if (s_j.sig != 0u)
        end_log(JPG_MORE);
    s_j.sig = 0;
    s_j.done = 0;
}

int art_jpg_run(unsigned ms)
{
    unsigned long t0, t;
    int rc = JPG_ERR_DATA;
    fs_target_loc_t *loc = LOC;

    if (s_j.sig == 0u)
        return 0;
    if (loc->gen != fs_target_mount_gen) {
        art_jpg_cancel();               /* remounted: the lookup starts again */
        return 1;
    }
    t0 = log_now_ms();
    s_f = fs_target_open_loc(loc);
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
            s_j.slices++;
            if (rc == JPG_MORE && s_j.ms > MAX_MS)
                rc = JPG_ERR_DATA;
        }
        fs_target_loc(s_f, loc);        /* the cluster reached, for the next */
        fs_close(s_f);
    }
    if (rc == JPG_MORE)
        return 0;
    end_log(rc);
    s_j.done = rc == JPG_OK ? s_j.sig : 0u;
    s_j.sig = 0;
    return rc == JPG_OK;
}
