/*
 * media_scan.c — the scan behind the media index (BRNOMT-74).
 *
 * Walks the mounted volumes page by page (fs_list_dir), takes audio files by
 * extension, reads the container tags through the player's tag reader (which
 * handles the container detection and bounds the work to the header region)
 * and feeds one fixed record per file to media_db. The title falls back to the
 * filename, so a library without tags still browses.
 *
 * `media_scan_update()` adds the incremental path: the current index is read
 * once into a small open-addressing table (16-bit path fingerprint -> record
 * index) carved out of the same scratch region, and the walk copies an
 * unchanged record (same path, size and mtime) straight through instead of
 * opening the file. New and changed files still go through the tag reader, so
 * the result is identical to a full scan. Above the size that fits the table
 * the update falls back to the full path.
 *
 * The scan is deliberately frame-based and **iterative**, not recursive: an
 * explicit traversal stack lives in the shared scratch region (no .bss, no
 * per-level AP stack frame), the depth is capped at 8, paths that would not fit
 * the record are skipped (a truncated path is useless as a key), and the
 * progress callback gets a chance to abort between files. An aborted or failed
 * scan commits nothing: media_db targets the slot that is not current, so the
 * previous index survives.
 */
#include <stdio.h>
#include <string.h>

#include "fs.h"
#include "media_db.h"
#include "media_scan.h"
#include "scratch.h"
#include "log.h"

#include "../player/codec.h"
#include "../player/tags.h"
#ifdef BOARD_AP30
#include "art_png.h"
#include "../startup/apx.h"
#endif

/* Depth cap (levels below a volume root) and the explicit traversal stack. */
#define SCAN_DEPTH_MAX 8
#define SCAN_FRAMES    (SCAN_DEPTH_MAX + 1u)

typedef struct {
    uint32_t index;                    /* next entry to list at this level  */
    char     rel[MEDIA_PATH_MAX];      /* volume-relative dir ("SD/A/B")    */
} scan_frame_t;

/* Carved out of the shared scratch region together with media_db's staging
 * buffer: [stack | staging]. One bounded buffer instead of one AP stack frame
 * per nested directory (BRNOMT-92). */
#define SCAN_STACK_BYTES ((uint32_t)(sizeof(scan_frame_t) * SCAN_FRAMES))

static media_scan_progress_t s_progress;
static uint32_t s_files;
static uint32_t s_skipped_long;    /* paths too long for a record (BRNOMT-92) */
static int      s_aborted;

/* ---- incremental-update lookup table -----------------------------------
 * Open addressing with linear probing. A slot is empty when its fingerprint
 * is 0 (path_key() forces bit 0), so a full table is impossible by design:
 * the table is sized to at least 1.25x the record count. 16-bit indexes cap
 * the incremental path at 65534 records; larger libraries use the full scan.
 */
static uint16_t *s_hash;
static uint16_t *s_hrec;
static uint32_t  s_hmask;
static int       s_incremental;

static uint16_t path_key(const char *s)
{
    uint32_t h = 2166136261u;          /* FNV-1a */

    while (*s != '\0') {
        h ^= (uint8_t)*s++;
        h *= 16777619u;
    }
    h ^= h >> 16;
    return (uint16_t)(h | 1u);
}

static void htab_insert(uint16_t key, uint16_t rec)
{
    uint32_t i = key & s_hmask;

    while (s_hash[i] != 0)
        i = (i + 1u) & s_hmask;
    s_hash[i] = key;
    s_hrec[i] = rec;
}

/* Find the current-index record for `path`. Returns 0 when it is new. A
 * fingerprint collision is resolved by comparing the real path, so the
 * result is exact. */
static int htab_find(const char *path, media_rec_t *out)
{
    uint16_t key = path_key(path);
    uint32_t i = key & s_hmask;

    while (s_hash[i] != 0) {
        if (s_hash[i] == key && media_db_get(s_hrec[i], out) == FS_OK &&
            strcmp(out->path, path) == 0)
            return 1;
        i = (i + 1u) & s_hmask;
    }
    return 0;
}

