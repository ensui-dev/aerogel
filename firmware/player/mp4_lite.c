/*
 * mp4_lite.c -- minimal MP4 / M4A audio demuxer. See mp4_lite.h.
 *
 * Written from ISO/IEC 14496-12 (ISO base media file format) and 14496-14
 * (MP4 file format / esds), plus the iTunes ilst layout. No third-party code.
 */
#include "mp4_lite.h"

#include <string.h>

#define FOURCC(a, b, c, d) \
    ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(p[0] << 8 | p[1]);
}

static int rd_at(mp4_t *m, long off, void *buf, long n)
{
    uint8_t *d = (uint8_t *)buf;

    if (m->io->tell(m->io->ctx) != off && m->io->seek(m->io->ctx, off) != off)
        return -1;
    while (n > 0) {
        long r = m->io->read(m->io->ctx, d, n);

        if (r <= 0)
            return -1;
        d += r;
        n -= r;
    }
    return 0;
}

/* Atom header at `off` (inside [off, end)): type and the body range. */
static int atom_at(mp4_t *m, long off, long end, uint32_t *type,
                   long *body, long *next)
{
    uint8_t h[16];
    uint32_t sz;

    if (end - off < 8 || rd_at(m, off, h, 8) != 0)
        return -1;
    sz = be32(h);
    *type = be32(h + 4);
    *body = off + 8;
    if (sz == 1) {                       /* 64-bit size */
        if (end - off < 16 || rd_at(m, off + 8, h + 8, 8) != 0 || be32(h + 8) != 0)
            return -1;
        sz = be32(h + 12);
        *body = off + 16;
    } else if (sz == 0) {
        sz = (uint32_t)(end - off);      /* to the end of the parent */
    }
    if (sz < (uint32_t)(*body - off) || (long)sz > end - off)
        return -1;
    *next = off + (long)sz;
    return 0;
}

/* ---- tables ---------------------------------------------------------------- */

static void tab_set(mp4_tab_t *t, long off, uint32_t n, uint8_t esz, uint8_t words)
{
    t->off = off;
    t->n = n;
    t->esz = esz;
    t->words = words;
    t->wide = (esz == 8 && words == 1);
    t->base = t->cnt = 0;
}

/* Entry i (words u32 into out). Refills the window when needed. */
static int tab_get(mp4_t *m, mp4_tab_t *t, uint32_t i, uint32_t *out)
{
    uint8_t b[12];
    uint32_t k;

    if (i >= t->n)
        return -1;
    if (t->cache == 0) {                 /* no cache: read the one entry */
        if (rd_at(m, t->off + (long)i * t->esz, b, t->esz) != 0)
            return -1;
        for (k = 0; k < t->words; k++)
            out[k] = be32(b + (t->wide ? 4 : 4 * k));
        return 0;
    }
    if (i < t->base || i >= t->base + t->cnt) {
        uint32_t n = t->n - i < t->cap ? t->n - i : t->cap;
        uint32_t e;

        t->cnt = 0;
        if (m->io->seek(m->io->ctx, t->off + (long)i * t->esz) < 0)
            return -1;
        for (e = 0; e < n; e++) {
            uint32_t *w = t->cache + e * t->words;

            if (m->io->read(m->io->ctx, b, t->esz) != t->esz)
                return -1;
            for (k = 0; k < t->words; k++)
                w[k] = be32(b + (t->wide ? 4 : 4 * k));
            t->cnt = e + 1;
        }
        t->base = i;
    }
    for (k = 0; k < t->words; k++)
        out[k] = t->cache[(i - t->base) * t->words + k];
    return 0;
}

void mp4_set_caches(mp4_t *m, uint32_t *stts, uint32_t *stsc, uint32_t *stco,
                    uint32_t *stsz, uint32_t cap)
{
    m->stts.cache = stts; m->stts.cap = cap / 2u;
    m->stsc.cache = stsc; m->stsc.cap = cap / 3u;
    m->stco.cache = stco; m->stco.cap = cap;
    m->stsz.cache = stsz; m->stsz.cap = cap;
}

/* ---- tags (iTunes ilst) ------------------------------------------------------ */

