/*
 * folder_sort.c — sorted folder order for the Files browser (folder_sort.h).
 *
 * Working memory is the caller's (folder_sort_res.c hands over the scratch
 * region behind the loaded code on AP30):
 *
 *   [perm: FSORT_MAX x uint16] [chunk: FSORT_CHUNK dirents] [keys / io]
 *
 * keys: one record per entry, `kl` bytes: the folder flag, then the name cut
 * to kl - 2 bytes and NUL-terminated. kl shrinks with the folder size so the
 * keys always fit.
 *
 * SORT.IDX slot layout (FSORT_SLOT bytes). A folder may use either slot of
 * the pair 2 * (path hash % (FSORT_SLOTS / 2)) + 0 / 1; a new folder takes an
 * empty one, else the one stored longer ago (fsort_hdr_t.seq):
 *
 *   [header: 512 bytes, fsort_hdr_t at its start] [order: FSORT_MAX x uint16]
 *
 * A rewrite clears the header's magic first, then writes the order, then the
 * whole header: a write cut short leaves a slot that reads as empty.
 */
#include <string.h>

#include "folder_sort.h"
#include "media_query.h"

#define FSORT_MAGIC    0x54525346u     /* "FSRT" */
#define FSORT_VERSION  1u
#define FSORT_HDR      512u
#define FSORT_SLOT     (FSORT_HDR + FSORT_MAX * 2u)
#define FSORT_FILE     (FSORT_SLOTS * FSORT_SLOT)
#define FSORT_CHUNK    8u
#define FSORT_KEY_MAX  130u            /* flag + 128 name bytes + NUL */
#define FSORT_KEY_MIN  8u
#define FSORT_PATH_CAP 224u

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t count;                    /* entries in the folder            */
    uint32_t hash;                     /* listing hash (fsort_hash_ent)    */
    char     path[FSORT_PATH_CAP];     /* the folder the slot belongs to   */
    uint32_t seq;                      /* store order (0 in older files)   */
} fsort_hdr_t;

typedef struct {
    uint16_t *perm;
    fs_dirent_t *chunk;
    uint8_t *rest;                     /* keys, or the header / zero buffer */
    uint32_t rest_bytes;
} fsort_mem_t;

#define FNV_OFF   2166136261u
#define FNV_PRIME 16777619u

static uint32_t fnv(uint32_t h, const char *s)
{
    while (*s != '\0') {
        h ^= (uint8_t)*s++;
        h *= FNV_PRIME;
    }
    return h;
}

static uint32_t hash_ent(uint32_t h, const fs_dirent_t *e)
{
    h = fnv(h, e->name);
    h ^= e->is_dir ? 0x2Fu : 0xFFu;    /* also ends the name */
    return h * FNV_PRIME;
}

/* The first slot of the pair `dir` may use. */
static uint32_t slot_of(const char *dir)
{
    return fnv(FNV_OFF, dir) % (FSORT_SLOTS / 2u) * 2u;
}

/* "/" and "" list the volumes, which have no listing on the card. */
static int is_volume_list(const char *dir)
{
    while (*dir == '/')
        dir++;
    return *dir == '\0';
}

static int mem_split(void *work, uint32_t bytes, fsort_mem_t *m)
{
    uint32_t head = FSORT_MAX * 2u + FSORT_CHUNK * (uint32_t)sizeof(fs_dirent_t);

    if (work == 0 || bytes < head + FSORT_HDR)
        return -1;
    m->perm = (uint16_t *)work;
    m->chunk = (fs_dirent_t *)(void *)((uint8_t *)work + FSORT_MAX * 2u);
    m->rest = (uint8_t *)work + head;
    m->rest_bytes = bytes - head;
    return 0;
}

/* ---- walking the folder ------------------------------------------------ */

typedef void (*fsort_visit_t)(void *ctx, uint32_t pos, const fs_dirent_t *e);

/* One pass over `dir` in listing order: the entry count and the listing hash,
 * each entry handed to visit (may be NULL). Chunks are fetched without a
 * total, so the target backend resumes each call where the last stopped. */
static int walk(const char *dir, fs_dirent_t *chunk, uint32_t *total,
                uint32_t *hash, fsort_visit_t visit, void *ctx)
{
    uint32_t pos = 0, got, k;
    uint32_t h = FNV_OFF;

    for (;;) {
        int r;

        got = 0;
        r = fs_list_dir(dir, pos, chunk, FSORT_CHUNK, &got, 0);
        if (r != 0)
            return r;
        for (k = 0; k < got; k++) {
            h = hash_ent(h, &chunk[k]);
            if (visit != 0)
                visit(ctx, pos + k, &chunk[k]);
        }
        pos += got;
        if (got < FSORT_CHUNK)
            break;
    }
    *total = pos;
    *hash = h;
    return 0;
}

