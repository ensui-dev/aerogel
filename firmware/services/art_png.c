/*
 * art_png.c -- PNG album covers: the thumbnail cache and the Core B decode
 * (see art_png.h). Lives in aerogel.apx.
 *
 * /.rechord/ARTCACHE is one preallocated file of SLOTS slots; a slot is the
 * 112x112 RGB565 thumbnail followed by a header { MAGIC, key }. The key
 * hashes the folder and the PNG's byte length, so every track of an album
 * that carries the same cover shares one slot. A key lives in slot key %
 * SLOTS or the next one (two-way probe); a full pair overwrites. Writes are
 * header cleared, pixels, header set: an interrupted write leaves an empty
 * slot, never a wrong cover.
 */
#include <string.h>

#include "art_png.h"
#include "art_embed.h"
#include "fs.h"
#include "rechord_files.h"
#include "../player/ipc_b.h"

#define CACHE      RECHORD_DIR "/ARTCACHE"
#define SLOTS      128u
#define PX_BYTES   ((uint32_t)ART_EMBED_SIDE * ART_EMBED_SIDE * 2u)   /* 25088 */
#define SLOT_BYTES 25600u                                            /* 50 sectors */
#define MAGIC      0x31475041u                                       /* "APG1" */

static int s_pending;                   /* a cover waits for playback to stop */
static int s_stale;                     /* the index overwrote the thumbnail */

static uint32_t dir_hash(const char *path)
{
    uint32_t h = 2166136261u;
    size_t d = strlen(path), i;

    while (d > 0 && path[d - 1] != '/')
        d--;
    for (i = 0; i < d; i++) {
        h ^= (uint8_t)path[i];
        h *= 16777619u;
    }
    return h;
}

static uint32_t key_of(const char *path, uint32_t len)
{
    uint32_t h = (dir_hash(path) ^ len) * 16777619u;

    return h != 0u ? h : 1u;
}

/* A cache shorter than SLOTS x SLOT_BYTES (made on an exFAT card by a build
 * that created files empty: every patch into it is refused and no cover is
 * ever cached) is grown to its size with zeros, once per boot at most, from
 * `buf` (PX_BYTES that the caller overwrites anyway). The appends stay in
 * the clusters it already owns; a power cut leaves a shorter cache that the
 * next boot grows on. */
static void cache_grow(uint16_t *buf)
{
    static unsigned char tried;
    unsigned long n;

    if (tried || fs_size_file(CACHE, &n) != FS_OK)
        return;                         /* none yet: it is made whole */
    tried = 1;
    if (n >= SLOTS * SLOT_BYTES)
        return;
    memset(buf, 0, PX_BYTES);
    while (n < SLOTS * SLOT_BYTES) {
        uint32_t k = SLOTS * SLOT_BYTES - (uint32_t)n;

        if (k > PX_BYTES)
            k = PX_BYTES;
        if (fs_append(CACHE, buf, k) != FS_OK)
            return;
        n += k;
    }
}

/* 1 = `key` cached (pixels read into dst when dst != NULL), 0 = not cached
 * (*slot = where to store it), -1 = no cache file. */
static int probe(uint32_t key, uint32_t *slot, uint16_t *dst)
{
    fs_file_t *f;
    uint32_t hdr[2], s0 = key % SLOTS, i;
    int found = 0, empty = -1;

    if (dst != 0)
        cache_grow(dst);
    f = fs_open_read(CACHE);
    if (f == 0)
        return -1;
    *slot = (s0 + ((key >> 16) & 1u)) % SLOTS;    /* both full: overwrite */
    for (i = 0; i < 2u; i++) {
        uint32_t s = (s0 + i) % SLOTS;
        long at = (long)(s * SLOT_BYTES + PX_BYTES);

        if (fs_seek(f, at) != at || fs_read(f, hdr, 8) != 8)
            break;
        if (hdr[0] == MAGIC && hdr[1] == key) {
            *slot = s;
            found = 1;
            break;
        }
        if (hdr[0] != MAGIC && empty < 0)
            empty = (int)s;
    }
    if (!found && empty >= 0)
        *slot = (uint32_t)empty;
    if (found && dst != 0) {
        long at = (long)(*slot * SLOT_BYTES);

        found = fs_seek(f, at) == at &&
                fs_read(f, dst, PX_BYTES) == (long)PX_BYTES;
    }
    fs_close(f);
    return found;
}

int art_png_get(const char *path, uint32_t off, uint32_t len, uint16_t *dst)
{
    uint32_t key = key_of(path, len), slot, hdr[2];
    int rc;

    if (probe(key, &slot, dst) == 1)
        return 0;
    rc = ipc_b_art_png(path, off, len, dst);
    if (rc == -2) {
        s_pending = 1;                  /* decode once playback stops */
        return -1;
    }
    if (rc != 0)
        return -1;
    if (fs_ensure_file(CACHE, SLOTS * SLOT_BYTES, 0) == FS_OK &&
        probe(key, &slot, 0) == 0) {
        hdr[0] = 0;
        hdr[1] = key;
        if (fs_patch(CACHE, slot * SLOT_BYTES + PX_BYTES, hdr, 8) == FS_OK &&
            fs_patch(CACHE, slot * SLOT_BYTES, dst, PX_BYTES) == FS_OK) {
            hdr[0] = MAGIC;
            (void)fs_patch(CACHE, slot * SLOT_BYTES + PX_BYTES, hdr, 8);
        }
    }
    return 0;
}

void art_png_index(const char *path)
{
    uint32_t off, len, slot;

    /* Every new file: folders mix albums (singles, compilations). A cover
     * that is already cached (the rest of an album) costs one header read. */
    if (art_embed_locate(path, &off, &len) != ART_PIC_PNG ||
        probe(key_of(path, len), &slot, 0) == 1)
        return;
    s_stale = 1;                        /* the thumbnail buffer is reused */
    (void)art_png_get(path, off, len, art_embed_buf());
}

int art_png_reload(int idle)
{
    if (s_stale || (s_pending && idle)) {
        s_stale = 0;
        s_pending = 0;
        return 1;
    }
    return 0;
}
