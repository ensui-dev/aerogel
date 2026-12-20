/*
 * fs_target.h -- volumes behind the target fs backend (fs_target.c).
 * Paths are "/<volume>/dir/file"; "/" lists the mounted volumes.
 */
#ifndef RECHORD_SERVICES_FS_TARGET_H
#define RECHORD_SERVICES_FS_TARGET_H

#include <stdint.h>

#define FS_VOLUMES 2

/* Block reader: absolute device sectors, 4-byte aligned buffer, 0 = ok. */
typedef int (*fs_block_read_t)(uint32_t lba, uint32_t count, void *buf);

/* Mounts FAT16 / FAT32 / exFAT found at `base` (superfloppy or MBR
 * partition 0) as volume `idx` named `name`. 0, or FS_ERR_* (unsupported
 * file system, I/O). */
int fs_target_mount(int idx, const char *name, fs_block_read_t rd, uint32_t base);
void fs_target_unmount(int idx);

/* ---- opening a file again without its path ----------------------------
 * Where an open file lives, so it can be opened again later without walking
 * its path: a cover decoded in slices opens its file once per slice, and on
 * a real card each directory sector of the walk is a single-sector read of
 * about 0.8 ms, more than a slice for a file deep in a big folder. The
 * location keeps the cluster reached, so the next open does not walk the
 * FAT from the start either. It is good until the next (un)mount
 * (fs_target_mount_gen moves on); the file must not be written meanwhile. */
typedef struct {
    const void *v;
    uint32_t first, size, clus, cidx, gen;
    int contig;
} fs_target_loc_t;

extern uint32_t fs_target_mount_gen;
void fs_target_loc(struct fs_file *f, fs_target_loc_t *loc);
/* A new handle (seek before reading); NULL = no handle free, or loc->gen
 * is old. */
struct fs_file *fs_target_open_loc(const fs_target_loc_t *loc);

/* "FAT32" / "exFAT" / "FAT16", or NULL when not mounted. */
const char *fs_target_type(int idx);

/* ---- in-place writes (no FAT-table writes, no allocation) --------------- */

/* Optional per-volume block writer (NULL = read-only volume), same contract
 * as emmc_write: absolute device LBAs, 512-byte sectors, 4-byte aligned
 * buffer. Set it AFTER fs_target_mount(). Returns 0 or FS_ERR_ARG. */
typedef int (*fs_block_write_t)(uint32_t lba, uint32_t count, const void *buf);
int fs_target_set_writer(int idx, fs_block_write_t wr);

/* 1 once a multi-sector read on volume `idx` failed and fs_read() fell back
 * to one sector per command (cleared by the next mount). */
int fs_target_multi_failed(int idx);

/* Absolute device LBAs of the first `max` data sectors of an existing file on
 * a writable FAT volume (the crash handler writes them raw, without the FS).
 * Returns how many were filled (0 = not found / not writable). */
int fs_target_file_sectors(const char *path, uint32_t *lba, unsigned max);

/* One contiguous run of device sectors holding the whole file (read-only
 * raw access, e.g. the 12 px font). 0 = ok; <0 = missing or fragmented. */
int fs_target_file_extent(const char *path, uint32_t *lba0, uint32_t *nsec,
                          fs_block_read_t *rd);

/* Rewrite an existing file's contents IN PLACE: writes `len` bytes at offset
 * 0, zero-fills the rest of the sectors it touches, and patches the file's
 * 4-byte size field in its FAT short directory entry (so the file shows
 * exactly `len` bytes). The file keeps the clusters it already owns — `len`
 * must fit them (FS_ERR_UNSUPPORTED otherwise, checked BEFORE any byte is
 * written) — so the FAT table and the directory layout are never modified
 * and nothing is allocated. FAT16/FAT32 only: exFAT is refused
 * (FS_ERR_UNSUPPORTED) because its size lives in the stream entry, covered
 * by the entry-set checksum. Requires a writer on the file's volume. The
 * sector cache is dropped afterwards, so the next read sees the new
 * contents. Returns 0 or an FS_ERR_* code. */
int fs_target_file_rewrite(const char *path, const void *data, uint32_t len);

/* ---- creation (allocation) ---------------------------------------------
 *
 * These DO write FAT metadata: a free-cluster search, the chain in both FAT
 * copies, and a directory entry. The data (a directory's cluster and entries,
 * a file's zeroed clusters) is written first and the entry that makes it
 * reachable is written LAST, so an interrupted create leaks clusters (which
 * fsck recovers) instead of leaving a dangling entry. The project kept this
 * path off while it was bricking twice: that turned out to be the .bss
 * ceiling at 0x0304A000, not this code (DFIU fb41cb15), and the ordering rule
 * above is the same one the device-proven rewrite uses.
 *
 * Both are idempotent: an existing directory (mkdir) or file (create) is left
 * alone and reported as FS_OK, so a first-boot initializer can just call them.
 * Names must be ASCII (the LFN writer is ASCII-only) and are written as a
 * plain 8.3 entry when they fit, otherwise as a long-name set. FAT16/FAT32
 * only; exFAT and read-only volumes return FS_ERR_UNSUPPORTED. A full volume
 * returns FS_ERR_IO. 0 on success. */

/* Create one directory (its parent must exist). */
int fs_target_mkdir(const char *path);

/* Create a file of `bytes` bytes, allocated (and zero-filled) up front. */
int fs_target_file_create(const char *path, uint32_t bytes);

/* Append `len` bytes at the current end of an existing file, growing its
 * cluster chain when it has to (this is what an incrementally built file --
 * the media index -- needs; the rewrite above still refuses to grow). Order
 * of writes: extend and link the chain, write the data, then patch the 4-byte
 * dirent size LAST, so an interruption leaks at most the freshly allocated
 * clusters (fsck recovers them) and the file keeps its previous size. The
 * sector the append point falls into is read first, and any sector the data
 * only partly fills is zero-padded, so the result is byte-exact for the range
 * [0, old_size + len). `len == 0` is a successful no-op. FAT16/FAT32 only;
 * exFAT and read-only volumes return FS_ERR_UNSUPPORTED, a full volume
 * FS_ERR_IO. Returns 0 on success. */
int fs_target_file_append(const char *path, const void *data, uint32_t len);

/* Overwrite <len> bytes at byte <off> of an existing file WITHOUT changing its
 * size: <off> + <len> must fit the file's current size (FS_ERR_ARG otherwise).
 * This is the narrow field write (an index header, say): one sector in
 * practice, so it is atomic at sector granularity. FAT16/FAT32 only. */
int fs_target_file_patch(const char *path, uint32_t off, const void *data,
                         uint32_t len);

/* ---- diagnostics (field reports of a failing index commit) -------------- */

/* Where the last write path failed (see the FERR() codes in fs_target.c), why
 * the last directory read ended ('Z' end marker, 'C' chain end, 'L' run end,
 * 'R' read error, 'F' fixed-root end, 'N' entry set cut short) and the raw
 * FAT entry of the last chain step. */
extern int fs_target_err;
extern char fs_target_dir_end;
extern uint32_t fs_target_fat_raw;

/* Volume facts for the log: type text, cluster count, sectors per cluster,
 * FAT count (exFAT), free clusters are not counted. 0 when not mounted. */
int fs_target_info(int idx, uint32_t *nclus, uint32_t *spc, uint32_t *nfats,
                   uint32_t *root);

#endif
