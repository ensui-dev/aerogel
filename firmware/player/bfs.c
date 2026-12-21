/*
 * bfs.c — A-side file service for Core B (see bfs.h).
 *
 * TWO rings (BRNOMT-73): the AP serves the CURRENT track into one file ring
 * while B reads it, and PRE-OPENS the next track into the other ring during
 * playback. At the gapless boundary B reopens its codec reading the ring that
 * is already full, so it does not wait on the SD card.
 *
 * Ring protocol (firmware/player/ipc_shared.h), per ring:
 *   - A owns OPEN/SIZE/BASE/WR/EOF; B owns RD and the seek request.
 *   - logical write offset = BASE + WR; B's logical read offset = BASE + RD.
 *   - A writes file bytes into the ring, then DMB, then publishes WR.
 *   - B reads WR, copies, updates RD; it DMBs before consuming again.
 *   - seek: B puts the target in SEEK_TO, increments SEEK_SEQ; A repositions,
 *     resets BASE/RD/WR/EOF and copies SEEK_SEQ into SEEK_ACK.
 *
 * Ring 0 is IPC_F_* / IPC_FILE_BASE, ring 1 is IPC_F2_* / IPC_FILE2_BASE.
 * `s_cur` is the ring B is reading; `s_pre` is the pre-opened next track.
 *
 * All data goes through the rings; the FS itself never runs on B.
 */
#include <stdint.h>

#include "bfs.h"
#include "codec_io.h"
#include "ipc_shared.h"

#define CTRL ((volatile uint32_t *)IPC_SHARED_BASE)

#define REFILL_CHUNK 4096u

/* Longest path we keep for the pre-open match (device path, like PLAYER's). */
#define BFS_PATH_MAX 208

/* Word slots inside each ring's control set. */
enum { W_OPEN, W_SIZE, W_BASE, W_RD, W_WR, W_EOF, W_SEEK_TO, W_SEEK_SEQ,
       W_SEEK_ACK };

static const uint16_t k_w[2][9] = {
    { IPC_F_OPEN, IPC_F_SIZE, IPC_F_BASE, IPC_F_RD, IPC_F_WR, IPC_F_EOF,
      IPC_F_SEEK_TO, IPC_F_SEEK_SEQ, IPC_F_SEEK_ACK },
    { IPC_F2_OPEN, IPC_F2_SIZE, IPC_F2_BASE, IPC_F2_RD, IPC_F2_WR, IPC_F2_EOF,
      IPC_F2_SEEK_TO, IPC_F2_SEEK_SEQ, IPC_F2_SEEK_ACK },
};
static const uint32_t k_base[2]  = { IPC_FILE_BASE,  IPC_FILE2_BASE };
static const uint32_t k_bytes[2] = { IPC_FILE_BYTES, IPC_FILE2_BYTES };

/* Telemetry (perf/core-b-hires): longest gap between two bfs_poll() calls
 * (= how long Core B's file ring went unserviced) and the slowest single
 * SD/eMMC read, both in ms since the last bfs_stats_take(). */
static unsigned long (*s_clock)(void);  /* ms clock; NULL = no telemetry */
static unsigned long s_last_poll;       /* 0 = no serviced file yet       */
static unsigned long s_gap_max;
static unsigned long s_rd_max;

typedef struct {
    codec_io_t *io;
    int         slot;
    uint32_t    near;               /* RD below this: one chunk ahead only */
} bfs_svc_t;

static bfs_svc_t s_cur;                  /* ring B is reading              */
static bfs_svc_t s_pre;                  /* pre-opened next track, or io=0 */
static char      s_pre_path[BFS_PATH_MAX];
static int       s_pre_valid;

/* Optional demand-paged 4 KiB L2 cache backed by caller-owned idle RAM.
 * Serves Core B's 2 KiB sub-window (BFS_PC_WIN) so its file-ring tail stays free. */
#define BFS_PC_PAGE 4096u
#define BFS_PC_WIN  2048u
static uint8_t  *s_pc_data;
static uint32_t *s_pc_tag;
static uint16_t *s_pc_len;
static uint8_t  *s_pc_ref;
static uint32_t  s_pc_slots;
static uint32_t  s_pc_hand;

static void copy_to_ring(uint32_t ring_base, const uint8_t *src, uint32_t n)
{
    uint32_t i;

    if ((((ring_base | (uint32_t)(uintptr_t)src | n) & 3u) == 0u)) {
        volatile uint32_t *d32 = (volatile uint32_t *)(uintptr_t)ring_base;
        const uint32_t *s32 = (const uint32_t *)src;
        uint32_t w = n >> 2;

        for (i = 0; i < w; i++)
            d32[i] = s32[i];
    } else {
        volatile uint8_t *d8 = (volatile uint8_t *)(uintptr_t)ring_base;

        for (i = 0; i < n; i++)
            d8[i] = src[i];
    }
}

