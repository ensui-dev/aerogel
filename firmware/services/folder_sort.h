/*
 * folder_sort.h — alphabetical order for the Files browser.
 *
 * WHY: a folder lists in the order its entries sit on the card, which is the
 * order a PC happened to copy them in. The browser shows a page at a time and
 * cannot hold a folder's names in RAM, so the sorted order is computed once in
 * the shared scratch region and kept on the card:
 *
 *   /Internal/.rechord/SORT.IDX   FSORT_SLOTS fixed slots, one folder each
 *                                 (either slot of a pair picked by a hash of
 *                                 the folder path), created once and
 *                                 afterwards only rewritten in place
 *
 * A slot holds the folder's entry count, a hash over its listing (names, the
 * folder flag, in listing order) and the sorted order as unsorted positions.
 * Every page fetch walks the folder anyway (the total), so it recomputes that
 * hash on the way: a folder the PC changed, another card, or the hidden-files
 * setting flipping all read as a mismatch, and the order is rebuilt. Nothing
 * has to be told about a change.
 *
 * Order: folders first, then files; case-insensitive with natural numbers
 * ("2" before "10"), the same compare the folder play queue uses
 * (mq_text_cmp). Names are compared on a prefix whose length depends on the
 * folder size (all of it for small folders, about 11 bytes at FSORT_MAX); ties
 * beyond it keep the listing order.
 *
 * A folder that cannot be sorted (more than FSORT_MAX entries, the volume
 * list "/", the scratch region busy, sort.ovl missing) is served in listing
 * order, as before.
 *
 * AP30: the code space is full, so the sort runs from /.rechord/sort.ovl,
 * loaded on demand into the start of the scratch region (the linker places
 * folder_sort.o there, see firmware_ap30.ld). Only folder_sort_res.c stays in
 * the firmware.
 */
#ifndef RECHORD_SERVICES_FOLDER_SORT_H
#define RECHORD_SERVICES_FOLDER_SORT_H

#include <stdint.h>

#include "fs.h"

#define FSORT_PATH    "/Internal/.rechord/SORT.IDX"
#define FSORT_MAX     2048u            /* entries a sortable folder may hold */
#define FSORT_SLOTS   64u
#define FSORT_OVL_PATH  "/Internal/.rechord/sort.ovl"
#define FSORT_OVL_MAGIC 0x54524F53u    /* "SORT" */

/* ---- resident (folder_sort_res.c, always in the firmware) ------------- */

/* One page of `dir` in sorted order: entries at sorted positions
 * [start, start + max) into out[], their unsorted listing positions into
 * raw[] (may be NULL), the count written and the folder's total.
 * Returns 1 when the page is sorted, 0 when it was served in listing order
 * (raw[k] == start + k), or a negative FS_ERR_* from the listing. */
int fsort_list(const char *dir, uint32_t start, fs_dirent_t *out,
               uint16_t *raw, uint32_t max, uint32_t *out_count,
               uint32_t *out_total);

/* For a caller that holds the scratch region as SCRATCH_OWNER_SORT: makes the
 * sort code runnable (AP30: loads /.rechord/sort.ovl into the start of the
 * region unless it is still there) and returns the working memory behind it,
 * *bytes long. NULL when the code is not available (file missing or from
 * another build): sort nothing then, use the region as usual. */
void *fsort_work(uint32_t *bytes);

/* System > Sort files = Off: lists and folder play lists keep the card's
 * order. Set from the settings at boot and on a change. */
extern uint8_t fsort_off;

/* ---- the sort itself (folder_sort.c; on AP30 it runs from sort.ovl) ---- */

/* fsort_list's sorted path, with the caller's working memory (fsort_work).
 * 1, or < 0 when the folder cannot be sorted (serve it in listing order). */
int fsort_page(const char *dir, uint32_t start, fs_dirent_t *out,
               uint16_t *raw, uint32_t max, uint32_t *out_count,
               uint32_t *out_total, void *work, uint32_t bytes);

/* The sorted order of `dir`: perm[k] = listing position of the k-th entry.
 * `work` (`bytes` long) is the caller's working memory; perm is written at its
 * start. Uses the stored order when it still matches the folder, else sorts
 * and stores it. Returns 0 and *n, or < 0 when the folder cannot be sorted. */
int fsort_order(const char *dir, void *work, uint32_t bytes, uint32_t *n);

#endif /* RECHORD_SERVICES_FOLDER_SORT_H */
