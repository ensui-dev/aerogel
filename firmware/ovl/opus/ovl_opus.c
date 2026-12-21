/*
 * ovl_opus.c -- Ogg Opus codec overlay (libopus fixed point, RFC 7845).
 *
 * Output is 48 kHz. The overlay does its own trimming, so the AP reports no
 * gapless trim and seeks stay sample-exact:
 *   - pre-skip (OpusHead) is dropped at the start;
 *   - output ends at the last page's granule position (end trim);
 *   - a seek bisects the pages by granule, starts decoding 80 ms (3840
 *     samples, RFC 7845 sec. 4.6) before the target and drops up to it.
 * Mapping family 0 (mono / stereo) only.
 */
#include "ovl_rt.h"
#include "ogg_lite.h"
#include "opus.h"

#include <string.h>
#ifdef OVL_HOST
#include <stdio.h>
#endif

#define OPUS_RATE      48000
#define MAX_FRAMES     5760          /* 120 ms, the longest Opus packet */
#define PKT_CAP        8192u
#define PREROLL        3840
/* libopus pseudostack (celt/stack_alloc.h NONTHREADSAFE_PSEUDOSTACK) */
#define SCRATCH_BYTES  (OPUS_SCRATCH_KB * 1024u)

extern char *global_stack;           /* celt/celt.c */
extern char *scratch_ptr;

typedef struct
{
    codec_io_t  *io;
    OpusDecoder *dec;
    uint8_t     *pkt;
    int16_t     *pcm;
    uint32_t     out_n, out_rd;
    int64_t      pos;                /* granule of pcm[out_rd]           */
    int64_t      skip;               /* samples still to drop            */
    int64_t      end;                /* last granule (end of stream)     */
    long         data_off;           /* first byte after the headers     */
    int          channels, preskip, eof;
    ogg_t        og;
} st_t;

static st_t S;

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

static void opus_close(void *st)
{
    (void)st;
#ifdef OVL_HOST
    if (scratch_ptr) {                 /* pseudostack high-water mark */
        long n = SCRATCH_BYTES;

        while (n > 0 && (uint8_t)scratch_ptr[n - 1] == 0xA5)
            n--;
        fprintf(stderr, "opus scratch used %ld of %u\n", n, SCRATCH_BYTES);
    }
#endif
    if (S.io)
        ovl_io_close(S.io);
    S.io = 0;
}

/* 1 if the page at `off` starts the audio: not a continuation, and its
 * granule equals the samples of the packets that end on it (a stream that
 * starts at granule 0, RFC 7845 sec. 4). */
static int starts_audio(long off)
{
    int64_t sum = 0, g = -1;
    uint32_t len;
    int n;

    ogg_seek_raw(&S.og, off);
    for (;;) {
        if (ogg_packet(&S.og, S.pkt, PKT_CAP, &len) != 0)
            return 0;
        if (S.og.page_off != off)
            break;                          /* this packet ends on a later page */
        if (S.og.flags & 1)
            return 0;
        g = S.og.gran;
        n = opus_packet_get_nb_samples(S.pkt, (opus_int32)len, OPUS_RATE);
        if (n <= 0)
            return 0;
        sum += n;
        if (S.og.seg >= S.og.nseg)
            break;
    }
    return g > 0 && sum == g;
}

/* Position the reader at the first audio packet (after OpusHead and
 * OpusTags). 0 = ok. */
static int to_audio(void)
{
    uint32_t len;
    long head, a;
    int r;

    ogg_seek_raw(&S.og, 0);
    r = ogg_packet(&S.og, S.pkt, PKT_CAP, &len);           /* OpusHead */
    if (r != 0)
        return CODEC_ERR_FORMAT;
    /* OpusTags is not used here, and a cover picture in it can be megabytes:
     * find the first audio page by bisection instead of reading through the
     * packet. A file where that page does not check out is walked as
     * before. */
    head = ogg_tell(&S.og);
    a = ogg_first_audio_page(&S.og, head);
    if (a > head && starts_audio(a)) {
        ogg_seek_raw(&S.og, a);
    } else {
        ogg_seek_raw(&S.og, head);
        r = ogg_packet(&S.og, S.pkt, PKT_CAP, &len);       /* OpusTags */
        if (r != 0 && r != 2)                              /* 2: too big */
            return CODEC_ERR_FORMAT;
    }
    S.data_off = ogg_tell(&S.og);
    S.pos = 0;
    S.skip = S.preskip;
    S.out_n = S.out_rd = 0;
    S.eof = 0;
    return 0;
}