static void put_text(char *dst, int cap, const uint8_t *s, uint32_t n)
{
    uint32_t i = 0, o = 0;

    while (i < n && s[i]) {
        uint32_t l = s[i] < 0x80 ? 1u : (s[i] >> 5) == 6 ? 2u : (s[i] >> 4) == 14 ? 3u : 4u;

        if (i + l > n || o + l >= (uint32_t)cap)
            break;
        if (l == 1 && s[i] < 0x20) {     /* control char -> space */
            dst[o++] = ' ';
            i++;
            continue;
        }
        memcpy(dst + o, s + i, l);
        o += l;
        i += l;
    }
    dst[o] = '\0';
}

static void ilst_item(mp4_t *m, uint32_t type, long body, long end, codec_meta_t *meta)
{
    uint8_t v[72];
    uint32_t dt, nb, n;
    long db, dn;

    if (atom_at(m, body, end, &dt, &db, &dn) != 0 || dt != FOURCC('d', 'a', 't', 'a') ||
        dn - db < 8)
        return;
    nb = (uint32_t)(dn - db - 8);
    n = nb < sizeof v ? nb : (uint32_t)sizeof v;
    if (rd_at(m, db + 8, v, (long)n) != 0)
        return;
    switch (type) {
    case FOURCC(0xA9, 'n', 'a', 'm'): put_text(meta->title, sizeof meta->title, v, n); break;
    case FOURCC(0xA9, 'A', 'R', 'T'): put_text(meta->artist, sizeof meta->artist, v, n); break;
    case FOURCC(0xA9, 'a', 'l', 'b'): put_text(meta->album, sizeof meta->album, v, n); break;
    case FOURCC(0xA9, 'g', 'e', 'n'): put_text(meta->genre, sizeof meta->genre, v, n); break;
    case FOURCC('a', 'A', 'R', 'T'): put_text(meta->album_artist, sizeof meta->album_artist, v, n); break;
    case FOURCC(0xA9, 'w', 'r', 't'): put_text(meta->composer, sizeof meta->composer, v, n); break;
    case FOURCC(0xA9, 'd', 'a', 'y'):
        if (n >= 4 && v[0] >= '0' && v[0] <= '9') {
            int y = 0;

            for (int i = 0; i < 4 && v[i] >= '0' && v[i] <= '9'; i++)
                y = y * 10 + (v[i] - '0');
            meta->year = y;
        }
        break;
    case FOURCC('t', 'r', 'k', 'n'):
        if (n >= 4)
            meta->track = be16(v + 2);
        break;
    case FOURCC('d', 'i', 's', 'k'):
        if (n >= 4)
            meta->disc = be16(v + 2);
        break;
    default:
        break;
    }
}

static void parse_ilst(mp4_t *m, long off, long end, codec_meta_t *meta)
{
    uint32_t t;
    long b, n;

    while (off < end && atom_at(m, off, end, &t, &b, &n) == 0) {
        ilst_item(m, t, b, n, meta);
        off = n;
    }
}

/* meta is a full box (4 bytes version/flags) in iTunes files; QuickTime-style
 * files omit them. Detect by peeking at the first child's type. */
static void parse_meta(mp4_t *m, long off, long end, codec_meta_t *meta)
{
    uint8_t h[12];
    uint32_t t;
    long b, n;

    if (rd_at(m, off, h, 12) != 0)
        return;
    if (be32(h) == 0)
        off += 4;
    while (off < end && atom_at(m, off, end, &t, &b, &n) == 0) {
        if (t == FOURCC('i', 'l', 's', 't'))
            parse_ilst(m, b, n, meta);
        off = n;
    }
}

/* ---- sample description ---------------------------------------------------- */

static uint32_t desc_len(mp4_t *m, long *off)
{
    uint8_t c;
    uint32_t n = 0;

    for (int i = 0; i < 4; i++) {
        if (rd_at(m, (*off)++, &c, 1) != 0)
            return 0;
        n = n << 7 | (c & 0x7Fu);
        if (!(c & 0x80))
            break;
    }
    return n;
}

