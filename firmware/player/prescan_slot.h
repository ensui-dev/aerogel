/*
 * prescan_slot.h - the stream geometry the AP hands Core B, tied to its file.
 *
 * open_codec_only() learns the geometry (codec_t.prescan_info) and the next
 * OPEN/NEXT for the SAME file publishes it, so Core B skips its header walk.
 * A skip and a cold start open the codec first and stop/start Core B after,
 * so the slot must outlive both; the path hash keeps it from ever describing
 * another file. Header-only: shared by ipc_b_target.c and the host test.
 */
#ifndef PLAYER_PRESCAN_SLOT_H
#define PLAYER_PRESCAN_SLOT_H

#include <stdint.h>
#include "codec.h"

typedef struct
{
    codec_prescan_t geo;
    uint32_t        hash;      /* FNV-1a of the path `geo` was read from */
    int             valid;
} prescan_slot_t;

/* FNV-1a: only has to recognize the same path, not store it. */
static inline uint32_t prescan_slot_hash(const char *p)
{
    uint32_t h = 2166136261u;

    while (p != 0 && *p != '\0') {
        h ^= (uint8_t)*p++;
        h *= 16777619u;
    }
    return h;
}

/* Store `p` for `path`; a NULL `p` or `path` clears the slot. */
static inline void prescan_slot_set(prescan_slot_t *s, const codec_prescan_t *p,
                                    const char *path)
{
    if (p == 0 || path == 0) {
        s->valid = 0;
        return;
    }
    s->geo = *p;
    s->hash = prescan_slot_hash(path);
    s->valid = 1;
}

/* The geometry for `path`, or NULL when the slot is empty or holds another
 * file's. */
static inline const codec_prescan_t *prescan_slot_get(const prescan_slot_t *s,
                                                      const char *path)
{
    if (!s->valid || path == 0 || s->hash != prescan_slot_hash(path))
        return 0;
    return &s->geo;
}

#endif /* PLAYER_PRESCAN_SLOT_H */