void bfs_set_page_cache(void *buf, uint32_t bytes)
{
    uint32_t slots, i;

    if (buf == 0 || bytes < BFS_PC_PAGE + 8u) {
        s_pc_slots = 0u;
        s_pc_data = 0;
        return;
    }
    slots = bytes / (BFS_PC_PAGE + 8u);
    s_pc_data = (uint8_t *)buf;
    s_pc_tag = (uint32_t *)(s_pc_data + slots * BFS_PC_PAGE);
    s_pc_len = (uint16_t *)(s_pc_tag + slots);
    s_pc_ref = (uint8_t *)(s_pc_len + slots);
    for (i = 0; i < slots; i++) {
        s_pc_tag[i] = 0xFFFFFFFFu;
        s_pc_len[i] = 0u;
        s_pc_ref[i] = 0u;
    }
    s_pc_hand = 0u;
    s_pc_slots = slots;
}

static void dmb(void)
{
#if defined(__arm__) || defined(__thumb__)
    __asm__ volatile("dmb" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");   /* host tests: compiler barrier */
#endif
}

static int path_eq(const char *a, const char *b)
{
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static void path_set(char *dst, const char *src)
{
    unsigned i = 0;

    while (src[i] != '\0' && i + 1u < BFS_PATH_MAX) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

/* Publish a fresh ring for `s`: header fields first, OPEN last. */
static void ring_publish(bfs_svc_t *s, long size)
{
    const uint16_t *w = k_w[s->slot];

    s->near = 0;
    CTRL[w[W_BASE]] = 0;
    CTRL[w[W_RD]] = 0;
    CTRL[w[W_WR]] = 0;
    CTRL[w[W_EOF]] = 0;
    CTRL[w[W_SIZE]] = (size < 0) ? 0xFFFFFFFFu : (uint32_t)size;
    CTRL[w[W_SEEK_TO]] = 0;
    CTRL[w[W_SEEK_ACK]] = CTRL[w[W_SEEK_SEQ]];
    dmb();
    CTRL[w[W_OPEN]] = 1;
    dmb();
}

/* Close `s`'s handle and stop serving its ring. */
static void ring_close(bfs_svc_t *s)
{
    if (s->io != 0) {
        cio_close(s->io);
        s->io = 0;
    }
    CTRL[k_w[s->slot][W_OPEN]] = 0;
    dmb();
}

/* Service a pending seek on `s` and refill its ring ahead of B. */
static void poll_svc(bfs_svc_t *s)
{
    const uint16_t *w = k_w[s->slot];
    uint32_t ring_base = k_base[s->slot];
    uint32_t ring_bytes = k_bytes[s->slot];
    uint32_t ring_mask = ring_bytes - 1u;
    uint32_t rd, wr, freeb;

    if (s->io == 0)
        return;

    /* Demand-paged L2 mode (game sessions): read 4 KiB from SD per miss and
     * serve the requested 2 KiB window to Core B, skipping 32 KiB read-ahead. */
    if (s == &s_cur && s_pc_slots > 0u) {
        uint32_t to, page_off, i, got = 0u;
        uint8_t *src = 0;

        if (CTRL[w[W_SEEK_SEQ]] == CTRL[w[W_SEEK_ACK]])
            return;
        to = CTRL[w[W_SEEK_TO]];
        page_off = to & ~(BFS_PC_PAGE - 1u);
        for (i = 0; i < s_pc_slots; i++) {
            if (s_pc_tag[i] == page_off) {
                s_pc_ref[i] = 1u;
                got = s_pc_len[i];
                src = s_pc_data + i * BFS_PC_PAGE;
                break;
            }
        }
        if (src == 0) {
            uint32_t v = s_pc_hand;
            unsigned long t0;

            while (s_pc_ref[v] != 0u) {
                s_pc_ref[v] = 0u;
                v++;
                if (v >= s_pc_slots)
                    v = 0u;
            }
            s_pc_hand = (v + 1u >= s_pc_slots) ? 0u : (v + 1u);
            src = s_pc_data + v * BFS_PC_PAGE;
            t0 = (s_clock != 0) ? s_clock() : 0;
            if (cio_seek(s->io, (long)page_off) != (long)page_off) {
                CTRL[w[W_OPEN]] = 0;
                dmb();
                CTRL[w[W_SEEK_ACK]] = CTRL[w[W_SEEK_SEQ]];
                dmb();
                return;
            }
            while (got < BFS_PC_PAGE) {
                long r = cio_read(s->io, src + got, (long)(BFS_PC_PAGE - got));

                if (r < 0) {
                    CTRL[w[W_OPEN]] = 0;
                    dmb();
                    CTRL[w[W_SEEK_ACK]] = CTRL[w[W_SEEK_SEQ]];
                    dmb();
                    return;
                }
                if (r == 0)
                    break;
                got += (uint32_t)r;
            }
            if (s_clock != 0 && s_clock() - t0 > s_rd_max)
                s_rd_max = s_clock() - t0;
            if (got > 0u) {
                s_pc_tag[v] = page_off;
                s_pc_len[v] = (uint16_t)got;
                s_pc_ref[v] = 1u;
            }
        }
        {
            uint32_t sub_off = to & ~(BFS_PC_WIN - 1u);
            uint32_t in_off = sub_off - page_off;
            uint32_t send = (got > in_off) ? (got - in_off) : 0u;

            if (send > BFS_PC_WIN)
                send = BFS_PC_WIN;
            if (send > 0u)
                copy_to_ring(ring_base, src + in_off, send);
            CTRL[w[W_BASE]] = sub_off;
            CTRL[w[W_RD]] = 0u;
            CTRL[w[W_WR]] = send;
            CTRL[w[W_EOF]] = (got < BFS_PC_PAGE && in_off + send >= got) ? 1u : 0u;
        }
        dmb();
        CTRL[w[W_SEEK_ACK]] = CTRL[w[W_SEEK_SEQ]];
        dmb();
        return;
    }

    /* 1. Apply a pending seek. B is quiesced until SEEK_ACK catches up.
     * The ring is re-based on the target's SECTOR (BASE = to & ~511) with
     * RD = WR = to - BASE: B still reads `to` first (its offset is BASE + RD),
     * and ring position == file offset mod 512 keeps every refill on the
     * multi-sector path below (word-aligned destination, whole sectors). */
    if (CTRL[w[W_SEEK_SEQ]] != CTRL[w[W_SEEK_ACK]]) {
        uint32_t to = CTRL[w[W_SEEK_TO]];

        if (cio_seek(s->io, (long)to) == (long)to) {
            uint32_t base = to & ~511u;

            CTRL[w[W_BASE]] = base;
            CTRL[w[W_RD]] = to - base;
            CTRL[w[W_WR]] = to - base;
            CTRL[w[W_EOF]] = 0;
            /* Until B has read two chunks from here, stay one chunk ahead:
             * B may seek on at once (an Ogg page walk over a big OpusTags
             * picture seeks once per 64 KiB page), and a full ring per
             * seek read most of the skipped bytes from the card. */
            s->near = to - base + 2u * REFILL_CHUNK;
        }
        dmb();
        CTRL[w[W_SEEK_ACK]] = CTRL[w[W_SEEK_SEQ]];
        dmb();
    }

    /* 2. Read ahead: fill the ring while it has room and the file is not in. */
    if (CTRL[w[W_EOF]])
        return;

    rd = CTRL[w[W_RD]];
    wr = CTRL[w[W_WR]];
    freeb = ring_bytes - (wr - rd);

    /* Refill in REFILL_CHUNK steps, not every few hundred bytes B consumed:
     * each read then moves whole sectors in one SD command. The ring stays
     * within one chunk of full (32 KiB ring: >= 28 KiB = ~80 ms at 24/96),
     * except for the first two chunks after a seek (one chunk ahead), and B
     * can only be waiting on an EMPTY ring, which is always refilled. */
    while (freeb >= REFILL_CHUNK &&
           ((int32_t)(rd - s->near) >= 0 || wr - rd < REFILL_CHUNK)) {
        uint32_t pos = wr & ring_mask;
        uint32_t first = ring_bytes - pos;
        uint32_t n = (freeb < first) ? freeb : first;
        long got;

        if (n > REFILL_CHUNK)
            n = REFILL_CHUNK;
        /* End on a file sector boundary so the next read starts on one. */
        if (n > 512u)
            n -= (CTRL[w[W_BASE]] + wr + n) & 511u;

        {
            unsigned long t0 = (s_clock != 0) ? s_clock() : 0;

            got = cio_read(s->io, (void *)(uintptr_t)(ring_base + pos),
                           (long)n);
            if (s_clock != 0 && s_clock() - t0 > s_rd_max)
                s_rd_max = s_clock() - t0;
        }
        if (got < 0) {
            CTRL[w[W_OPEN]] = 0;        /* surface the error to B */
            dmb();
            return;
        }
        if (got == 0) {
            CTRL[w[W_EOF]] = 1;         /* clean EOF */
            dmb();
            return;
        }

        wr += (uint32_t)got;
        freeb -= (uint32_t)got;
        dmb();
        CTRL[w[W_WR]] = wr;             /* publish after the data */
        dmb();

        if ((uint32_t)got < n) {
            CTRL[w[W_EOF]] = 1;         /* short read == end of file */
            dmb();
            return;
        }
    }
}

int bfs_open(const char *path)
{
    long size;

    if (path == 0)
        return -1;

    /* A hard start always resets to ring 0 and discards any pre-open. */
    bfs_close();

    s_cur.slot = 0;
    s_cur.io = cio_open(path);
    if (s_cur.io == 0)
        return -1;
    size = cio_size(s_cur.io);
    (void)cio_seek(s_cur.io, 0);
    ring_publish(&s_cur, size);
    return 0;
}

int bfs_preopen(const char *path)
{
    long size;
    int slot;

    if (path == 0)
        return -1;
    if (s_pre_valid && s_pre.io != 0 && path_eq(s_pre_path, path))
        return 0;                       /* already pre-opened for this file */

    if (s_pre.io != 0) {
        cio_close(s_pre.io);
        s_pre.io = 0;
    }
    s_pre_valid = 0;

    slot = 1 - s_cur.slot;
    s_pre.io = cio_open(path);
    if (s_pre.io == 0)
        return -1;
    s_pre.slot = slot;
    size = cio_size(s_pre.io);
    (void)cio_seek(s_pre.io, 0);
    path_set(s_pre_path, path);
    s_pre_valid = 1;
    ring_publish(&s_pre, size);
    return 0;
}

int bfs_preopen_ready(const char *path)
{
    if (!s_pre_valid || s_pre.io == 0 || path == 0)
        return 0;
    return path_eq(s_pre_path, path) ? 1 : 0;
}

int bfs_promote(void)
{
    codec_io_t *old;
    int slot;

    if (!s_pre_valid || s_pre.io == 0)
        return -1;

    slot = s_pre.slot;
    old = s_cur.io;
    s_cur.io = s_pre.io;
    s_cur.slot = slot;

    s_pre.io = 0;                       /* the other ring is now free */
    s_pre.slot = 1 - slot;
    s_pre_valid = 0;
    s_pre_path[0] = '\0';

    /* Retire the old ring explicitly. Left flagged open with no file behind
     * it, Core B would spin forever in bcio_read waiting for a refill that can
     * never come while the AP waits for its ACK (BRNOMT-73: observed as
     * "cmd 1 no ack after 1517 ms" plus silence). */
    CTRL[k_w[s_pre.slot][W_OPEN]] = 0;
    dmb();

    if (old != 0)
        cio_close(old);                 /* previous track fully consumed */
    return slot;
}

void bfs_close(void)
{
    s_pc_slots = 0u;
    s_pc_data = 0;
    ring_close(&s_cur);
    ring_close(&s_pre);
    s_pre_valid = 0;
    s_pre_path[0] = '\0';
}

int bfs_is_open(void)
{
    return s_cur.io != 0;
}

uint32_t bfs_read_pos(void)
{
    const uint16_t *w = k_w[s_cur.slot];

    if (s_cur.io == 0)
        return 0u;
    /* The file offset (BASE + RD), not RD alone: a seek re-bases the ring,
     * and in a page walk Core B reads the same amount after every seek, so
     * RD came back to the same value (4096) and the walk looked stalled. */
    return CTRL[w[W_BASE]] + CTRL[w[W_RD]];
}

const char *bfs_preopen_path(void)
{
    return (s_pre_valid && s_pre.io != 0) ? s_pre_path : 0;
}

void bfs_set_clock(unsigned long (*ms)(void))
{
    s_clock = ms;
}

void bfs_stats_take(unsigned long *gap_max, unsigned long *rd_max)
{
    *gap_max = s_gap_max;
    *rd_max = s_rd_max;
    s_gap_max = 0;
    s_rd_max = 0;
}

void bfs_poll(void)
{
    /* Re-entry guard: the FS pump (fs_pump) calls bfs_poll after every SD
     * read, including the reads bfs_poll itself makes. */
    static int s_busy;

    if (s_busy)
        return;
    s_busy = 1;
    if (s_cur.io != 0 && s_clock != 0) {
        unsigned long now = s_clock();

        if (s_last_poll != 0 && now - s_last_poll > s_gap_max)
            s_gap_max = now - s_last_poll;
        s_last_poll = now;
    } else {
        s_last_poll = 0;
    }
    poll_svc(&s_cur);
    poll_svc(&s_pre);
    s_busy = 0;
}
