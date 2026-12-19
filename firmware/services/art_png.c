/*
 * art_png.c -- PNG album covers: the thumbnail cache, the core A decode
 * (png_a.ovl, art_png_a.c) and the Core B decode (see art_png.h). Lives in
 * aerogel.apx.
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
#include "../player/player.h"
#include "../startup/apx.h"

#define CACHE      ART_PNG_CACHE
#define SLOTS      128u
#define PX_BYTES   ((uint32_t)ART_EMBED_SIDE * ART_EMBED_SIDE * 2u)   /* 25088 */
#define SLOT_BYTES 25600u                                            /* 50 sectors */
#define MAGIC      ART_PNG_MAGIC

static int s_pending;                   /* a cover waits for playback to stop */
static int s_stale;                     /* the index overwrote the thumbnail */

/* png_a.ovl: linked at _ovl_png_start (firmware_ap30.ld); build.sh patches
 * the file's CRC in here. */
extern uint8_t _ovl_png_start[], _ovl_png_load_end[], _ovl_png_end[];
__attribute__((used)) const volatile uint32_t pnga_expect_crc = 0u;
static int s_ovl;                       /* png_a.ovl: 1 loaded, -1 missing  */
static int s_idle;                      /* the player is stopped or paused  */
static int s_in_index;                  /* art_png_index() is asking        */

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

/* 1 = `key` cached (pixels read into dst when dst != NULL), 0 = not cached
 * (*slot = where to store it), -1 = no cache file. */
static int probe(uint32_t key, uint32_t *slot, uint16_t *dst)
{
    fs_file_t *f = fs_open_read(CACHE);
    uint32_t hdr[2], s0 = key % SLOTS, i;
    int found = 0, empty = -1;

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

/* Decode `key` on core A, a slice per art_png_reload(). 0 = decoding (or
 * already), else Core B's turn. */
static int core_a(const char *path, uint32_t off, uint32_t key)
{
    uint32_t slot;

    /* One try per boot: a missing or foreign file (Core B decodes then)
     * is not re-read, and logged, for every cover and indexed file. */
    if (s_ovl == 0) {
        s_ovl = -1;
        if (apx_image_load(PNGA_OVL_PATH, _ovl_png_start,
                           (uint32_t)(_ovl_png_load_end - _ovl_png_start),
                           PNGA_OVL_MAGIC, pnga_expect_crc) == 0) {
            /* Its state is NOLOAD and nobody else clears it: pnga_run() may
             * run before the first pnga_start() (no ARTCACHE yet while
             * playing). */
            memset(_ovl_png_load_end, 0,
                   (size_t)(_ovl_png_end - _ovl_png_load_end));
            s_ovl = 1;
        }
    }
    /* Making the 3 MB cache file takes seconds of card writes: only while
     * nothing plays (else the cover waits for Core B, which makes it). */
    if (s_ovl < 0 || (s_idle && fs_ensure_file(CACHE, SLOTS * SLOT_BYTES, 0) != FS_OK) ||
        probe(key, &slot, 0) != 0)
        return -1;
    return pnga_start(path, off, key, slot * SLOT_BYTES);
}

int art_png_get(const char *path, uint32_t off, uint32_t len, uint16_t *dst)
{
    uint32_t key = key_of(path, len), slot, hdr[2];
    int rc, stopped;

    if (probe(key, &slot, dst) == 1)
        return 0;
    /* Index update while stopped: it waits for the cover anyway, Core B is
     * free and decodes ~1.65x faster; core A only if Core B cannot. Playing
     * or paused, or a cover on screen: core A, in slices, so the stream keeps
     * going (or stays open) and the keys answer. */
    stopped = s_in_index && player_get_state() == PLAYER_STOPPED;
    if (!stopped && core_a(path, off, key) == 0)
        return -1;                      /* art_png_reload() tells when */
    rc = ipc_b_art_png(path, off, len, dst);
    if (rc == -2) {
        s_pending = 1;                  /* decode once playback stops */
        return -1;
    }
    if (rc != 0) {
        if (stopped)
            (void)core_a(path, off, key);
        return -1;
    }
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
    /* Finish a core A decode still running (a cover on screen) first: its
     * slot header is cleared until it ends, so probe() would hand that slot
     * to a Core B decode below, and the core A decode would then finish its
     * bands over it under its own key. */
    while (s_ovl > 0 && pnga_run(50u) == PNGA_MORE)
        ;
    s_in_index = 1;
    (void)art_png_get(path, off, len, art_embed_buf());
    s_in_index = 0;
    while (s_ovl > 0 && pnga_run(50u) == PNGA_MORE)
        ;                               /* the index waits for it */
}

int art_png_reload(int idle)
{
    s_idle = idle;
    if (s_ovl > 0 && pnga_run(8u) == 1)
        s_stale = 1;                    /* a core A decode is cached now */
    if (s_stale || (s_pending && idle)) {
        s_stale = 0;
        s_pending = 0;
        return 1;
    }
    return 0;
}