static int opus_open(void *st, const char *path)
{
    uint32_t len;
    int rc, gain;

    (void)st;
    (void)path;
    memset(&S, 0, sizeof S);
    ovl_heap_reset();
    global_stack = scratch_ptr = 0;
    S.io = ovl_io_open();
    if (S.io == 0)
        return CODEC_ERR_IO;
    ogg_init(&S.og, S.io);
    S.pkt = (uint8_t *)ovl_malloc(PKT_CAP);
    if (S.pkt == 0)
        goto nomem;
    if (ogg_packet(&S.og, S.pkt, PKT_CAP, &len) != 0 || len < 19 ||
        memcmp(S.pkt, "OpusHead", 8) != 0 || (S.pkt[8] & 0xF0) != 0) {
        rc = CODEC_ERR_FORMAT;
        goto fail;
    }
    S.channels = S.pkt[9];
    S.preskip = le16(S.pkt + 10);
    gain = (int16_t)le16(S.pkt + 16);
    if (S.pkt[18] != 0 || S.channels < 1 || S.channels > 2) {
        rc = CODEC_ERR_UNSUPPORTED;
        goto fail;
    }
    S.dec = (OpusDecoder *)ovl_malloc((uint32_t)opus_decoder_get_size(S.channels));
    S.pcm = (int16_t *)ovl_malloc(MAX_FRAMES * (uint32_t)S.channels * sizeof(int16_t));
    scratch_ptr = global_stack = (char *)ovl_malloc(SCRATCH_BYTES);
    if (S.dec == 0 || S.pcm == 0 || global_stack == 0)
        goto nomem;
#ifdef OVL_HOST
    memset(global_stack, 0xA5, SCRATCH_BYTES);
#endif
    if (opus_decoder_init(S.dec, OPUS_RATE, S.channels) != OPUS_OK) {
        rc = CODEC_ERR_UNSUPPORTED;
        goto fail;
    }
    if (gain != 0)
        opus_decoder_ctl(S.dec, OPUS_SET_GAIN(gain));
    S.end = ogg_last_granule(&S.og);
    if (S.end <= S.preskip) {
        rc = CODEC_ERR_FORMAT;
        goto fail;
    }
    rc = to_audio();
    if (rc != 0)
        goto fail;
    return CODEC_OK;
nomem:
    rc = CODEC_ERR_UNSUPPORTED;
fail:
    opus_close(0);
    return rc;
}

/* Decode the next packet into S.pcm. 0 = ok, 1 = end, < 0 = error. */
static int refill(void)
{
    for (;;) {
        uint32_t len;
        int r, n;

        r = ogg_packet(&S.og, S.pkt, PKT_CAP, &len);
        if (r == 1)
            return 1;
        if (r < 0)
            return CODEC_ERR_IO;
        if (r == 2 || len == 0)
            continue;
        n = opus_decode(S.dec, S.pkt, (opus_int32)len, S.pcm, MAX_FRAMES, 0);
        if (n < 0) {
            /* damaged packet: keep the timeline with silence */
            n = opus_packet_get_nb_samples(S.pkt, (opus_int32)len, OPUS_RATE);
            if (n <= 0 || n > MAX_FRAMES)
                continue;
            memset(S.pcm, 0, (uint32_t)n * (uint32_t)S.channels * sizeof(int16_t));
        }
        S.out_n = (uint32_t)n;
        S.out_rd = 0;
        if (S.skip > 0) {
            uint32_t k = S.skip < (int64_t)S.out_n ? (uint32_t)S.skip : S.out_n;

            S.out_rd = k;
            S.skip -= k;
            S.pos += k;
        }
        if (S.out_rd < S.out_n)
            return 0;
    }
}

static int opus_decode_c(void *st, int32_t *pcm, int max_frames)
{
    int done = 0;

    (void)st;
    while (done < max_frames) {
        uint32_t k, i, c;
        const int16_t *s;
        int32_t *d;

        if (S.out_rd >= S.out_n) {
            int r;

            if (S.eof)
                break;
            r = refill();
            if (r < 0)
                return done ? done : r;
            if (r > 0) {
                S.eof = 1;
                break;
            }
        }
        k = S.out_n - S.out_rd;
        if (k > (uint32_t)(max_frames - done))
            k = (uint32_t)(max_frames - done);
        if (S.pos + k >= S.end) {                 /* end trim */
            k = S.pos < S.end ? (uint32_t)(S.end - S.pos) : 0;
            S.eof = 1;
        }
        c = k * (uint32_t)S.channels;
        s = S.pcm + S.out_rd * (uint32_t)S.channels;
        d = pcm + (long)done * S.channels;
        for (i = 0; i < c; i++)
            d[i] = (int32_t)s[i] << 16;
        S.out_rd += k;
        S.pos += k;
        done += (int)k;
        if (S.eof)
            S.out_rd = S.out_n;
    }
    return done;
}

static int opus_seek_c(void *st, long ms)
{
    int64_t target, from, g;

    (void)st;
    if (ms < 0)
        ms = 0;
    target = (int64_t)ms * (OPUS_RATE / 1000) + S.preskip;
    if (target > S.end)
        target = S.end;
    from = target - PREROLL;
    opus_decoder_ctl(S.dec, OPUS_RESET_STATE);
    g = from > S.preskip ? ogg_seek_granule(&S.og, S.data_off, from) : -1;
    if (g < 0) {
        if (to_audio() != 0)
            return CODEC_ERR_IO;
        S.skip = target;                       /* from granule 0 */
        return CODEC_OK;
    }
    S.pos = g;
    S.skip = target - g;
    S.out_n = S.out_rd = 0;
    S.eof = 0;
    return CODEC_OK;
}

static long opus_duration(void *st)
{
    (void)st;
    return (long)((S.end - S.preskip) * 1000 / OPUS_RATE);
}

static int opus_format(void *st, codec_format_t *f)
{
    (void)st;
    memset(f, 0, sizeof *f);
    f->sample_rate = OPUS_RATE;
    f->channels = S.channels;
    f->bits = 16;
    f->total_samples = (long)(S.end - S.preskip);
    return 0;
}

const codec_t ovl_codec = {
    "opus", "opus",
    opus_open, opus_decode_c, opus_seek_c, opus_duration, opus_close,
    16,
    opus_format, 0, 0, 0, 0, 0
};
