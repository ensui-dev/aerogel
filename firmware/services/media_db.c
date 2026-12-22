/*
 * media_db.c — the media index (see media_db.h for the format and the
 * crash-safety story).
 *
 * The CALLER supplies the record staging buffer and the build appends it in
 * chunks, so RAM is bounded no matter how big the library is. The header is
 * patched in LAST with fs_patch(): that single-sector write is the commit.
 * `crc` is a global CRC32 over the records plus the header words (BRNOMT-92).
 */
#include <string.h>

#include "fs.h"
#include "media_db.h"

static int      s_build_slot;         /* 0 = A, 1 = B (target of the build) */
static uint32_t s_build_count;
static uint32_t s_build_crc;
static uint32_t s_build_buf;          /* records buffered in the caller buf */
static uint8_t *s_buf;
static uint32_t s_chunk_recs;         /* capacity of s_buf, in records      */

static fs_file_t *s_rd;               /* open slot for media_db_get() */
static uint32_t   s_rd_count;
static media_hdr_t s_ok;              /* the last header whose CRC matched */

#ifdef BOARD_AP30
/* Read-ahead for media_db_get() (issue #16). A library view walks every
 * record; one record at a time cost one card command per 512 bytes (~5 s for
 * 5800 tracks). 16 KiB at a time reads as a few multi-block commands. The
 * buffer is RAM the boot loader used for its data (0x0304A000..0x03050000,
 * issue #19): free once the loader has handed over, and only touched after
 * the card is mounted. Above the apx window (ends 0x0304A000). */
#ifndef RA_BUF                          /* host tests point it at a buffer */
#define RA_BUF   ((uint8_t *)0x0304C000u)
#endif
#define RA_BYTES 0x4000u
static uint32_t s_ra_off, s_ra_len;     /* file bytes held; len 0 = none */
#endif

/* CRC-32 (the same polynomial the store uses), bitwise on purpose: it runs on
 * a few hundred KB once per scan, not in any hot path. */