/* ---- sorting ----------------------------------------------------------- */

typedef struct {
    uint8_t *keys;
    uint32_t kl;
    uint32_t cap;
    uint32_t seen;
} keys_ctx_t;

#define IS_DIGIT(ch) ((ch) >= '0' && (ch) <= '9')

static void keys_visit(void *ctx, uint32_t pos, const fs_dirent_t *e)
{
    keys_ctx_t *c = (keys_ctx_t *)ctx;
    uint8_t *k;
    size_t n;
    int mark = 0;

    c->seen++;
    if (pos >= c->cap)
        return;                         /* folder grew mid-walk: caught later */
    k = c->keys + pos * c->kl;
    k[0] = e->is_dir ? 0u : 1u;         /* folders first */
    n = strlen(e->name);
    if (n > c->kl - 2u) {
        n = c->kl - 2u;
        /* A cut through a number would compare the digits left ("Track
         * 1000" as 100, before "Track 999"). Put ':' where the number starts
         * instead: no FAT/exFAT name holds it, and it sorts after every
         * digit and before letters, like a number bigger than any that fits
         * (two such numbers tie and keep the listing order). */
        if (IS_DIGIT(e->name[n])) {
            while (n > 0 && IS_DIGIT(e->name[n - 1]))
                n--;
            /* A number that starts right at the cut left no digit in the
             * key: nothing to mark (and no room for the ':'). */
            mark = n < c->kl - 2u;
        }
    }
    memcpy(k + 1, e->name, n);
    if (mark)
        k[1 + n++] = ':';
    k[1 + n] = '\0';
}

static int key_cmp(const uint8_t *keys, uint32_t kl, uint16_t a, uint16_t b)
{
    const uint8_t *ka = keys + (uint32_t)a * kl;
    const uint8_t *kb = keys + (uint32_t)b * kl;
    int c;

    if (ka[0] != kb[0])
        return ka[0] < kb[0] ? -1 : 1;
    c = mq_text_cmp((const char *)ka + 1, (const char *)kb + 1);
    if (c != 0)
        return c;
    return a < b ? -1 : a > b ? 1 : 0;  /* stable: listing order */
}

/* Shell sort over the order array (in place, no extra memory). */
static void sort_perm(uint16_t *perm, uint32_t n, const uint8_t *keys,
                      uint32_t kl)
{
    static const uint16_t gaps[] = { 701, 301, 132, 57, 23, 10, 4, 1 };
    unsigned g;

    for (g = 0; g < sizeof gaps / sizeof gaps[0]; g++) {
        uint32_t gap = gaps[g], i;

        for (i = gap; i < n; i++) {
            uint16_t v = perm[i];
            uint32_t j = i;

            while (j >= gap && key_cmp(keys, kl, perm[j - gap], v) > 0) {
                perm[j] = perm[j - gap];
                j -= gap;
            }
            perm[j] = v;
        }
    }
}

/* Sort `dir` (`total` entries) into m->perm; *hash = the listing hash seen
 * while reading the keys. 0, or < 0 (folder changed, too big, I/O). */
static int build(const char *dir, const fsort_mem_t *m, uint32_t total,
                 uint32_t *hash)
{
    keys_ctx_t c;
    uint32_t n, i;

    if (total > FSORT_MAX)
        return FS_ERR_UNSUPPORTED;
    c.kl = total ? m->rest_bytes / total : FSORT_KEY_MAX;
    if (c.kl > FSORT_KEY_MAX)
        c.kl = FSORT_KEY_MAX;
    if (c.kl < FSORT_KEY_MIN)
        return FS_ERR_UNSUPPORTED;
    c.keys = m->rest;
    c.cap = total;
    c.seen = 0;
    if (walk(dir, m->chunk, &n, hash, keys_visit, &c) != 0 || n != total)
        return FS_ERR_IO;
    for (i = 0; i < n; i++)
        m->perm[i] = (uint16_t)i;
    sort_perm(m->perm, n, c.keys, c.kl);
    return 0;
}

/* ---- SORT.IDX ---------------------------------------------------------- */