static int is_audio(const char *name);

int media_scan_is_audio(const char *name)
{
    return is_audio(name);
}

static int is_audio(const char *name)
{
    static const char *const k_ext[] = { ".mp3", ".flac", ".wav", ".dsf", ".dff", ".aiff", ".aif",
                                         ".m4a", ".ogg", ".oga", ".opus" };
    size_t n = strlen(name), k;

    for (k = 0; k < sizeof k_ext / sizeof k_ext[0]; k++) {
        size_t m = strlen(k_ext[k]), i;
        char a;

        if (n <= m)
            continue;
        for (i = 0; i < m; i++) {
            a = name[n - m + i];
            if (a >= 'A' && a <= 'Z')
                a = (char)(a + 32);
            if (a != k_ext[k][i])
                break;
        }
        if (i == m)
            return 1;
    }
    return 0;
}

/* Bounded copy: truncation is intended here (a browse index has small
 * fields), spelled so the compiler does not mistake it for a bug. */
static void copy_field(char *dst, size_t cap, const char *src)
{
    size_t n = 0;

    while (n + 1u < cap && src[n] != '\0')
        n++;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void base_name(const char *path, char *out, size_t cap)
{
    const char *p = path, *b = path;

    while (*p != '\0') {
        if (*p == '/')
            b = p + 1;
        p++;
    }
    copy_field(out, cap, b);
}

/* Filename without its extension: the title fallback reads better as
 * "01 Something" than "01 Something.flac". */
static void base_title(const char *name, char *out, size_t cap)
{
    size_t n = strlen(name), i;

    for (i = n; i > 0; i--)
        if (name[i - 1u] == '.') {
            n = i - 1u;
            break;
        }
    if (n >= cap)
        n = cap - 1u;
    memcpy(out, name, n);
    out[n] = '\0';
}

/* Join `dir` + "/" + `name` into `out` (cap): the length, or -1 when it does
 * not fit. Deliberately NOT snprintf: the freestanding vsnprintf returns the
 * TRUNCATED length, not the would-be one, so the idiomatic `snprintf(...) >=
 * sizeof` overflow check silently passes and over-long paths got indexed
 * truncated — the blank / cut-off All Songs entries and the files lost inside
 * long directories (BRNOMT-92, measured on device). */
static int rel_join(char *out, size_t cap, const char *dir, const char *name)
{
    size_t a = strlen(dir), b = strlen(name);

    if (a + 1u + b + 1u > cap)
        return -1;
    memcpy(out, dir, a);
    out[a] = '/';
    memcpy(out + a + 1u, name, b);
    out[a + 1u + b] = '\0';
    return (int)(a + 1u + b);
}

/* out = "/" + rel, the device path the fs.h calls take. -1 when it does not
 * fit (same reason as rel_join). */
static int dev_path(char *out, size_t cap, const char *rel)
{
    size_t n = strlen(rel);

    if (n + 2u > cap)
        return -1;
    out[0] = '/';
    memcpy(out + 1, rel, n + 1);
    return (int)(n + 1u);
}

/* Category value normalisation (the user's rule): a field that cannot be shown
 * as-is -- empty, spaces only, or carrying control characters -- becomes
 * "Undefined". The views group on that string, so there is no blank row and no
 * garbage, and the sort can put it first. */
static void norm_field(char *dst, size_t cap, const char *src)
{
    size_t i = 0, n = 0;

    if (src != 0) {
        while (src[i] == ' ' || src[i] == '\t')
            i++;
        while (src[i] != '\0' && n + 1u < cap) {
            unsigned char c = (unsigned char)src[i++];

            if (c < 0x20u)
                break;
            dst[n++] = (char)c;
        }
        while (n > 0 && (dst[n - 1u] == ' ' || dst[n - 1u] == '\t'))
            n--;
    }
    if (n == 0u) {
        copy_field(dst, cap, "Undefined");
        return;
    }
    dst[n] = '\0';
}

static int add_file(const char *rel, uint32_t size, uint32_t mtime)
{
    media_rec_t r;
    codec_meta_t meta;
    char full[MEDIA_PATH_MAX + 2];
    char base[40];

    if (dev_path(full, sizeof full, rel) < 0)
        return FS_OK;                  /* cannot key it: skip (unreachable) */
    memset(&meta, 0, sizeof meta);
    (void)tags_read_file(full, &meta, 0);  /* 0 = no tags: filename fallback */
#ifdef BOARD_AP30
    if (apx_ok())
        art_png_index(full);               /* PNG cover -> ARTCACHE (Core B) */
#endif

    memset(&r, 0, sizeof r);
    copy_field(r.path, sizeof r.path, rel);
    base_name(rel, base, sizeof base);
    if (meta.title[0] == '\0')
        base_title(base, base, sizeof base);
    copy_field(r.title, sizeof r.title, meta.title[0] ? meta.title : base);
    norm_field(r.artist, sizeof r.artist, meta.artist);
    norm_field(r.album, sizeof r.album, meta.album);
    norm_field(r.album_artist, sizeof r.album_artist, meta.album_artist);
    norm_field(r.composer, sizeof r.composer, meta.composer);
    norm_field(r.genre, sizeof r.genre, meta.genre);
    norm_field(r.label, sizeof r.label, meta.label);
    /* Album order is disc, then track: the disc rides in the thousands
     * (media_db.h), so a two-disc album sorts 1-1, 1-2, ... 2-1, not 1-1, 2-1. */
    r.track_no = (uint16_t)((meta.track > 0 && meta.track < 1000 ? meta.track : 0) +
                            (meta.disc > 0 && meta.disc < 65 ? meta.disc * 1000 : 0));
    r.year = (uint16_t)(meta.year >= 1000 && meta.year <= 9999 ? meta.year : 0);
    r.size = size;
    r.mtime = mtime;
    return media_db_add(&r);
}

#ifdef BOARD_AP30
#include "fs_target.h"
extern int sd_last_err;
extern uint32_t sd_last_lba;
extern char sd_last_op;

/* Diagnostics for "the walk found far fewer files than the card holds": one
 * line when a root (or root-level folder) listing ends for any reason other
 * than its end marker, and always for the volume root. Bounded to 6 lines a
 * scan so the small log ring cannot overflow. */
static uint32_t s_d1_files;
static uint8_t s_diag_n;

static void diag_end(const scan_frame_t *fr, int sp, int rc)
{
    if (sp > 2 || s_diag_n >= 6u)
        return;
    if (sp == 2 && rc == FS_OK && fs_target_dir_end == 'Z')
        return;
    s_diag_n++;
    log_printf("idx: %.24s ent %lu files %lu end %c rc %d fat %lx",
               fr->rel, (unsigned long)fr->index,
               (unsigned long)(sp == 2 ? s_files - s_d1_files : s_files),
               fs_target_dir_end ? fs_target_dir_end : '-', rc,
               (unsigned long)fs_target_fat_raw);
}

static void diag_fail(const char *what, int r)
{
    uint32_t nclus = 0, spc = 0, nfats = 0, root = 0;

    (void)fs_target_info(1, &nclus, &spc, &nfats, &root);
    log_printf("idx: %s rc %d fs %d sd %d %c lba %lu files %lu",
               what, r, fs_target_err, sd_last_err, sd_last_op ? sd_last_op : '-',
               (unsigned long)sd_last_lba, (unsigned long)s_files);
    log_printf("idx: vol clus %lu spc %lu fats %lu root %lu",
               (unsigned long)nclus, (unsigned long)spc, (unsigned long)nfats,
               (unsigned long)root);
}
#else
#define diag_end(fr, sp, rc) ((void)0)
#define diag_fail(what, r)   ((void)0)
#endif

/* Iterative, depth-first walk of one volume. `stack` is the caller's frame
 * array (SCAN_FRAMES deep); `root_rel` is the volume name ("Internal", "SD").
 * The device path is "/" + rel, so a frame only stores the relative path.
 * One reused fs_dirent_t, one bounded buffer, no recursion -> the walk costs
 * a constant amount of the AP stack regardless of how deep the tree is. */
static int walk_volume(const char *root_rel, scan_frame_t *stack)
{
    fs_dirent_t e;
    int sp = 1;

    copy_field(stack[0].rel, sizeof stack[0].rel, root_rel);
    stack[0].index = 0;

    while (sp > 0) {
        scan_frame_t *fr = &stack[sp - 1];
        char dev[MEDIA_PATH_MAX + 2u];
        char sub_rel[MEDIA_PATH_MAX];
        uint32_t count = 1;

        if (dev_path(dev, sizeof dev, fr->rel) < 0) {
            sp--;                          /* cannot address it: skip */
            continue;
        }
        /* no total: fs_target then resumes the folder instead of re-reading
         * it from the start for every entry (O(n) not O(n^2)) */
#ifdef BOARD_AP30
        fs_target_dir_end = 0;
#endif
        {
            int lr = fs_list_dir(dev, fr->index, &e, 1u, &count, NULL);

            if (lr != FS_OK || count == 0) {
                diag_end(fr, sp, lr);
                sp--;                      /* directory exhausted */
                continue;
            }
        }
        fr->index++;                       /* consume this entry */

        /* Hidden entries: macOS "._name.mp3" resource forks (not audio),
         * .Trashes, .Spotlight-V100, our own .rechord. */
        if (e.name[0] == '.')
            continue;

        if (rel_join(sub_rel, sizeof sub_rel, fr->rel, e.name) < 0) {
            s_skipped_long++;              /* too long to be a usable key */
            continue;
        }

        if (e.is_dir) {
            if ((uint32_t)sp >= SCAN_FRAMES)
                continue;                  /* depth cap: ignore deeper dirs */
            copy_field(stack[sp].rel, sizeof stack[sp].rel, sub_rel);
            stack[sp].index = 0;
            sp++;
#ifdef BOARD_AP30
            if (sp == 2)
                s_d1_files = s_files;
#endif
        } else if (is_audio(e.name)) {
            int rr;

            if (s_incremental) {
                media_rec_t old;

                if (htab_find(sub_rel, &old) &&
                    old.size == e.size && old.mtime == e.mtime)
                    rr = media_db_add(&old);      /* unchanged: no file read */
                else
                    rr = add_file(sub_rel, e.size, e.mtime);
            } else {
                rr = add_file(sub_rel, e.size, e.mtime);
            }
            if (rr != FS_OK)
                return FS_ERR_IO;
            s_files++;
            if (s_progress != 0 && (s_files & 7u) == 0u &&
                s_progress(s_files, e.name)) {
                s_aborted = 1;
                return MEDIA_SCAN_ABORTED;
            }
        }
    }
    return FS_OK;
}

static int scan_run(media_scan_progress_t progress, int want_incremental)
{
    uint8_t      *region;
    scan_frame_t *stack;
    uint8_t      *dbuf;
    uint32_t      dbuf_bytes;
    uint32_t      table_bytes = 0;
    int           opened = 0;      /* this call opened the read handle */
    int r;

#ifdef BOARD_AP30
    s_diag_n = 0;
#endif
    s_progress = progress;
    s_files = 0;
    s_skipped_long = 0;
    s_aborted = 0;
    s_incremental = 0;
    s_hash = 0;
    s_hrec = 0;
    s_hmask = 0;

    /* One claim of the shared region: [traversal stack | lookup table |
     * record staging]. The stack lives here (not in .bss) so the walk costs
     * no static RAM. */
    region = (uint8_t *)scratch_claim(SCRATCH_OWNER_INDEX);
    if (region == 0) {
        log_printf("index: scratch busy (owner %u)", scratch_owner());
        return FS_ERR_IO;
    }
    stack = (scan_frame_t *)region;

    /* Incremental update: index the CURRENT index in the space the staging
     * buffer will give up. The read handle is reopened here (and closed again
     * if it was not already open) so stale handles cannot seed the table. */
    if (want_incremental) {
        int was_open = media_db_is_open();
        int have = (media_db_open() == FS_OK);

        /* Re-open unconditionally: a handle left over from before a rebuild
         * can still point at the previous slot, and the table must describe
         * the CURRENT index. Close it only if this call opened it. */
        opened = have && !was_open;
        if (have) {
            uint32_t old_count = media_db_count();

            if (old_count > 0u && old_count < 0xFFFEu) {
                uint32_t need = old_count + (old_count >> 2);
                uint32_t entries = 16u;
                uint32_t i;

                while (entries < need)
                    entries <<= 1u;
                table_bytes = entries * 4u;
                if (table_bytes + MEDIA_REC_BYTES <=
                    SCRATCH_BYTES - SCAN_STACK_BYTES) {
                    s_hash = (uint16_t *)(region + SCAN_STACK_BYTES);
                    s_hrec = s_hash + entries;
                    s_hmask = entries - 1u;
                    memset(s_hash, 0, table_bytes);
                    for (i = 0; i < old_count; i++) {
                        media_rec_t rr;

                        if (media_db_get(i, &rr) != FS_OK) {
                            table_bytes = 0;
                            break;
                        }
                        htab_insert(path_key(rr.path), (uint16_t)i);
                    }
                    s_incremental = (table_bytes != 0u);
                } else {
                    /* The lookup table does not fit the scratch region (a
                     * library of ~4900+ tracks): no incremental mode. Without
                     * this reset the staging buffer below started table_bytes
                     * into the region with an underflowed size, so the
                     * records were written past it over other statics (field
                     * report: every auto-update after USB failed and the
                     * v1.1.0 index crashes). */
                    table_bytes = 0;
                }
            }
        }
        if (!s_incremental && opened) {
            media_db_close();
            opened = 0;
        }
    }

    dbuf = region + SCAN_STACK_BYTES + table_bytes;
    dbuf_bytes = SCRATCH_BYTES - SCAN_STACK_BYTES - table_bytes;

    r = media_db_begin(dbuf, dbuf_bytes);
    log_printf("index: begin rc %d (%s)", r,
               s_incremental ? "update" : "full");
    if (r != FS_OK) {
        if (opened)
            media_db_close();
        scratch_release(SCRATCH_OWNER_INDEX);
        return r;
    }
#ifdef BOARD_AP30
    /* AP30: "Internal" is an alias of the SD volume; walking both indexed
     * every song twice. "Hidden files" only applies to the file lists: the
     * walk sees hidden-attribute folders too, but not the two Windows system
     * folders (2, see fs.h; it skips dot names itself). */
    {
        int hide = fs_set_hide_dot(2);

        r = walk_volume("SD", stack);
        (void)fs_set_hide_dot(hide);
    }
#else
    r = walk_volume("Internal", stack);
    if (r == FS_OK)
        r = walk_volume("SD", stack);
#endif
    if (opened)
        media_db_close();
    log_printf("index: %s rc %d, %lu files, %lu too long",
               s_incremental ? "update" : "scan", r,
               (unsigned long)s_files, (unsigned long)s_skipped_long);
    if (r != FS_OK) {
        diag_fail("walk", r);
        media_db_abort();
        scratch_release(SCRATCH_OWNER_INDEX);
        return r;
    }
    r = media_db_end();
    scratch_release(SCRATCH_OWNER_INDEX);
    log_printf("index: end rc %d", (int)r);
    if (r != FS_OK)
        diag_fail("end", r);
    return r;
}

int media_scan_build(media_scan_progress_t progress)
{
    return scan_run(progress, 0);
}

int media_scan_update(media_scan_progress_t progress)
{
    return scan_run(progress, 1);
}
