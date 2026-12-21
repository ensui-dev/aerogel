/*
 * ogg_lite.c -- see ogg_lite.h.
 *
 * Pages are found by their "OggS" capture pattern and checked by version and
 * serial number; the CRC is not verified (a false capture inside packet data
 * needs the right version byte and serial too, and only matters to a seek's
 * bisection, which a later page corrects).
 */
#include "ogg_lite.h"

#include <string.h>

/* ---- buffered reader --------------------------------------------------- */

static long br_tell(const ogg_t *o)
{
    return o->rb_off + o->rb_pos;
}

static void br_seek(ogg_t *o, long off)
{
    if (off >= o->rb_off && off <= o->rb_off + o->rb_len) {
        o->rb_pos = (int)(off - o->rb_off);
        return;
    }
    o->rb_off = off;
    o->rb_len = o->rb_pos = 0;
}

/* Refill when empty. 0 = data available, 1 = end of file, < 0 = error. */
static int br_fill(ogg_t *o)
{
    long n;

    if (o->rb_pos < o->rb_len)
        return 0;
    o->rb_off += o->rb_len;
    o->rb_len = o->rb_pos = 0;
    if (o->rb_off >= o->file_size)
        return 1;
    {
        long at = o->io->tell(o->io->ctx);

        /* A short gap ahead (the rest of a small page's body: taggers often
         * split a big OpusTags packet into 4 KiB pages) is read through: a
         * seek costs a round trip to the AP, whose read-ahead restarts. */
        while (at < o->rb_off && o->rb_off - at <= OGG_SKIP_READ) {
            long k = o->rb_off - at;

            if (k > OGG_RB_BYTES - (at & 511))
                k = OGG_RB_BYTES - (at & 511);
            n = o->io->read(o->io->ctx, o->rb, k);
            if (n <= 0)
                return n < 0 ? -1 : 1;
            at += n;
        }
        if (at != o->rb_off && o->io->seek(o->io->ctx, o->rb_off) != o->rb_off)
            return -1;
    }
    /* Up to the next sector boundary after OGG_RB_BYTES: right after a seek
     * that is exactly the chunk the AP reads ahead first (bfs.c), so a page
     * walk over a big OpusTags packet waits for one chunk per page. */
    n = o->io->read(o->io->ctx, o->rb, OGG_RB_BYTES - (o->rb_off & 511));
    if (n < 0)
        return -1;
    if (n == 0)
        return 1;
    o->rb_len = (int)n;
    return 0;
}

/* Read (dst != NULL) or skip n bytes. 0 = done, 1 = end of file, < 0 error. */
static int br_read(ogg_t *o, uint8_t *dst, long n)
{
    if (dst == 0) {
        long to = br_tell(o) + n;

        if (to > o->file_size)
            return 1;
        br_seek(o, to);
        return 0;
    }
    while (n > 0) {
        int r = br_fill(o), k;

        if (r != 0)
            return r;
        k = o->rb_len - o->rb_pos;
        if (k > n)
            k = (int)n;
        memcpy(dst, o->rb + o->rb_pos, (size_t)k);
        o->rb_pos += k;
        dst += k;
        n -= k;
    }
    return 0;
}

/* ---- pages ------------------------------------------------------------- */

static long body_bytes(const ogg_t *o)
{
    long n = 0;
    int i;

    for (i = 0; i < o->nseg; i++)
        n += o->lace[i];
    return n;
}

/* Find and read the next page header of our stream, starting before
 * `limit` (file offset). 0 = page, 1 = none, < 0 = error. */
static int page_next(ogg_t *o, long limit)
{
    static const uint8_t cap[4] = { 'O', 'g', 'g', 'S' };
    uint8_t h[23];
    int m = 0, r;

    for (;;) {
        long at;

        /* capture pattern */
        m = 0;
        while (m < 4) {
            if (br_tell(o) >= limit + m)
                return 1;
            r = br_fill(o);
            if (r != 0)
                return r;
            {
                uint8_t c = o->rb[o->rb_pos++];

                if (c == cap[m])
                    m++;
                else
                    m = (c == 'O') ? 1 : 0;
            }
        }
        at = br_tell(o) - 4;
        r = br_read(o, h, 23);
        if (r != 0)
            return r;
        if (h[0] != 0) {                    /* version: not a real page */
            br_seek(o, at + 1);
            continue;
        }
        o->nseg = h[22];
        r = br_read(o, o->lace, o->nseg);
        if (r != 0)
            return r;
        {
            uint32_t serial = (uint32_t)h[10] | (uint32_t)h[11] << 8 |
                              (uint32_t)h[12] << 16 | (uint32_t)h[13] << 24;

            if (!o->have_serial) {
                o->serial = serial;
                o->have_serial = 1;
            } else if (serial != o->serial) {
                r = br_read(o, 0, body_bytes(o));   /* another stream */
                if (r != 0)
                    return r;
                continue;
            }
        }
        {
            uint64_t g = 0;
            int i;

            for (i = 7; i >= 0; i--)
                g = g << 8 | h[2 + i];
            o->gran = (int64_t)g;
        }
        o->flags = h[1];
        o->page_off = at;
        o->seg = 0;
        return 0;
    }
}

/* ---- API ---------------------------------------------------------------- */

void ogg_init(ogg_t *o, codec_io_t *io)
{
    memset(o, 0, sizeof *o);
    o->io = io;
    o->file_size = io->size(io->ctx);
    if (o->file_size < 0)
        o->file_size = 0;
}