static uint32_t crc32(const void *data, uint32_t len, uint32_t crc)
{
    const uint8_t *p = (const uint8_t *)data;

    while (len--) {
        crc ^= *p++;
        for (int i = 0; i < 8; i++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return crc;
}

const char *media_db_slot_path(int which)
{
    return which ? MEDIA_DB_B : MEDIA_DB_A;
}

/* Read the header of one slot. Returns 1 when it is a valid, committed index
 * whose records hash to its CRC. */
static int read_hdr(int which, media_hdr_t *h)
{
    fs_file_t *f = fs_open_read(media_db_slot_path(which));
    long n;

    if (f == 0)
        return 0;
    n = fs_read(f, h, sizeof *h);
    fs_close(f);
    if (n != (long)sizeof *h)
        return 0;
    if (h->magic != MEDIA_MAGIC || h->version != MEDIA_VERSION ||
        h->rec_bytes != MEDIA_REC_BYTES || h->seq == 0u)
        return 0;
    if (h->count > (0xFFFFFFFFu - MEDIA_HDR_BYTES) / MEDIA_REC_BYTES)
        return 0;
    return 1;
}

/* Verify a header's records AND the header words against its global CRC
 * (one streaming pass). The CRC covers the records followed by the header
 * with its own crc field zeroed (so it can cover itself). */
static int verify_hdr(int which, const media_hdr_t *h)
{
#ifdef BOARD_AP30
    /* Through the read-ahead buffer: 16 KiB per card command instead of one
     * command per sector (its window is gone afterwards). */
#define VBUF   RA_BUF
#define VBYTES RA_BYTES
    s_ra_len = 0;
#else
    uint8_t buf[512];
#define VBUF   buf
#define VBYTES sizeof buf
#endif
    fs_file_t *f;
    uint32_t left = h->count * MEDIA_REC_BYTES, crc = 0;
    media_hdr_t hz = *h;
    long n;

    /* Every library view opens the index. Stream it again only when the
     * header differs from the last one that matched its CRC (a build takes a
     * new seq): that pass was most of a view's time. */
    if (memcmp(h, &s_ok, sizeof s_ok) == 0)
        return 1;
    f = fs_open_read(media_db_slot_path(which));
    if (f == 0)
        return 0;
    if (fs_seek(f, (long)MEDIA_HDR_BYTES) < 0) {
        fs_close(f);
        return 0;
    }
    while (left) {
        unsigned want = left < VBYTES ? left : (unsigned)VBYTES;

        n = fs_read(f, VBUF, want);
        if (n <= 0 || (unsigned)n > want)
            break;
        crc = crc32(VBUF, (uint32_t)n, crc);
        left -= (uint32_t)n;
    }
    fs_close(f);
    if (left != 0u)
        return 0;
    hz.crc = 0;                        /* the CRC excludes its own field */
    crc = crc32(&hz, (uint32_t)sizeof hz, crc);
    if (crc != h->crc)
        return 0;
    s_ok = *h;
    return 1;
}

int media_db_begin(void *buf, uint32_t bytes)
{
    media_hdr_t a, b;
    int have_a, have_b;
    media_hdr_t *cur = 0;

    if (buf == 0 || bytes < MEDIA_REC_BYTES)
        return FS_ERR_ARG;
    s_buf = (uint8_t *)buf;
    s_chunk_recs = bytes / MEDIA_REC_BYTES;

    have_a = read_hdr(0, &a);
    have_b = read_hdr(1, &b);

    /* Target the slot that is not current (an invalid header is never
     * current): rebuilding must never touch the index in use. */
    if (have_a && (!have_b || a.seq >= b.seq)) {
        s_build_slot = 1;
        cur = &a;
    } else {
        s_build_slot = 0;
        cur = have_b ? &b : 0;
    }
    if (cur != 0 && !verify_hdr(s_build_slot == 0 ? 1 : 0, cur))
        cur = 0;                       /* current slot is corrupt: no seq */

    if (fs_truncate(media_db_slot_path(s_build_slot)) != FS_OK)
        return FS_ERR_IO;
    /* Reserve the header sector; media_db_end() patches it in. Zeros come
     * from the (still unused) record buffer, not a 512-byte const table:
     * FW_CODE is full. */
    {
        uint32_t n = bytes < MEDIA_HDR_BYTES ? bytes : MEDIA_HDR_BYTES;
        uint32_t left = MEDIA_HDR_BYTES;

        memset(s_buf, 0, n);
        while (left != 0u) {
            uint32_t k = left < n ? left : n;

            if (fs_append(media_db_slot_path(s_build_slot), s_buf, k) != FS_OK)
                return FS_ERR_IO;
            left -= k;
        }
    }
    s_build_count = 0;
    s_build_crc = 0;
    s_build_buf = 0;
    return FS_OK;
}

static int flush_chunk(void)
{
    uint32_t bytes = s_build_buf * MEDIA_REC_BYTES;

    if (bytes == 0u)
        return FS_OK;
    if (fs_append(media_db_slot_path(s_build_slot), s_buf, bytes) != FS_OK)
        return FS_ERR_IO;
    s_build_crc = crc32(s_buf, bytes, s_build_crc);
    s_build_buf = 0;
    return FS_OK;
}

int media_db_add(const media_rec_t *r)
{
    if (r == 0 || s_buf == 0)
        return FS_ERR_ARG;
    if (s_build_buf == s_chunk_recs && flush_chunk() != FS_OK)
        return FS_ERR_IO;
    memcpy(s_buf + s_build_buf * MEDIA_REC_BYTES, r, MEDIA_REC_BYTES);
    s_build_buf++;
    s_build_count++;
    return FS_OK;
}

void media_db_abort(void)
{
    s_buf = 0;
    s_build_buf = 0;
    s_build_count = 0;
    s_build_crc = 0;
}

int media_db_end(void)
{
    media_hdr_t h;
    uint32_t seq = 0;
    media_hdr_t old;

    if (s_buf == 0)
        return FS_ERR_ARG;
    if (flush_chunk() != FS_OK)
        return FS_ERR_IO;
    s_buf = 0;

    /* Sequence: one past the newest committed index, whichever slot it is. */
    if (read_hdr(0, &old) && old.seq > seq)
        seq = old.seq;
    if (read_hdr(1, &old) && old.seq > seq)
        seq = old.seq;

    memset(&h, 0, sizeof h);
    h.magic = MEDIA_MAGIC;
    h.version = MEDIA_VERSION;
    h.seq = seq + 1u;
    h.count = s_build_count;
    h.rec_bytes = MEDIA_REC_BYTES;
    /* Global CRC: the record bytes (accumulated by flush_chunk) followed by
     * the header words with this field zeroed, so the header is covered too. */
    h.crc = 0;
    h.crc = crc32(&h, (uint32_t)sizeof h, s_build_crc);
    /* Commit: one sector at offset 0, the file's size is left alone. */
    if (fs_patch(media_db_slot_path(s_build_slot), 0u, &h, sizeof h) != FS_OK)
        return FS_ERR_IO;
    return FS_OK;
}

int media_db_open(void)
{
    media_hdr_t a, b, h;
    int have_a, have_b, first, second, which;

    media_db_close();
    have_a = read_hdr(0, &a);
    have_b = read_hdr(1, &b);
    if (!have_a && !have_b)
        return FS_ERR_OPEN;

    if (have_a && have_b)
        first = (a.seq >= b.seq) ? 0 : 1;
    else
        first = have_a ? 0 : 1;
    second = 1 - first;

    /* Newest first, then the older slot: a slot whose shape check passes but
     * whose global CRC fails (a torn header, a damaged record) must fall back
     * to the other one instead of reporting "no index". */
    if ((first == 0 ? have_a : have_b) &&
        read_hdr(first, &h) && verify_hdr(first, &h)) {
        which = first;
    } else if ((second == 0 ? have_a : have_b) &&
               read_hdr(second, &h) && verify_hdr(second, &h)) {
        which = second;
    } else {
        return FS_ERR_OPEN;
    }

    s_rd = fs_open_read(media_db_slot_path(which));
    if (s_rd == 0)
        return FS_ERR_OPEN;
    s_rd_count = h.count;
    return FS_OK;
}

uint32_t media_db_count(void)
{
    return s_rd ? s_rd_count : 0u;
}

int media_db_get(uint32_t i, media_rec_t *out)
{
    long n;

    if (s_rd == 0 || out == 0 || i >= s_rd_count)
        return FS_ERR_ARG;
#ifdef BOARD_AP30
    {
        uint32_t off = MEDIA_HDR_BYTES + i * MEDIA_REC_BYTES;

        if (off < s_ra_off || off + MEDIA_REC_BYTES > s_ra_off + s_ra_len) {
            /* A whole window for a walk (record 0, or the one after the
             * window), 1 KiB for a record out of order: the rows of a sorted
             * list each cost a 16 KiB read before. */
            uint32_t want = (i == 0u || (off >= s_ra_off &&
                             off <= s_ra_off + s_ra_len)) ? RA_BYTES : 1024u;

            s_ra_len = 0;
            s_ra_off = off & ~511u;     /* sector-aligned: bulk reads */
            if (fs_seek(s_rd, (long)s_ra_off) < 0)
                return FS_ERR_IO;
            n = fs_read(s_rd, RA_BUF, want);
            if (n < (long)(off - s_ra_off + MEDIA_REC_BYTES))
                return FS_ERR_IO;
            s_ra_len = (uint32_t)n;
        }
        memcpy(out, RA_BUF + (off - s_ra_off), MEDIA_REC_BYTES);
        return FS_OK;
    }
#else
    if (fs_seek(s_rd, (long)(MEDIA_HDR_BYTES + i * MEDIA_REC_BYTES)) < 0)
        return FS_ERR_IO;
    n = fs_read(s_rd, out, MEDIA_REC_BYTES);
    return n == (long)MEDIA_REC_BYTES ? FS_OK : FS_ERR_IO;
#endif
}

void media_db_close(void)
{
    if (s_rd != 0) {
        fs_close(s_rd);
        s_rd = 0;
    }
    s_rd_count = 0;
#ifdef BOARD_AP30
    s_ra_len = 0;                       /* the next open may be another slot */
#endif
}

int media_db_is_open(void)
{
    return s_rd != 0;
}
