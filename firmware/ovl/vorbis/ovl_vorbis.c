/*
 * ovl_vorbis.c -- Ogg Vorbis codec overlay (Tremor lowmem, integer).
 *
 * vorbisfile does the trimming itself (granule positions: start and end of
 * stream) and seeks sample-exactly with ov_pcm_seek, so the AP reports no
 * gapless trim. Tremor's alloca calls are served from a heap arena (see
 * tremor/os.h) that is released after each top-level vorbisfile call.
 * Tremor reads the file through ogg_slim, which drops a large comment
 * header (cover art) that would not fit in the heap.
 */
#include "ovl_rt.h"
#include "ivorbisfile.h"
#include "os.h"
#include "ogg_slim.h"

#include <errno.h>
#include <string.h>
#ifdef OVL_HOST
#include <stdio.h>
#endif

/* ---- out of heap ------------------------------------------------------------
 * Tremor checks none of its allocations: a NULL from the heap was written
 * through (on Core B address 0 is HIGHRAM0's alias: its own vector table and
 * code). Every allocation Tremor makes (os_types.h, the alloca arena below)
 * leaves the running vorbisfile call instead (guarded(): OV_EFAULT), and the
 * codec drops Tremor's half-built state with the heap. */
static void *s_oom[5];                  /* __builtin_setjmp buffer */
static int s_oom_armed;

static void *oom_check(void *p)
{
    if (p == 0 && s_oom_armed)
        __builtin_longjmp(s_oom, 1);
    return p;
}

void *tremor_malloc(size_t n) { return oom_check(ovl_malloc(n)); }
void *tremor_calloc(size_t n, size_t m) { return oom_check(ovl_calloc(n, m)); }
void *tremor_realloc(void *p, size_t n) { return oom_check(ovl_realloc(p, n ? n : 1)); }

/* ---- alloca arena --------------------------------------------------------- */

typedef struct achunk
{
    struct achunk *next;
    uint32_t size, used;
} achunk_t;

#define ACHUNK_MIN 4096u   /* decode-time alloca peaks ~2 KiB a call */

/* s_arena: chunks, newest first; the oldest is the base, which stays
 * allocated between calls while decoding (no heap churn per packet). */
static achunk_t *s_arena;
#ifdef OVL_HOST
static uint32_t s_call_bytes, s_call_peak;
#endif

void *tremor_alloca(size_t n)
{
    achunk_t *c = s_arena;

    n = (n + 7u) & ~(size_t)7u;
#ifdef OVL_HOST
    s_call_bytes += (uint32_t)n;
    if (s_call_bytes > s_call_peak)
        s_call_peak = s_call_bytes;
#endif
    if (c == 0 || c->used + n > c->size) {
        uint32_t sz = n > ACHUNK_MIN ? (uint32_t)n : ACHUNK_MIN;

        c = (achunk_t *)oom_check(ovl_malloc(sizeof(achunk_t) + sz));
        if (c == 0)
            return 0;
        c->next = s_arena;
        c->size = sz;
        c->used = 0;
        s_arena = c;
    }
    c->used += (uint32_t)n;
    return (uint8_t *)(c + 1) + c->used - n;
}

tremor_mark_t tremor_alloca_mark(void)
{
    tremor_mark_t m;

    m.chunk = s_arena;
    m.used = s_arena ? s_arena->used : 0;
    return m;
}

/* Drop what was allocated since `m` (chunks newer than its chunk). */
void tremor_alloca_release(tremor_mark_t m)
{
    while (s_arena && s_arena != (achunk_t *)m.chunk) {
        achunk_t *n = s_arena->next;

        ovl_free(s_arena);
        s_arena = n;
    }
    if (s_arena)
        s_arena->used = (uint32_t)m.used;
#ifdef OVL_HOST
    s_call_bytes = 0;               /* approximate: per-book peak */
#endif
}

/* End of a top-level call: free all chunks but the base (or all). */
static void arena_release(int all)
{
    while (s_arena && (all || s_arena->next)) {
        achunk_t *n = s_arena->next;

        ovl_free(s_arena);
        s_arena = n;
    }
    if (s_arena)
        s_arena->used = 0;
#ifdef OVL_HOST
    s_call_bytes = 0;
#endif
}

/* ---- callbacks: the file as ogg_slim presents it -------------------------- */

static size_t cb_read(void *p, size_t size, size_t nmemb, void *ds)
{
    long n;

    /* Tremor does not check its allocations: when the heap ran out under
     * the page buffer, p is NULL, which on Core B is HIGHRAM0's alias (its
     * own vector table and code). Report a read error instead (errno is
     * what _get_data() checks); the open then fails cleanly. */
    if (p == 0) {
        errno = EIO;
        return 0;
    }
    n = slim_read((slim_t *)ds, p, (long)(size * nmemb));

    return n > 0 ? (size_t)n / size : 0;
}

static int cb_seek(void *ds, ogg_int64_t off, int whence)
{
    slim_t *sl = (slim_t *)ds;
    long to;

    if (whence == 1)
        to = slim_tell(sl) + (long)off;
    else if (whence == 2)
        to = slim_size(sl) + (long)off;
    else
        to = (long)off;
    return slim_seek(sl, to);
}

static int cb_close(void *ds)
{
    (void)ds;
    return 0;
}

static long cb_tell(void *ds)
{
    return slim_tell((slim_t *)ds);
}

/* ---- codec_t -------------------------------------------------------------- */

#define TMP_FRAMES 1024

typedef struct
{
    codec_io_t    *io;
    OggVorbis_File vf;
    int            open, channels, rate;
    ogg_int64_t    total;
    int            eof;
    slim_t         slim;
} st_t;