long ogg_tell(const ogg_t *o)
{
    return br_tell(o);
}

void ogg_seek_raw(ogg_t *o, long off)
{
    br_seek(o, off);
    o->nseg = o->seg = 0;
    o->mid = 0;
}

int ogg_packet(ogg_t *o, uint8_t *buf, uint32_t cap, uint32_t *len)
{
    uint32_t n = 0;
    int drop = 0, r;

    for (;;) {
        uint8_t l;

        if (o->seg >= o->nseg) {
            r = page_next(o, o->file_size);
            if (r != 0) {
                o->mid = 0;
                return r;
            }
            if (o->flags & 1) {             /* continues a packet */
                if (!o->mid) {
                    /* its head was never read (a seek): skip the tail */
                    while (o->seg < o->nseg) {
                        l = o->lace[o->seg++];
                        if ((r = br_read(o, 0, l)) != 0)
                            return r;
                        if (l < 255)
                            break;
                    }
                    continue;
                }
            } else if (o->mid) {            /* lost tail: drop the head */
                o->mid = 0;
                n = 0;
                drop = 0;
            }
            continue;
        }
        l = o->lace[o->seg++];
        if (!drop && n + l <= cap) {
            if ((r = br_read(o, buf + n, l)) != 0)
                return r;
            n += l;
        } else {
            drop = 1;
            if ((r = br_read(o, 0, l)) != 0)
                return r;
        }
        o->mid = 1;
        if (l < 255) {
            o->mid = 0;
            if (drop)
                return 2;
            *len = n;
            return 0;
        }
    }
}

/* Next page of our stream that carries a granule, before `limit`; the body
 * is skipped. 0 = found, 1 = none, < 0 = error. */
static int granule_page(ogg_t *o, long limit)
{
    int r;

    for (;;) {
        r = page_next(o, limit);
        if (r != 0)
            return r;
        if ((r = br_read(o, 0, body_bytes(o))) != 0)
            return r;
        o->seg = o->nseg;
        if (o->gran != -1)
            return 0;
    }
}

int64_t ogg_seek_granule(ogg_t *o, long data_off, int64_t target)
{
    long lo = data_off, hi = o->file_size, best = -1;
    int64_t bestg = -1;
    int i, last;

    while (hi - lo > 2 * OGG_RB_BYTES) {
        long mid = lo + (hi - lo) / 2;

        ogg_seek_raw(o, mid);
        if (granule_page(o, hi) == 0 && o->gran < target) {
            best = o->page_off;
            bestg = o->gran;
            lo = o->page_off + 1;
        } else {
            hi = mid;
        }
    }
    /* linear: last page before target, from the bisection's lower bound */
    ogg_seek_raw(o, best >= 0 ? best : lo);
    while (granule_page(o, o->file_size) == 0) {
        if (o->gran >= target)
            break;
        best = o->page_off;
        bestg = o->gran;
    }
    if (best < 0)
        return -1;

    /* re-read that page and consume the packets that end on it, so the
     * next packet starts at its granule */
    ogg_seek_raw(o, best);
    if (page_next(o, o->file_size) != 0)
        return -1;
    last = -1;
    for (i = 0; i < o->nseg; i++)
        if (o->lace[i] < 255)
            last = i;
    for (i = 0; i <= last; i++)
        if (br_read(o, 0, o->lace[i]) != 0)
            return -1;
    o->seg = (uint8_t)(last + 1);
    o->mid = 0;
    return bestg;
}

long ogg_first_audio_page(ogg_t *o, long from)
{
    long lo = from, hi = o->file_size, best = -1;

    /* A header packet that ends on the page at `from` (granule 0 there): the
     * caller's walk reads that one page, no faster way. */
    ogg_seek_raw(o, from);
    if (page_next(o, hi) != 0 || o->gran != -1)
        return -1;
    /* Pages of the header packets carry granule 0 (the last one) or -1, audio
     * pages a positive one, so "granule > 0" is false then true across the
     * file: bisect on the first page found after each midpoint, reading its
     * header only. (A false capture needs a version byte of 0, which base64
     * picture text in OpusTags cannot contain. An audio page without a
     * packet end also reads -1; the page found after it continues a packet,
     * which the caller checks.) */
    while (hi - lo > 2 * OGG_RB_BYTES) {
        long mid = lo + (hi - lo) / 2;

        ogg_seek_raw(o, mid);
        if (page_next(o, hi) != 0) {
            hi = mid;                       /* the page across mid began before */
        } else if (o->gran > 0) {
            best = o->page_off;
            hi = mid;
        } else {
            lo = o->page_off + 1;           /* a header page: audio is after */
        }
    }
    ogg_seek_raw(o, lo);
    while (page_next(o, best >= 0 ? best + 1 : o->file_size) == 0) {
        if (o->gran > 0)
            return o->page_off;
        if (br_read(o, 0, body_bytes(o)) != 0)
            break;
        o->seg = o->nseg;
    }
    return best;
}

int64_t ogg_last_granule(ogg_t *o)
{
    long back = 8192;
    int64_t g = -1;

    for (;;) {
        long start = o->file_size - back;

        if (start < 0)
            start = 0;
        ogg_seek_raw(o, start);
        while (granule_page(o, o->file_size) == 0)
            g = o->gran;
        if (g != -1 || start == 0)
            return g;
        back *= 4;
    }
}
