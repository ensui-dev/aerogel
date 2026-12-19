/*
 * ovl_rt.c -- Core B overlay runtime (header, services, heap). See ovl_rt.h.
 */
#include "ovl_rt.h"

#include <string.h>

#ifndef OVL_HOST
extern uint8_t _ovl_bss_start[], _ovl_bss_end[], _ovl_heap_end[];

const codec_t *ovl_entry(const ovl_svc_t *svc);

/* id, image_bytes, crc32 and name are filled in by ap30/tools/ovl_pack.py
 * after the link. */
__attribute__((section(".ovl_hdr"), used))
const ovl_hdr_t ovl_header = {
    OVL_MAGIC, OVL_ABI, 0u, 0u,
    (uint32_t)_ovl_bss_start, (uint32_t)_ovl_bss_end,
    0u, ovl_entry, { 0 }
};

static const ovl_svc_t *s_svc;

const codec_t *ovl_entry(const ovl_svc_t *svc)
{
    if (svc == 0 || svc->abi != OVL_ABI)
        return 0;
    s_svc = svc;
    ovl_heap_reset();
    return &ovl_codec;
}

codec_io_t *ovl_io_open(void) { return s_svc->io_open(); }
void ovl_io_close(codec_io_t *io) { if (io) s_svc->io_close(io); }

#define HEAP_START ((uintptr_t)_ovl_bss_end)
#define HEAP_END   ((uintptr_t)_ovl_heap_end)
#else
extern uint8_t ovl_host_heap[];
extern size_t ovl_host_heap_bytes;
#define HEAP_START ((uintptr_t)ovl_host_heap)
#define HEAP_END   ((uintptr_t)ovl_host_heap + ovl_host_heap_bytes)
#endif

/* ---- heap ------------------------------------------------------------------
 * Blocks carry an 8-byte header {size including header, 1 = free}; the list
 * is implicit (walk by size). Allocation is first-fit and splits; free marks
 * the block and merges it with free neighbours on the next walk. Small and
 * good enough for decoders that allocate at open and rarely after. */
typedef struct { uint32_t size, free; } blk_t;

#define ALIGN8(x) (((x) + 7u) & ~(size_t)7u)

static blk_t *s_heap0;
#ifdef OVL_HOST
size_t ovl_heap_low = (size_t)-1;   /* low-water mark of free bytes (tests) */
#endif
static uintptr_t s_heap_end;

void ovl_heap_reset(void)
{
    uintptr_t a = (HEAP_START + 7u) & ~(uintptr_t)7u;

    s_heap0 = (blk_t *)a;
    s_heap_end = HEAP_END & ~(uintptr_t)7u;
    s_heap0->size = (uint32_t)(s_heap_end - a);
    s_heap0->free = 1u;
}

/* The block after b, or 0 at the end of the heap. Every block is at least a
 * header and ends inside the heap: a size that a decoder overwrote (a crafted
 * file) ends the walk, so the allocation fails instead of walking in circles. */
static blk_t *next_blk(blk_t *b)
{
    uintptr_t n = (uintptr_t)b + b->size;
    blk_t *m = (blk_t *)n;

    if (n < (uintptr_t)b + sizeof(blk_t) || n > s_heap_end - sizeof(blk_t) ||
        m->size < sizeof(blk_t) || m->size > s_heap_end - n)
        return 0;
    return m;
}

size_t ovl_heap_free_bytes(void)
{
    size_t n = 0;

    for (blk_t *b = s_heap0; b; b = next_blk(b))
        if (b->free)
            n += b->size - sizeof(blk_t);
    return n;
}

void *ovl_malloc(size_t n)
{
    size_t need = ALIGN8(n) + sizeof(blk_t);

    if (s_heap0 == 0)
        ovl_heap_reset();
    for (blk_t *b = s_heap0; b; b = next_blk(b)) {
        if (!b->free)
            continue;
        for (blk_t *m = next_blk(b); m && m->free; m = next_blk(b))
            b->size += m->size;                    /* coalesce forward */
        if (b->size < need)
            continue;
        if (b->size - need >= sizeof(blk_t) + 16u) {
            blk_t *r = (blk_t *)((uintptr_t)b + need);

            r->size = (uint32_t)(b->size - need);
            r->free = 1u;
            b->size = (uint32_t)need;
        }
        b->free = 0u;
#ifdef OVL_HOST
        {
            size_t f = ovl_heap_free_bytes();

            if (f < ovl_heap_low)
                ovl_heap_low = f;
        }
#endif
        return b + 1;
    }
    return 0;
}

void ovl_free(void *p)
{
    if (p)
        ((blk_t *)p - 1)->free = 1u;
}

void *ovl_calloc(size_t n, size_t m)
{
    size_t t = n * m;
    void *p;

    if (m && t / m != n)
        return 0;
    p = ovl_malloc(t);
    if (p)
        memset(p, 0, t);
    return p;
}

void *ovl_realloc(void *p, size_t n)
{
    void *q;
    size_t old;

    if (p == 0)
        return ovl_malloc(n);
    if (n == 0) {
        ovl_free(p);
        return 0;
    }
    old = ((blk_t *)p - 1)->size - sizeof(blk_t);
    if (old >= n)
        return p;
    q = ovl_malloc(n);
    if (q) {
        memcpy(q, p, old);
        ovl_free(p);
    }
    return q;
}

int ovl_read_exact(codec_io_t *io, void *buf, long n)
{
    uint8_t *d = (uint8_t *)buf;

    while (n > 0) {
        long r = io->read(io->ctx, d, n);

        if (r <= 0)
            return -1;
        d += r;
        n -= r;
    }
    return 0;
}

/* C library names the vendored decoders call. */
#ifndef OVL_HOST
void *malloc(size_t n) { return ovl_malloc(n); }
void *calloc(size_t n, size_t m) { return ovl_calloc(n, m); }
void *realloc(void *p, size_t n) { return ovl_realloc(p, n); }
void free(void *p) { ovl_free(p); }
void abort(void) { for (;;) ; }
int abs(int v) { return v < 0 ? -v : v; }
long labs(long v) { return v < 0 ? -v : v; }
int *__errno(void) { static int e; return &e; }   /* newlib's errno */
void *memchr(const void *p, int c, size_t n)
{
    const unsigned char *s = (const unsigned char *)p;

    for (; n; n--, s++)
        if (*s == (unsigned char)c)
            return (void *)s;
    return 0;
}
#endif