static st_t S;
static int16_t s_tmp[TMP_FRAMES * 2];

/* The vorbisfile calls, run by guarded(). */
static const ov_callbacks s_cb = { cb_read, cb_seek, cb_close, cb_tell };
static int s_want, s_bs;
static ogg_int64_t s_to;

static long do_open(void) { return ov_open_callbacks(&S.slim, &S.vf, 0, 0, s_cb); }
static long do_read(void) { return ov_read(&S.vf, s_tmp, s_want, &s_bs); }
static long do_seek(void) { return ov_pcm_seek(&S.vf, s_to); }

/* fn() with the out-of-heap exit armed; OV_EFAULT if the heap ran out in it
 * (then nothing of Tremor's state may be used again: S.open = 0). */
static long guarded(long (*fn)(void))
{
    long r;

    if (__builtin_setjmp(s_oom)) {
        s_oom_armed = 0;
        S.open = 0;
        return OV_EFAULT;
    }
    s_oom_armed = 1;
    r = fn();
    s_oom_armed = 0;
    return r;
}

static void vb_close(void *st)
{
    (void)st;
    if (S.open)
        ov_clear(&S.vf);
    S.open = 0;
    arena_release(1);
#ifdef OVL_HOST
    fprintf(stderr, "vorbis alloca peak per call %u\n", (unsigned)s_call_peak);
#endif
    if (S.io)
        ovl_io_close(S.io);
    S.io = 0;
}

static int vb_open(void *st, const char *path)
{
    vorbis_info *vi;
    int rc;

    (void)st;
    (void)path;
    memset(&S, 0, sizeof S);
    ovl_heap_reset();
    s_arena = 0;
    S.io = ovl_io_open();
    if (S.io == 0)
        return CODEC_ERR_IO;
    {
        long cut;

        if (slim_init(&S.slim, S.io, &cut) != 0) {
            vb_close(0);
            return CODEC_ERR_IO;
        }
#ifdef OVL_HOST
        if (cut)
            fprintf(stderr, "vorbis: comment header of %ld bytes dropped\n", cut);
#endif
    }
    rc = (int)guarded(do_open);
    arena_release(1);               /* header-time chunks: all of them */
#ifdef OVL_HOST
    fprintf(stderr, "vorbis alloca peak at open %u\n", (unsigned)s_call_peak);
    s_call_peak = 0;
#endif
    if (rc != 0) {
        vb_close(0);
        return rc == OV_ENOTVORBIS ? CODEC_ERR_FORMAT : CODEC_ERR_UNSUPPORTED;
    }
    S.open = 1;
    vi = ov_info(&S.vf, -1);
    if (vi == 0 || vi->channels < 1 || vi->channels > 2 || ov_seekable(&S.vf) == 0) {
        vb_close(0);
        return CODEC_ERR_UNSUPPORTED;
    }
    /* The first ov_read sets up synthesis: per channel 3 x the long block
     * size (work + mdct buffers), plus the decode-time alloca arena and
     * small state, measured at 5.3 KiB with up to 1.1 KiB of variation
     * (17,632 B for stereo with 2048-sample blocks). Refuse here, cleanly, a
     * stream whose codebooks leave too little (libvorbis q9-q10 at 44.1 /
     * 48 kHz stereo), rather than run out mid-decode. */
    if (ovl_heap_free_bytes() <
        (3u * (unsigned)vi->channels + 1u) *
        (unsigned)vorbis_info_blocksize(vi, 1) + 6144u) {
        vb_close(0);
        return CODEC_ERR_UNSUPPORTED;
    }
    S.channels = vi->channels;
    S.rate = (int)vi->rate;
    S.total = ov_pcm_total(&S.vf, -1);
    return CODEC_OK;
}

static int vb_decode(void *st, int32_t *pcm, int max_frames)
{
    int done = 0;

    (void)st;
    while (done < max_frames && !S.eof) {
        int want = max_frames - done, i, c;
        long got;

        if (want > TMP_FRAMES)
            want = TMP_FRAMES;
        s_want = want * S.channels * 2;
        got = S.open ? guarded(do_read) : OV_EFAULT;
        arena_release(0);
        if (got == OV_HOLE)
            continue;                       /* gap in the data: carry on */
        if (got < 0)
            return done ? done : CODEC_ERR_FORMAT;
        if (got == 0) {
            S.eof = 1;
            break;
        }
        c = (int)(got / 2);
        for (i = 0; i < c; i++)
            pcm[(long)done * S.channels + i] = (int32_t)s_tmp[i] << 16;
        done += c / S.channels;
    }
    return done;
}

static int vb_seek(void *st, long ms)
{
    ogg_int64_t to;
    int rc;

    (void)st;
    if (ms < 0)
        ms = 0;
    to = (ogg_int64_t)ms * S.rate / 1000;
    if (S.total > 0 && to > S.total)
        to = S.total;
    s_to = to;
    rc = S.open ? (int)guarded(do_seek) : OV_EFAULT;
    arena_release(0);
    if (rc != 0)
        return CODEC_ERR_IO;
    S.eof = 0;
    return CODEC_OK;
}

static long vb_duration(void *st)
{
    (void)st;
    return S.rate ? (long)(S.total * 1000 / S.rate) : -1;
}

static int vb_format(void *st, codec_format_t *f)
{
    (void)st;
    memset(f, 0, sizeof *f);
    f->sample_rate = S.rate;
    f->channels = S.channels;
    f->bits = 16;
    f->total_samples = (long)S.total;
    return 0;
}

const codec_t ovl_codec = {
    "vorbis", "ogg",
    vb_open, vb_decode, vb_seek, vb_duration, vb_close,
    16,
    vb_format, 0, 0, 0, 0, 0
};