/* The header of slot `slot` into *h: 1 when it holds an order, else 0. */
static int slot_head(fs_file_t *f, uint32_t slot, fsort_hdr_t *h)
{
    long off = (long)(slot * FSORT_SLOT);

    return fs_file_size(f) == (long)FSORT_FILE && fs_seek(f, off) == off &&
           fs_read(f, h, sizeof *h) == (long)sizeof *h &&
           h->magic == FSORT_MAGIC && h->version == FSORT_VERSION &&
           h->count <= FSORT_MAX;
}

/* Read slot `slot` into *h and its order into perm. 0 when the slot holds
 * `dir`, else < 0. */
static int slot_load(uint32_t slot, const char *dir, fsort_hdr_t *h,
                     uint16_t *perm)
{
    fs_file_t *f = fs_open_read(FSORT_PATH);
    long off = (long)(slot * FSORT_SLOT);
    int ok = 0;

    if (f == 0)
        return FS_ERR_OPEN;
    if (slot_head(f, slot, h) && strncmp(h->path, dir, FSORT_PATH_CAP) == 0) {
        long want = (long)(h->count * 2u);

        ok = want == 0 ||
             (fs_seek(f, off + (long)FSORT_HDR) == off + (long)FSORT_HDR &&
              fs_read(f, perm, (unsigned long)want) == want);
    }
    fs_close(f);
    return ok ? 0 : FS_ERR_OPEN;
}

/* 1 after SORT.IDX could not be grown to its full size (a full card): not
 * tried again until the next start, sorting just isn't kept. Any other
 * failure (an I/O error, no free file handle) is tried again next time. */
static uint8_t s_no_room;

/* SORT.IDX with its full size. Created (or repaired) by appending zeros from
 * `buf`. 0, or < 0 when the volume cannot be written. */
static int file_ready(uint8_t *buf, uint32_t cap)
{
    unsigned long size = 0;
    uint32_t done;

    if (fs_size_file(FSORT_PATH, &size) == FS_OK && size == FSORT_FILE)
        return 0;
    if (s_no_room)
        return FS_ERR_IO;
    if (fs_ensure_file(FSORT_PATH, 0u, 0) != FS_OK ||
        fs_truncate(FSORT_PATH) != FS_OK)
        return FS_ERR_IO;
    memset(buf, 0, cap);
    for (done = 0; done < FSORT_FILE; ) {
        uint32_t k = FSORT_FILE - done < cap ? FSORT_FILE - done : cap;

        if (fs_append(FSORT_PATH, buf, k) != FS_OK) {
            (void)fs_truncate(FSORT_PATH);  /* give the space back */
            s_no_room = 1;
            return FS_ERR_IO;
        }
        done += k;
    }
    return 0;
}

/* Which slot of the pair from `slot` to write `dir` to: the one that holds
 * it already, else an empty one, else the one stored longer ago. *seq = the
 * store number for the new header. */
static uint32_t slot_pick(uint32_t slot, const char *dir, uint32_t *seq)
{
    fs_file_t *f = fs_open_read(FSORT_PATH);
    fsort_hdr_t h;
    uint32_t w, pick = slot, rank, best = 0xFFFFFFFFu;

    *seq = 1;
    for (w = slot; w < slot + 2u; w++) {
        if (f == 0 || !slot_head(f, w, &h)) {
            rank = 0;                   /* empty: best choice */
        } else {
            if (h.seq >= *seq)
                *seq = h.seq + 1u;
            if (strncmp(h.path, dir, FSORT_PATH_CAP) == 0) {
                pick = w;
                best = 0;               /* its own slot: always this one */
                continue;
            }
            rank = h.seq + 1u;
        }
        if (rank < best) {
            best = rank;
            pick = w;
        }
    }
    if (f != 0)
        fs_close(f);
    return pick;
}

/* Store the order of `dir`. Best effort: a card that cannot be written still
 * shows the folder sorted, it is only sorted again on the next page. */
static void slot_store(uint32_t slot, const char *dir, const fsort_mem_t *m,
                       uint32_t count, uint32_t hash)
{
    fsort_hdr_t h;
    uint32_t off, seq;
    uint32_t zero = 0;

    if (strlen(dir) >= FSORT_PATH_CAP ||
        file_ready(m->rest, m->rest_bytes) != 0)
        return;
    off = slot_pick(slot, dir, &seq) * FSORT_SLOT;
    if (fs_patch(FSORT_PATH, off, &zero, sizeof zero) != FS_OK)
        return;
    if (count > 0 && fs_patch(FSORT_PATH, off + FSORT_HDR, m->perm,
                              count * 2u) != FS_OK)
        return;
    memset(&h, 0, sizeof h);
    h.magic = FSORT_MAGIC;
    h.version = FSORT_VERSION;
    h.count = count;
    h.hash = hash;
    h.seq = seq;
    strncpy(h.path, dir, FSORT_PATH_CAP - 1u);
    (void)fs_patch(FSORT_PATH, off, &h, sizeof h);
}