static int parse_esds(mp4_t *m, long off, long end)
{
    uint8_t b[16];
    uint32_t len;

    off += 4;                                /* version/flags */
    if (rd_at(m, off++, b, 1) != 0 || b[0] != 3)
        return -1;
    (void)desc_len(m, &off);
    if (rd_at(m, off, b, 3) != 0)
        return -1;
    off += 3;
    if (b[2] & 0x80) off += 2;
    if (b[2] & 0x40) { if (rd_at(m, off, b + 3, 1) != 0) return -1; off += 1 + b[3]; }
    if (b[2] & 0x20) off += 2;
    if (rd_at(m, off++, b, 1) != 0 || b[0] != 4)
        return -1;
    (void)desc_len(m, &off);
    if (rd_at(m, off, b, 13) != 0)
        return -1;
    m->max_bitrate = be32(b + 5);
    off += 13;
    if (rd_at(m, off++, b, 1) != 0 || b[0] != 5)
        return -1;
    len = desc_len(m, &off);
    if (len == 0 || len > MP4_CFG_MAX || off + (long)len > end)
        return -1;
    if (rd_at(m, off, m->cfg, (long)len) != 0)
        return -1;
    m->cfg_len = len;
    return 0;
}

/* Children of a sample entry (also of a QuickTime 'wave' atom). */
static int parse_entry_kids(mp4_t *m, long off, long end)
{
    uint32_t t;
    long b, n;

    while (off < end && atom_at(m, off, end, &t, &b, &n) == 0) {
        if (t == FOURCC('a', 'l', 'a', 'c') && m->codec == MP4_ALAC && n - b >= 28) {
            m->cfg_len = 24;                 /* ALACSpecificConfig after v/f */
            if (rd_at(m, b + 4, m->cfg, 24) != 0)
                return -1;
        } else if (t == FOURCC('e', 's', 'd', 's') && m->codec == MP4_MP4A) {
            if (parse_esds(m, b, n) != 0)
                return -1;
        } else if (t == FOURCC('w', 'a', 'v', 'e')) {
            (void)parse_entry_kids(m, b, n);
        }
        off = n;
    }
    return 0;
}

static int parse_stsd(mp4_t *m, long off, long end)
{
    uint8_t e[44];
    uint32_t t, ver;
    long b, n;

    if (atom_at(m, off + 8, end, &t, &b, &n) != 0)   /* first entry */
        return -1;
    if (t != MP4_ALAC && t != MP4_MP4A)
        return -1;
    if (rd_at(m, b, e, 28) != 0)
        return -1;
    m->codec = t;
    ver = be16(e + 8);
    m->channels = be16(e + 16);
    m->bits = be16(e + 18);
    m->rate = be32(e + 24) >> 16;
    b += 28 + (ver == 1 ? 16 : ver == 2 ? 36 : 0);
    if (parse_entry_kids(m, b, n) != 0 || m->cfg_len == 0)
        return -1;
    if (m->codec == MP4_ALAC) {              /* the cookie is authoritative */
        m->bits = m->cfg[5];
        m->channels = m->cfg[9];
        m->rate = be32(m->cfg + 20);
    }
    return 0;
}

static int parse_stbl(mp4_t *m, long off, long end)
{
    uint8_t h[12];
    uint32_t t;
    long b, n;
    int have = 0;

    while (off < end && atom_at(m, off, end, &t, &b, &n) == 0) {
        if (t != FOURCC('s', 't', 's', 'd') && n - b >= 12 && rd_at(m, b, h, 12) != 0)
            return -1;
        switch (t) {
        case FOURCC('s', 't', 's', 'd'):
            if (parse_stsd(m, b, n) != 0)
                return -1;
            have |= 1;
            break;
        case FOURCC('s', 't', 't', 's'):
            tab_set(&m->stts, b + 8, be32(h + 4), 8, 2); have |= 2; break;
        case FOURCC('s', 't', 's', 'c'):
            tab_set(&m->stsc, b + 8, be32(h + 4), 12, 3); have |= 4; break;
        case FOURCC('s', 't', 'c', 'o'):
            tab_set(&m->stco, b + 8, be32(h + 4), 4, 1); have |= 8; break;
        case FOURCC('c', 'o', '6', '4'):
            tab_set(&m->stco, b + 8, be32(h + 4), 8, 1); have |= 8; break;
        case FOURCC('s', 't', 's', 'z'):
            m->stsz_const = be32(h + 4);
            m->nsamples = be32(h + 8);
            tab_set(&m->stsz, b + 12, m->stsz_const ? 0 : m->nsamples, 4, 1);
            have |= 16;
            break;
        default:
            break;
        }
        off = n;
    }
    return have == 31 ? 0 : -1;
}

/* Walk containers down to stbl. Returns 1 when this trak is a usable audio
 * track, 0 when it is some other track, < 0 on error. */
