/*
 * folder_sort_res.c — the part of the Files sort that stays in the firmware
 * (folder_sort.h): the scratch claim, the AP30 code load and the listing-order
 * fallback. The sort itself is folder_sort.c.
 */
#include <stdint.h>

#include "folder_sort.h"
#include "scratch.h"

uint8_t fsort_off;

#ifdef BOARD_AP30
#include "startup/apx.h"
#include "player/ovl_abi.h"

/* The sort code, linked to run at the start of the scratch region
 * (firmware_ap30.ld .ovl_sort). build.sh patches the file's CRC in here. */
extern uint8_t _ovl_sort_start[], _ovl_sort_end[];
__attribute__((used)) const volatile uint32_t fsort_expect_crc = 0u;

void *fsort_work(uint32_t *bytes)
{
    uint8_t *base = (uint8_t *)scratch_for(SCRATCH_OWNER_SORT);
    uint32_t size = (uint32_t)(_ovl_sort_end - _ovl_sort_start);

    if (base == 0 || base != _ovl_sort_start)
        return 0;
    /* Reuse the code only if its bytes are still intact. scratch_epoch()
     * can't tell: claims are not counted, so a nested claim + release by
     * the same owner frees the region while the outer holder still writes
     * to it, and the epoch doesn't move. The CRC of 2 KiB is cheap next to
     * the folder walk every page does anyway. */
    if (ovl_crc32(base + sizeof(apx_hdr_t), size - sizeof(apx_hdr_t)) !=
            fsort_expect_crc &&
        apx_image_load(FSORT_OVL_PATH, base, size, FSORT_OVL_MAGIC,
                       fsort_expect_crc) != 0)
        return 0;
    *bytes = SCRATCH_BYTES - size;
    return base + size;
}
#else
/* Other targets and the host: the sort is ordinary resident code. */
void *fsort_work(uint32_t *bytes)
{
    void *base = scratch_for(SCRATCH_OWNER_SORT);

    if (base != 0)
        *bytes = SCRATCH_BYTES;
    return base;
}
#endif

int fsort_list(const char *dir, uint32_t start, fs_dirent_t *out,
               uint16_t *raw, uint32_t max, uint32_t *out_count,
               uint32_t *out_total)
{
    uint32_t got = 0, bytes = 0, k;
    void *work;
    int r = -1;

    if (!fsort_off && scratch_claim(SCRATCH_OWNER_SORT) != 0) {
        work = fsort_work(&bytes);
        if (work != 0)
            r = fsort_page(dir, start, out, raw, max, out_count, out_total,
                           work, bytes);
        scratch_release(SCRATCH_OWNER_SORT);
        if (r == 1)
            return 1;
    }
    /* Listing order, as before sorting existed. */
    r = fs_list_dir(dir, start, out, max, &got, out_total);
    if (out_count != 0)
        *out_count = r == 0 ? got : 0u;
    if (r != 0)
        return r;
    if (raw != 0)
        for (k = 0; k < got; k++)
            raw[k] = (uint16_t)(start + k);
    return 0;
}