/* ---- public ------------------------------------------------------------ */

/* Order of `dir` into m->perm, *n entries. `total`/`hash` are the folder's
 * listing as just walked (have = 1), or unknown (have = 0). */
static int order_core(const char *dir, const fsort_mem_t *m, int have,
                      uint32_t total, uint32_t hash, uint32_t *n)
{
    fsort_hdr_t h;
    uint32_t slot = slot_of(dir), built_hash;

    if (!have && walk(dir, m->chunk, &total, &hash, 0, 0) != 0)
        return FS_ERR_IO;
    if (total > FSORT_MAX)
        return FS_ERR_UNSUPPORTED;
    if ((slot_load(slot, dir, &h, m->perm) == 0 ||
         slot_load(slot + 1u, dir, &h, m->perm) == 0) &&
        h.count == total && h.hash == hash) {
        *n = total;
        return 0;
    }
    if (build(dir, m, total, &built_hash) != 0 || built_hash != hash)
        return FS_ERR_IO;               /* changed while we read it */
    slot_store(slot, dir, m, total, hash);
    *n = total;
    return 0;
}

int fsort_order(const char *dir, void *work, uint32_t bytes, uint32_t *n)
{
    fsort_mem_t m;

    if (dir == 0 || n == 0 || is_volume_list(dir) ||
        mem_split(work, bytes, &m) != 0)
        return FS_ERR_ARG;
    return order_core(dir, &m, 0, 0, 0, n);
}

typedef struct {
    const uint16_t *want;               /* listing positions of the page */
    uint32_t n;
    fs_dirent_t *out;
    uint32_t found;
} page_ctx_t;

static void page_visit(void *ctx, uint32_t pos, const fs_dirent_t *e)
{
    page_ctx_t *c = (page_ctx_t *)ctx;
    uint32_t k;

    for (k = 0; k < c->n; k++)
        if (c->want[k] == pos) {
            c->out[k] = *e;
            c->found++;
            return;
        }
}

int fsort_page(const char *dir, uint32_t start, fs_dirent_t *out,
               uint16_t *raw, uint32_t max, uint32_t *out_count,
               uint32_t *out_total, void *work, uint32_t bytes)
{
    fsort_mem_t m;
    fsort_hdr_t h;
    page_ctx_t c;
    uint32_t total = 0, hash = 0, n = 0, k, again, again_hash;
    int ok = 0;

    if (dir == 0 || out == 0 || is_volume_list(dir) ||
        mem_split(work, bytes, &m) != 0)
        return FS_ERR_ARG;

    /* One walk when the stored order still fits: it gives the total and the
     * hash, and picks up the page's entries on the way. */
    c.out = out;
    c.want = m.perm + (start < FSORT_MAX ? start : 0u);
    c.found = 0;
    c.n = 0;
    memset(&h, 0, sizeof h);
    if ((slot_load(slot_of(dir), dir, &h, m.perm) == 0 ||
         slot_load(slot_of(dir) + 1u, dir, &h, m.perm) == 0) &&
        start < h.count)
        c.n = h.count - start < max ? h.count - start : max;
    if (walk(dir, m.chunk, &total, &hash, c.n ? page_visit : 0, &c) != 0)
        return FS_ERR_IO;
    if (c.n && h.count == total && h.hash == hash && c.found == c.n) {
        ok = 1;
    } else if (order_core(dir, &m, 1, total, hash, &n) == 0 && n == total) {
        c.n = start < n ? (n - start < max ? n - start : max) : 0u;
        c.found = 0;
        ok = c.n == 0 ||
             (walk(dir, m.chunk, &again, &again_hash, page_visit, &c) == 0 &&
              again == total && again_hash == hash && c.found == c.n);
    }
    if (!ok)
        return FS_ERR_IO;
    if (raw != 0)
        for (k = 0; k < c.n; k++)
            raw[k] = c.want[k];
    if (out_count != 0)
        *out_count = c.n;
    if (out_total != 0)
        *out_total = total;
    return 1;
}