static int parse_trak(mp4_t *m, long off, long end)
{
    uint8_t h[32];
    uint32_t t;
    long b, n;
    int soun = 0, ok = 0;

    while (off < end && atom_at(m, off, end, &t, &b, &n) == 0) {
        switch (t) {
        case FOURCC('m', 'd', 'i', 'a'):
        case FOURCC('m', 'i', 'n', 'f'):
        case FOURCC('e', 'd', 't', 's'): {
            int r = parse_trak(m, b, n);

            if (r < 0)
                return r;
            if (r > 0)
                ok = 1;
            break;
        }
        case FOURCC('m', 'd', 'h', 'd'):
            if (rd_at(m, b, h, 32) != 0)
                return -1;
            if (h[0] == 1) {
                m->timescale = be32(h + 20);
                m->duration = be32(h + 28);  /* low word of the u64 */
            } else {
                m->timescale = be32(h + 12);
                m->duration = be32(h + 16);
            }
            break;
        case FOURCC('h', 'd', 'l', 'r'):
            if (rd_at(m, b, h, 12) != 0)
                return -1;
            if (be32(h + 8) != FOURCC('s', 'o', 'u', 'n'))
                return 0;                    /* not audio: skip this trak */
            soun = 1;
            break;
        case FOURCC('e', 'l', 's', 't'): {
            uint32_t cnt, i, esz;

            if (rd_at(m, b, h, 8) != 0)
                return -1;
            cnt = be32(h + 4);
            esz = h[0] == 1 ? 20u : 12u;
            for (i = 0; i < cnt && i < 4u; i++) {
                if (rd_at(m, b + 8 + (long)(i * esz), h, (long)esz) != 0)
                    return -1;
                if (esz == 12) {
                    if ((int32_t)be32(h + 4) < 0)
                        continue;            /* empty edit */
                    m->edit_len = be32(h);
                    m->edit_skip = be32(h + 4);
                } else {
                    if ((int32_t)be32(h + 8) < 0)
                        continue;
                    m->edit_len = be32(h + 4);
                    m->edit_skip = be32(h + 12);
                }
                break;
            }
            break;
        }
        case FOURCC('s', 't', 'b', 'l'):
            if (parse_stbl(m, b, n) == 0)
                ok = 1;
            break;
        default:
            break;
        }
        off = n;
    }
    (void)soun;
    return ok;
}

static void reset_track(mp4_t *m)
{
    m->codec = 0;
    m->cfg_len = 0;
    m->edit_skip = m->edit_len = 0;
}

int mp4_open(mp4_t *m, codec_io_t *io, codec_meta_t *meta)
{
    uint8_t h[24];
    uint32_t t, t2;
    long off = 0, end, b, n, b2, n2;
    int found = 0;

    m->io = io;
    m->file_size = io->size(io->ctx);
    end = m->file_size > 0 ? m->file_size : 0x7FFFFFFF;
    if (rd_at(m, 4, h, 4) != 0 || be32(h) != FOURCC('f', 't', 'y', 'p'))
        return CODEC_ERR_FORMAT;
    while (off < end && !found && atom_at(m, off, end, &t, &b, &n) == 0) {
        if (t == FOURCC('m', 'o', 'o', 'v')) {
            long o = b;

            while (o < n && atom_at(m, o, n, &t2, &b2, &n2) == 0) {
                if (t2 == FOURCC('m', 'v', 'h', 'd')) {
                    if (rd_at(m, b2, h, 24) != 0)
                        return CODEC_ERR_IO;
                    m->movie_timescale = h[0] == 1 ? be32(h + 20) : be32(h + 12);
                } else if (t2 == FOURCC('t', 'r', 'a', 'k') && !found) {
                    reset_track(m);
                    if (parse_trak(m, b2, n2) > 0 && m->codec)
                        found = 1;
                } else if (meta && (t2 == FOURCC('u', 'd', 't', 'a') ||
                                    t2 == FOURCC('m', 'e', 't', 'a'))) {
                    if (t2 == FOURCC('m', 'e', 't', 'a')) {
                        parse_meta(m, b2, n2, meta);
                    } else {
                        uint32_t t3;
                        long b3, n3, o3 = b2;

                        while (o3 < n2 && atom_at(m, o3, n2, &t3, &b3, &n3) == 0) {
                            if (t3 == FOURCC('m', 'e', 't', 'a'))
                                parse_meta(m, b3, n3, meta);
                            o3 = n3;
                        }
                    }
                }
                o = n2;
            }
            if (!found)
                return CODEC_ERR_UNSUPPORTED;
        }
        off = n;
    }
    if (!found || m->nsamples == 0 || m->stco.n == 0 || m->stsc.n == 0 ||
        m->timescale == 0 || m->channels == 0 || m->channels > 2)
        return found ? CODEC_ERR_UNSUPPORTED : CODEC_ERR_FORMAT;
    if (m->rate == 0)
        m->rate = m->timescale;
    /* elst segment duration is in the movie timescale: convert. */
    if (m->edit_len && m->movie_timescale && m->movie_timescale != m->timescale)
        m->edit_len = (uint32_t)((uint64_t)m->edit_len * m->timescale / m->movie_timescale);
    m->sample = 0;
    m->chunk = 0;
    m->left = 0;
    m->si = 0;
    m->pos = 0;
    return CODEC_OK;
}

uint32_t mp4_total(const mp4_t *m)
{
    return m->duration;
}

/* Packets per chunk of stsc entry si, and that entry's first chunk (0-based). */
static int stsc_entry(mp4_t *m, uint32_t si, uint32_t *first, uint32_t *spc)
{
    uint32_t w[3];

    if (tab_get(m, &m->stsc, si, w) != 0 || w[0] == 0)
        return -1;
    *first = w[0] - 1u;
    *spc = w[1];
    return 0;
}

/* Enter chunk c: packets in it and its offset. */
static int enter_chunk(mp4_t *m, uint32_t c)
{
    uint32_t first, spc, nf, ns, off;

    if (c >= m->stco.n)
        return 1;
    if (stsc_entry(m, m->si, &first, &spc) != 0)
        return -1;
    while (m->si + 1 < m->stsc.n) {
        if (stsc_entry(m, m->si + 1, &nf, &ns) != 0)
            return -1;
        if (c < nf)
            break;
        m->si++;
        spc = ns;
    }
    if (tab_get(m, &m->stco, c, &off) != 0)
        return -1;
    m->chunk = c;
    m->left = spc;
    m->pos = (long)off;
    return 0;
}

static int sample_size(mp4_t *m, uint32_t s, uint32_t *size)
{
    if (m->stsz_const) {
        *size = m->stsz_const;
        return 0;
    }
    return tab_get(m, &m->stsz, s, size);
}

int mp4_next(mp4_t *m, long *off, uint32_t *size)
{
    int r;

    if (m->sample >= m->nsamples)
        return 1;
    while (m->left == 0) {
        r = enter_chunk(m, m->sample == 0 && m->pos == 0 ? 0 : m->chunk + 1);
        if (r != 0)
            return r;
    }
    if (sample_size(m, m->sample, size) != 0)
        return -1;
    *off = m->pos;
    m->pos += (long)*size;
    m->sample++;
    m->left--;
    return 0;
}

long mp4_seek_time(mp4_t *m, uint32_t t)
{
    uint32_t w[3], i, s = 0, acc = 0, first, spc, nf, ns, c, k, sz;

    /* time -> packet via stts (count, delta) */
    for (i = 0; i < m->stts.n; i++) {
        if (tab_get(m, &m->stts, i, w) != 0)
            return -1;
        if (w[1] && t < acc + w[0] * w[1]) {
            uint32_t d = (t - acc) / w[1];

            s += d;
            acc += d * w[1];
            break;
        }
        s += w[0];
        acc += w[0] * w[1];
    }
    if (s >= m->nsamples)
        s = m->nsamples ? m->nsamples - 1 : 0;

    /* packet -> chunk via stsc */
    m->si = 0;
    c = 0;
    k = s;
    for (i = 0; i < m->stsc.n; i++) {
        if (stsc_entry(m, i, &first, &spc) != 0 || spc == 0)
            return -1;
        nf = m->stco.n;
        if (i + 1 < m->stsc.n && stsc_entry(m, i + 1, &nf, &ns) != 0)
            return -1;
        if (k < (nf - first) * spc) {
            c = first + k / spc;
            k %= spc;
            m->si = i;
            break;
        }
        k -= (nf - first) * spc;
    }
    if (enter_chunk(m, c) != 0)
        return -1;
    m->sample = s - k;
    while (k--) {                            /* skip packets inside the chunk */
        if (sample_size(m, m->sample, &sz) != 0)
            return -1;
        m->pos += (long)sz;
        m->sample++;
        m->left--;
    }
    return (long)acc;
}
