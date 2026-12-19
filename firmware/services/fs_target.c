/*
 * fs_target.c -- read-only FAT16 / FAT32 (long names) / exFAT backend for
 * fs.h on the device. Volumes are registered by fs_target_mount(); paths are
 * "/<volume>/dir/file", "/" lists the volumes. Writes (create, rewrite,
 * append, patch) go through a per-volume block writer; FAT and exFAT.
 * Names are reported as UTF-8; matching is ASCII case-insensitive.
 * Written from the FAT / exFAT on-disk format, no third-party code.
 */
#include <stdio.h>
#include <string.h>

#include "fs.h"
#include "fs_target.h"

#define T_FAT16 16
#define T_FAT32 32
#define T_EXFAT 64

typedef struct {
    char name[12];
    fs_block_read_t rd;
    fs_block_write_t wr;             /* NULL = read-only volume            */
    uint32_t base;                   /* volume boot sector, device LBA */
    int type;                        /* 0 = not mounted */
    uint32_t fat, fat_secs, data, spc, root, root_secs, nclus;
    uint32_t fsi;                    /* FAT32 FSInfo sector (0 = none)     */
    int no_multi;                    /* a multi-sector read failed: 1/call */
    uint32_t nfats;                  /* FAT copies (exFAT NumberOfFats)    */
    uint32_t bmp_clus;               /* exFAT allocation bitmap (0 = not found yet) */
    uint32_t alloc_hint;             /* exFAT next-free search start       */
} vol_t;

typedef struct {                     /* a directory entry or the root */
    char name[FS_NAME_MAX];
    int is_dir, contig;
    uint32_t clus, size;
    uint32_t cap;                    /* allocated length: exFAT DataLength
                                      * (size = ValidDataLength); FAT: size */
    uint32_t mtime;                  /* FAT/exFAT packed date+time         */
    uint8_t hid;                     /* FAT "hidden" attribute (0x02)      */
} ent_t;

typedef struct {                     /* directory cursor */
    const vol_t *v;
    uint32_t clus, sec, off, left;   /* left: clusters, contiguous dirs only */
    int contig;
    uint32_t hops;                   /* chain steps: a looped chain ends    */
} cur_t;

struct fs_file {
    const vol_t *v;
    uint32_t first, clus, cidx, size, pos;
    int contig, used;
};

static vol_t s_vol[FS_VOLUMES];
static struct fs_file s_files[4];
static uint32_t s_sec[128], s_sec_lba;
static const vol_t *s_sec_vol;
static ent_t s_ent;
static uint16_t s_u16[256];

/* Where the last dir_read() match keeps its 4-byte size field (the FAT short
 * entry +28) — the only field the in-place rewrite path patches. exFAT is
 * refused there: its size lives in the stream entry, covered by the
 * entry-set checksum. */
static uint32_t s_size_lba, s_size_off;

static uint32_t le16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return le16(p) | le16(p + 2) << 16; }

/* One cached sector for metadata and partial reads; fs_read() moves whole
 * aligned sectors straight into the caller's buffer. lba is relative to the
 * volume. */
static const uint8_t *sector(const vol_t *v, uint32_t lba)
{
    if (v != s_sec_vol || lba != s_sec_lba) {
        s_sec_vol = NULL;
        if (v->rd(v->base + lba, 1, s_sec))
            return NULL;
        s_sec_vol = v;
        s_sec_lba = lba;
    }
    return (const uint8_t *)s_sec;
}

/* ---- mount ---- */

static int is_boot(const uint8_t *b)
{
    return (b[0] == 0xEB || b[0] == 0xE9) &&
           (memcmp(b + 3, "EXFAT   ", 8) == 0 || le16(b + 0x0B) == 512u);
}

/* Resume point of the last directory listing: the next index and the cursor
 * just past it. A walk that lists a folder entry by entry (the index scan)
 * then reads the folder once instead of once per entry: a Games folder of
 * thousands of ROMs took minutes and looked hung (field report). Any write
 * or (un)mount drops it, since a created or removed entry shifts indices. */
static const vol_t *s_lc_v;
static uint32_t s_lc_clus, s_lc_next;
static cur_t s_lc_d;

/* Diagnostics (field report: index commit -3, walk ending at 68 files):
 * where the last write path failed, why the last directory read ended
 * ('Z' end marker, 'C' chain end, 'L' run end, 'R' read error, 'F' fixed
 * root end, 'N' entry set cut short) and the raw FAT value of the last
 * chain step. */
int fs_target_err;
char fs_target_dir_end;
uint32_t fs_target_fat_raw;
#define FERR(c) (fs_target_err = (c), FS_ERR_IO)

int fs_target_mount(int idx, const char *name, fs_block_read_t rd, uint32_t base)
{
    vol_t *v;
    const uint8_t *b;

    if (idx < 0 || idx >= FS_VOLUMES || !rd)
        return FS_ERR_ARG;
    v = &s_vol[idx];
    memset(v, 0, sizeof *v);
    v->rd = rd;
    v->base = base;
    s_sec_vol = NULL;
    s_lc_v = NULL;
    if (!(b = sector(v, 0)))
        return FS_ERR_IO;
    if (!is_boot(b)) {
        if (b[0x1FE] != 0x55 || b[0x1FF] != 0xAA || le32(b + 0x1C6) == 0u)
            return FS_ERR_UNSUPPORTED;
        v->base += le32(b + 0x1C6);          /* MBR partition 0 */
        s_sec_vol = NULL;
        if (!(b = sector(v, 0)))
            return FS_ERR_IO;
        if (!is_boot(b))
            return FS_ERR_UNSUPPORTED;
    }
    if (memcmp(b + 3, "EXFAT   ", 8) == 0) {
        if (b[0x6C] != 9u || b[0x6D] > 16u)  /* 512-byte sectors only */
            return FS_ERR_UNSUPPORTED;
        v->fat = le32(b + 0x50);
        v->data = le32(b + 0x58);
        v->nclus = le32(b + 0x5C);
        v->root = le32(b + 0x60);
        v->spc = 1u << b[0x6D];
        v->fat_secs = le32(b + 0x54);        /* FatLength */
        v->nfats = b[0x6E];
        v->alloc_hint = 2u;
        v->type = T_EXFAT;
    } else {
        uint32_t rsvd = le16(b + 0x0E), nf = b[0x10], fatsz, tot;

        if (b[0x0D] == 0 || nf == 0)
            return FS_ERR_UNSUPPORTED;
        fatsz = le16(b + 0x16) ? le16(b + 0x16) : le32(b + 0x24);
        tot = le16(b + 0x13) ? le16(b + 0x13) : le32(b + 0x20);
        if (fatsz == 0u)
            return FS_ERR_UNSUPPORTED;
        v->spc = b[0x0D];
        v->fat = rsvd;
        v->fat_secs = fatsz;
        v->root_secs = (le16(b + 0x11) * 32u + 511u) / 512u;
        v->data = rsvd + nf * fatsz + v->root_secs;
        if (tot <= v->data)
            return FS_ERR_UNSUPPORTED;
        v->nclus = (tot - v->data) / v->spc;
        /* FAT32 by its layout (16-bit FAT size 0), as Windows and Linux
         * decide: a FAT32 volume with fewer than 65525 clusters (mkfs.fat
         * -F 32 on a small card, a 2 GB card with 32 KiB clusters) is still
         * FAT32, and reading its FAT as 16-bit entries once handed out
         * clusters of user files. */
        if (le16(b + 0x16) != 0u) {
            if (v->nclus < 4085u)            /* FAT12 */
                return FS_ERR_UNSUPPORTED;
            v->type = T_FAT16;
            v->root = rsvd + nf * fatsz;
        } else {
            v->type = T_FAT32;
            v->root = le32(b + 0x2C);
            v->fsi = le16(b + 0x30) ? le16(b + 0x30) : 1u;
            if (le16(b + 0x28) & 0x80u) {    /* mirroring off: one active FAT */
                v->fat += (le16(b + 0x28) & 15u) * fatsz;
                nf = 1u;
            }
        }
        v->nfats = nf;                       /* fat_set() updates every copy */
    }
    /* Clusters past what the FAT can describe do not exist (Linux clamps
     * the same way): their entries would lie in the next FAT copy. */
    {
        uint32_t per = v->type == T_FAT16 ? 256u : 128u;

        if (v->nclus > v->fat_secs * per - 2u)
            v->nclus = v->fat_secs * per - 2u;
    }
    snprintf(v->name, sizeof v->name, "%s", name);
    return 0;
}

int fs_target_info(int idx, uint32_t *nclus, uint32_t *spc, uint32_t *nfats,
                   uint32_t *root)
{
    if (idx < 0 || idx >= FS_VOLUMES || !s_vol[idx].type)
        return 0;
    *nclus = s_vol[idx].nclus;
    *spc = s_vol[idx].spc;
    *nfats = s_vol[idx].nfats;
    *root = s_vol[idx].root;
    return 1;
}

void fs_target_unmount(int idx)
{
    if (idx >= 0 && idx < FS_VOLUMES) {
        for (unsigned i = 0; i < sizeof s_files / sizeof s_files[0]; i++)
            if (s_files[i].v == &s_vol[idx])
                s_files[i].used = 0;
        s_vol[idx].type = 0;
        s_sec_vol = NULL;
        s_lc_v = NULL;
    }
}

int fs_target_multi_failed(int idx)
{
    return idx >= 0 && idx < FS_VOLUMES && s_vol[idx].type != 0 &&
           s_vol[idx].no_multi;
}

const char *fs_target_type(int idx)
{
    if (idx < 0 || idx >= FS_VOLUMES)
        return NULL;
    switch (s_vol[idx].type) {
    case T_FAT16: return "FAT16";
    case T_FAT32: return "FAT32";
    case T_EXFAT: return "exFAT";
    default:      return NULL;
    }
}

/* ---- clusters ---- */

/* Next cluster in the chain, 0 at the end or on error. */
static uint32_t fat_next(const vol_t *v, uint32_t c)
{
    const uint8_t *b;

    fs_target_fat_raw = 1u;                  /* read error: not an end */
    if (v->type == T_FAT16) {
        if (!(b = sector(v, v->fat + c / 256u)))
            return 0;
        c = le16(b + c % 256u * 2u);
    } else {
        if (!(b = sector(v, v->fat + c / 128u)))
            return 0;
        c = le32(b + c % 128u * 4u);
        if (v->type == T_FAT32)
            c &= 0x0FFFFFFFu;
    }
    fs_target_fat_raw = c;
    return c >= 2u && c < v->nclus + 2u ? c : 0u;
}

/* fat_next() returns 0 for an end-of-chain mark, but also for a failed FAT
 * read, a free or bad entry and a number out of range. Only a real end mark
 * (its raw value: FAT16 >= 0xFFF8, FAT32/exFAT >= 0x0FFFFFF8) may be
 * extended, or taken as "the directory ends here": a transient read error
 * mid-chain otherwise linked a new cluster there and cut the rest of the
 * chain off, or created a second entry of a name that exists. */
static int at_end(uint32_t raw)
{
    return raw >= 0xFFF8u && (raw <= 0xFFFFu || raw >= 0x0FFFFFF8u);
}

/* The last directory walk read to the real end of the directory. */
static int walk_ended(void)
{
    return fs_target_dir_end != 'R' &&
           (fs_target_dir_end != 'C' || at_end(fs_target_fat_raw));
}

static uint32_t clus_lba(const vol_t *v, uint32_t c)
{
    return v->data + (c - 2u) * v->spc;
}

/* ---- directories ---- */

static void cur_init(cur_t *d, const vol_t *v, const ent_t *dir)
{
    uint32_t cl = v->spc * 512u;

    d->v = v;
    d->clus = dir->clus;
    d->sec = d->off = 0;
    d->contig = dir->contig;
    d->hops = 0;
    d->left = dir->contig ? (dir->cap + cl - 1u) / cl : 0u;
}

static const uint8_t *cur_next(cur_t *d)
{
    const uint8_t *b;

    if (d->off == 512u) {
        d->off = 0;
        d->sec++;
    }
    if (d->clus == 0u) {                     /* FAT16 fixed root */
        if (d->sec >= d->v->root_secs)
            return fs_target_dir_end = 'F', NULL;
        b = sector(d->v, d->v->root + d->sec);
    } else {
        if (d->sec == d->v->spc) {
            d->sec = 0;
            if (d->contig) {
                if (d->left <= 1u)
                    return fs_target_dir_end = 'L', NULL;
                d->left--;
                d->clus++;
            } else if (++d->hops > d->v->nclus ||
                       !(d->clus = fat_next(d->v, d->clus))) {
                return fs_target_dir_end = 'C', NULL;   /* (loop: raw != end) */
            }
        }
        b = sector(d->v, clus_lba(d->v, d->clus) + d->sec);
    }
    if (!b)
        return fs_target_dir_end = 'R', NULL;
    b += d->off;
    d->off += 32u;
    return b;
}

static void put_utf8(char *out, const uint16_t *u, unsigned n)
{
    char *end = out + FS_NAME_MAX - 4;

    for (unsigned i = 0; i < n && u[i] && out < end; i++) {
        uint32_t c = u[i];

        if (c >= 0xD800u && c < 0xE000u)     /* surrogate: not decoded */
            c = '?';
        if (c < 0x80u) {
            *out++ = (char)c;
        } else if (c < 0x800u) {
            *out++ = (char)(0xC0u | c >> 6);
            *out++ = (char)(0x80u | (c & 0x3Fu));
        } else {
            *out++ = (char)(0xE0u | c >> 12);
            *out++ = (char)(0x80u | (c >> 6 & 0x3Fu));
            *out++ = (char)(0x80u | (c & 0x3Fu));
        }
    }
    *out = '\0';
}

static int fat_dir_read(cur_t *d, ent_t *e)
{
    static const uint8_t k_lfn_off[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
    int next_ord = -1;                       /* -1: no long name pending */
    uint8_t sum = 0;
    const uint8_t *p;

    while ((p = cur_next(d)) && p[0] != 0) {
        if (p[0] == 0xE5) {
            next_ord = -1;
            continue;
        }
        if (p[11] == 0x0F) {
            unsigned ord = p[0] & 0x3Fu;

            if (p[0] & 0x40u) {
                memset(s_u16, 0, sizeof s_u16);
                next_ord = (int)ord;
                sum = p[13];
            }
            if (next_ord != (int)ord || p[13] != sum || ord == 0u || ord > 19u) {
                next_ord = -1;
                continue;
            }
            for (int i = 0; i < 13; i++)
                s_u16[(ord - 1u) * 13u + (unsigned)i] = (uint16_t)le16(p + k_lfn_off[i]);
            next_ord--;
            continue;
        }
        if ((p[11] & 0x08) || p[0] == '.') {  /* volume label, "." / ".." */
            next_ord = -1;
            continue;
        }
        if (next_ord == 0) {
            uint8_t s = 0;
            for (int i = 0; i < 11; i++)
                s = (uint8_t)(((s & 1u) << 7) + (s >> 1) + p[i]);
            if (s != sum)
                next_ord = -1;
        }
        if (next_ord == 0) {
            for (unsigned i = 0; i < 256u; i++)
                if (s_u16[i] == 0xFFFFu)
                    s_u16[i] = 0;
            put_utf8(e->name, s_u16, 256);
        } else {                             /* 8.3, NT lower-case flags */
            char *o = e->name;
            for (int i = 0; i < 8 && p[i] != ' '; i++)
                *o++ = (char)((p[12] & 0x08) && p[i] >= 'A' && p[i] <= 'Z' ? p[i] + 32 : p[i]);
            if (p[0] == 0x05)
                e->name[0] = (char)0xE5;
            if (p[8] != ' ')
                *o++ = '.';
            for (int i = 8; i < 11 && p[i] != ' '; i++)
                *o++ = (char)((p[12] & 0x10) && p[i] >= 'A' && p[i] <= 'Z' ? p[i] + 32 : p[i]);
            *o = '\0';
        }
        e->is_dir = (p[11] & 0x10) != 0;
        e->hid = (p[11] & 0x02) != 0;
        e->contig = 0;
        e->clus = (d->v->type == T_FAT32 ? le16(p + 20) << 16 : 0u) | le16(p + 26);
        e->size = le32(p + 28);
        e->cap = e->size;
        /* Write date (+24) / time (+22), combined into the same 32-bit
         * stamp exFAT uses so the scan compares one field. */
        e->mtime = (le16(p + 24) << 16) | le16(p + 22);
        if (e->is_dir && e->clus == 0u)      /* ".." to root: not reported */
            continue;
        s_size_lba = (d->clus == 0u) ? d->v->root + d->sec
                                     : clus_lba(d->v, d->clus) + d->sec;
        s_size_off = (d->off - 32u) + 28u;
        return 1;
    }
    if (p)
        fs_target_dir_end = 'Z';
    return 0;
}

/* Where the entries of the last exFAT entry set dir_read() returned live
 * (volume-relative sector + byte offset each): the write paths rewrite the
 * stream entry and the set checksum there. */
#define EX_SET_MAX 19u
static uint32_t s_x_lba[EX_SET_MAX], s_x_off[EX_SET_MAX];
static unsigned s_x_n;

static void ex_note(const cur_t *d)
{
    if (s_x_n < EX_SET_MAX) {
        s_x_lba[s_x_n] = d->clus == 0u ? d->v->root + d->sec
                                       : clus_lba(d->v, d->clus) + d->sec;
        s_x_off[s_x_n] = d->off - 32u;
        s_x_n++;
    }
}

static int exfat_dir_read(cur_t *d, ent_t *e)
{
    const uint8_t *p;

    while ((p = cur_next(d)) && p[0] != 0) {
        unsigned n2, len, got = 0;
        uint32_t attr, mtime;

        if (p[0] != 0x85 || p[1] < 2u)
            continue;
        s_x_n = 0;
        ex_note(d);
        n2 = p[1];
        attr = le16(p + 4);
        mtime = le32(p + 12);          /* LastModifiedTimestamp */
        if (!(p = cur_next(d)) || p[0] != 0xC0)
            continue;
        ex_note(d);
        len = p[3];
        e->contig = (p[1] & 2u) != 0;
        e->clus = le32(p + 20);
        /* Size = ValidDataLength: bytes past it read as zero by definition,
         * and Aerogel's own files keep DataLength as their preallocation. */
        e->cap = le32(p + 28) ? 0xFFFFFFFFu : le32(p + 24);    /* > 4 GiB: clamp */
        e->size = le32(p + 12) ? 0xFFFFFFFFu : le32(p + 8);
        if (e->size > e->cap)
            e->size = e->cap;
        e->mtime = mtime;
        memset(s_u16, 0, sizeof s_u16);
        for (unsigned k = 1; k < n2; k++) {
            if (!(p = cur_next(d)))
                return fs_target_dir_end = 'N', 0;
            if (p[0] != 0xC1)
                break;
            ex_note(d);
            for (unsigned i = 0; i < 15u && got < len; i++)
                s_u16[got++] = (uint16_t)le16(p + 2 + 2 * i);
        }
        put_utf8(e->name, s_u16, got);
        e->is_dir = (attr & 0x10u) != 0;
        e->hid = (attr & 0x02u) != 0;
        return 1;
    }
    if (p)
        fs_target_dir_end = 'Z';
    return 0;
}

static int dir_read(cur_t *d, ent_t *e)
{
    return d->v->type == T_EXFAT ? exfat_dir_read(d, e) : fat_dir_read(d, e);
}

/* ---- paths ---- */

static int name_eq(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        char x = a[i], y = b[i];
        if (x >= 'a' && x <= 'z') x -= 32;
        if (y >= 'a' && y <= 'z') y -= 32;
        if (x != y || !y)
            return 0;
    }
    return b[n] == '\0';
}

static const char *component(const char *p, size_t *n)
{
    while (*p == '/' || *p == '\\')
        p++;
    *n = 0;
    while (p[*n] && p[*n] != '/' && p[*n] != '\\')
        (*n)++;
    return p;
}

/* Resolves path into s_ent / *pv. 1 = the virtual root "/", 0 = found,
 * FS_ERR_* otherwise. */
/* Long directory walks (big folders) pump Core B's file ring every 32
 * entries, but only inside the read-only entry points (s_pump_ok): a writer's
 * resolve() may be holding a modified cached sector. The pump only reads
 * another open file (sector cache, never s_ent / cursor state). */
void (*fs_pump)(void);
static int s_pump_ok;
static unsigned s_pump_n;

static void pump_dir(void)
{
    if (s_pump_ok && fs_pump != NULL && (++s_pump_n & 31u) == 0u)
        fs_pump();
}

static int resolve(const char *path, const vol_t **pv)
{
    const vol_t *v = NULL;
    size_t n;
    const char *c;
    cur_t d;

    if (!path)
        return FS_ERR_ARG;
    c = component(path, &n);
    if (n == 0u)
        return 1;
    for (int i = 0; i < FS_VOLUMES; i++)
        if (s_vol[i].type && name_eq(c, s_vol[i].name, n))
            v = &s_vol[i];
#ifdef BOARD_AP30
    /* AP30: no internal volume (raw NAND). "/Internal/..." (settings,
     * index, log) lands on the SD card; the alias is not listed in "/". */
    if (!v && name_eq(c, "Internal", n))
        for (int i = 0; i < FS_VOLUMES; i++)
            if (s_vol[i].type && name_eq("SD", s_vol[i].name, 2))
                v = &s_vol[i];
#endif
    if (!v)
        return FS_ERR_OPEN;
    s_ent.is_dir = 1;
    s_ent.contig = 0;
    s_ent.size = 0;
    s_ent.cap = 0;
    s_ent.mtime = 0;
    s_ent.clus = v->type == T_FAT16 ? 0u : v->root;
    for (c = component(c + n, &n); n; c = component(c + n, &n)) {
        int found = 0;

        if (!s_ent.is_dir)
            return FS_ERR_OPEN;
        cur_init(&d, v, &s_ent);
        while (dir_read(&d, &s_ent) == 1) {
            if ((found = name_eq(c, s_ent.name, n)))
                break;
            pump_dir();
        }
        if (!found)
            return FS_ERR_OPEN;
    }
    *pv = v;
    return 0;
}

/* ---- fs.h ---- */

static uint8_t s_hide_dot;

void fs_set_hide_dot(int on)
{
    s_hide_dot = on ? 1u : 0u;
    s_lc_v = 0;                 /* resume cursor counted the other way */
}

static int list_dir_body(const char *path, uint32_t index, fs_dirent_t *out,
                         uint32_t max, uint32_t *out_count, uint32_t *out_total)
{
    const vol_t *v;
    uint32_t total = 0, count = 0;
    int r = resolve(path, &v);
    cur_t d;

    if (out_count) *out_count = 0;
    if (out_total) *out_total = 0;
    if (r < 0)
        return r;
    if (r == 1) {
        for (int i = 0; i < FS_VOLUMES; i++) {
            if (!s_vol[i].type)
                continue;
            if (total >= index && count < max && out) {
                snprintf(out[count].name, FS_NAME_MAX, "%s", s_vol[i].name);
                out[count].is_dir = 1;
                out[count].size = 0;
                out[count].mtime = 0;
                count++;
            }
            total++;
        }
    } else {
        uint32_t dclus = s_ent.clus;

        if (!s_ent.is_dir)
            return FS_ERR_OPEN;
        cur_init(&d, v, &s_ent);
        /* no total wanted: resume where the last such call stopped */
        if (!out_total && index != 0u && index == s_lc_next &&
            s_lc_v == v && s_lc_clus == dclus) {
            d = s_lc_d;
            total = index;
        }
        while (dir_read(&d, &s_ent) == 1) {
            if (s_hide_dot && (s_ent.name[0] == '.' || s_ent.hid)) {
                pump_dir();
                continue;
            }
            if (total >= index && count < max && out) {
                memcpy(out[count].name, s_ent.name, FS_NAME_MAX);
                out[count].is_dir = s_ent.is_dir;
                out[count].size = s_ent.size;
                out[count].mtime = s_ent.mtime;
                count++;
            }
            total++;
            pump_dir();
            if (!out_total && count == max && total > index) {
                s_lc_v = v;             /* stop early, remember the spot */
                s_lc_clus = dclus;
                s_lc_next = total;
                s_lc_d = d;
                break;
            }
        }
    }
    if (out_count) *out_count = count;
    if (out_total) *out_total = total;
    return 0;
}

int fs_list_dir(const char *path, uint32_t index, fs_dirent_t *out,
                uint32_t max, uint32_t *out_count, uint32_t *out_total)
{
    int r;

    s_pump_ok = 1;
    r = list_dir_body(path, index, out, max, out_count, out_total);
    s_pump_ok = 0;
    if (fs_pump != NULL)
        fs_pump();
    return r;
}

int fs_list_dir_each(const char *path, fs_dirent_cb cb)
{
    static fs_dirent_t one;
    uint32_t n, total, i = 0;

    if (!cb)
        return FS_ERR_ARG;
    do {
        int r = fs_list_dir(path, i, &one, 1, &n, &total);
        if (r)
            return r;
        if (n && cb(one.name, one.is_dir))
            return (int)i + 1;
        i += n;
    } while (n);
    return (int)i;
}

fs_file_t *fs_open_read(const char *path)
{
    const vol_t *v;
    int r;

    s_pump_ok = 1;
    r = resolve(path, &v);
    s_pump_ok = 0;
    if (r != 0 || s_ent.is_dir)
        return NULL;
    for (unsigned i = 0; i < sizeof s_files / sizeof s_files[0]; i++) {
        struct fs_file *f = &s_files[i];

        if (f->used)
            continue;
        memset(f, 0, sizeof *f);
        f->used = 1;
        f->v = v;
        f->first = f->clus = s_ent.clus;
        f->size = s_ent.size;
        f->contig = s_ent.contig;
        if (fs_pump != NULL)
            fs_pump();
        return f;
    }
    return NULL;
}

/* fs_pump is also called after each fs_open_read/fs_read/fs_list_dir returns,
 * with every shared FS structure consistent: the AP uses it to keep Core B's
 * file ring fed while the UI does SD work (library pages, album art, index
 * reads). It may itself call fs_read on another file; the pump must not
 * re-enter (bfs_poll guards that). NULL = off. */
static long fs_read_body(fs_file_t *f, void *buf, unsigned long cap);

long fs_read(fs_file_t *f, void *buf, unsigned long cap)
{
    long r = fs_read_body(f, buf, cap);

    if (fs_pump != NULL)
        fs_pump();
    return r;
}

static long fs_read_body(fs_file_t *f, void *buf, unsigned long cap)
{
    uint8_t *o = buf;
    unsigned long n = 0;

    if (!f || !f->used || (!buf && cap))
        return FS_ERR_ARG;
    while (n < cap && f->pos < f->size) {
        uint32_t cl = f->v->spc * 512u, want = f->pos / cl, off = f->pos % 512u, k;
        const uint8_t *b;

        if (want < f->cidx || f->clus < 2u) {
            f->clus = f->first;
            f->cidx = 0;
        }
        while (f->cidx < want) {
            f->clus = f->contig ? f->clus + 1u : fat_next(f->v, f->clus);
            f->cidx++;
            if (!f->clus)
                return FS_ERR_IO;
        }
        if (f->clus < 2u)
            return FS_ERR_IO;
        /* Bulk path: whole sectors from a sector-aligned position into a
         * word-aligned buffer, as ONE multi-block command (CMD18) per run
         * inside the current cluster, instead of one command per 512 bytes
         * through the cache. The partial head/tail still go through
         * sector(). A failed multi-sector read turns the bulk path off for
         * that volume and the same bytes are re-read one sector at a time. */
        if (off == 0u && !f->v->no_multi &&
            ((uintptr_t)(o + n) & 3u) == 0u) {
            uint32_t in = f->pos % cl / 512u;
            uint32_t run = f->v->spc - in;
            uint32_t room = (uint32_t)((cap - n) / 512u);
            uint32_t left = (f->size - f->pos) / 512u;

            if (run > room)
                run = room;
            if (run > left)
                run = left;
            if (run >= 2u) {
                if (f->v->rd(f->v->base + clus_lba(f->v, f->clus) + in, run,
                             o + n) == 0) {
                    n += run * 512u;
                    f->pos += run * 512u;
                    continue;
                }
                ((vol_t *)f->v)->no_multi = 1;
            }
        }
        if (!(b = sector(f->v, clus_lba(f->v, f->clus) + f->pos % cl / 512u)))
            return FS_ERR_IO;
        k = 512u - off;
        if (k > cap - n)
            k = (uint32_t)(cap - n);
        if (k > f->size - f->pos)
            k = f->size - f->pos;
        memcpy(o + n, b + off, k);
        n += k;
        f->pos += k;
    }
    return (long)n;
}

long fs_file_size(fs_file_t *f)
{
    return f && f->used ? (long)f->size : FS_ERR_ARG;
}

long fs_seek(fs_file_t *f, long offset)
{
    if (f == NULL || !f->used || offset < 0)
        return FS_ERR_ARG;
    if (offset > (long)f->size)
        offset = (long)f->size;   /* legal; reads past end report EOF */
    f->pos = (uint32_t)offset;
    /* Keep the cluster walk: fs_read() restarts from the FIRST cluster only
     * when the target lies behind (cidx, clus), and otherwise walks forward
     * from where it is. Resetting here on every seek made each media-index
     * record read re-walk the FAT chain from the start (one FAT sector read
     * per cluster, the single sector cache thrashing against the data):
     * seconds per library view on the AP30's card. (An old bug set clus=0
     * here, which walked from cluster 0 and read garbage.) */
    if (f->clus < 2u) {
        f->cidx = 0;
        f->clus = f->first;
    }
    return offset;
}

void fs_close(fs_file_t *f)
{
    if (f)
        f->used = 0;
}

fs_file_t *fs_open_write(const char *path)
{
    (void)path;
    return NULL;
}

fs_file_t *fs_open_append(const char *path)
{
    (void)path;
    return NULL;
}

long fs_write(fs_file_t *f, const void *buf, unsigned long len)
{
    (void)f; (void)buf; (void)len;
    return FS_ERR_UNSUPPORTED;
}

/* ---- creation (the allocation path) ------------------------------------
 *
 * The in-place paths above only touch data sectors of a file that already
 * exists. Creating a directory or a file needs allocation, and that means
 * writing FAT metadata: a free-cluster search, the chain in BOTH FAT copies,
 * and a directory entry. It stayed off while the project was bricking twice
 * -- which turned out to be the .bss ceiling at 0x0304A000, not this code
 * (DFIU fb41cb15; see fs_target.h).
 *
 * Ordering rule, same as the rewrite: data first, the directory entry LAST.
 * A crash or a power cut before the entry leaks clusters (fsck recovers
 * them) instead of leaving an entry pointing at nothing.
 *
 * exFAT has its own path below (bitmap + checksummed entry sets).
 */

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t eoc(const vol_t *v)   /* end-of-chain marker for this FAT */
{
    return v->type == T_FAT16 ? 0xFFFFu : 0x0FFFFFFFu;
}

static int sec_write(const vol_t *v, uint32_t lba, const uint32_t *buf)
{
    if (v->wr == 0)
        return FS_ERR_UNSUPPORTED;
    if (v->wr(v->base + lba, 1u, buf) != 0)
        return FS_ERR_IO;
    s_sec_vol = 0;                   /* the cached sector is stale now */
    s_lc_v = NULL;                   /* and a listing may have changed */
    return FS_OK;
}

static int sec_zero(const vol_t *v, uint32_t lba)
{
    uint32_t sec[128];

    memset(sec, 0, sizeof sec);
    return sec_write(v, lba, sec);
}

/* One FAT entry into EVERY copy: a diverged mirror is silent corruption for
 * every other tool that touches this volume. */
static int fat_set(const vol_t *v, uint32_t c, uint32_t val)
{
    uint32_t sec[128];
    uint32_t lba, off;

    if (c < 2u || c >= v->nclus + 2u)
        return FS_ERR_ARG;
    if (v->type == T_FAT16) {
        uint8_t *b;

        lba = v->fat + c / 256u;
        off = (c % 256u) * 2u;
        if (v->rd(v->base + lba, 1u, sec) != 0)
            return FS_ERR_IO;
        b = (uint8_t *)sec;
        b[off] = (uint8_t)val;
        b[off + 1] = (uint8_t)(val >> 8);
    } else {
        lba = v->fat + c / 128u;
        off = (c % 128u) * 4u;
        if (v->rd(v->base + lba, 1u, sec) != 0)
            return FS_ERR_IO;
        sec[off / 4u] = (sec[off / 4u] & 0xF0000000u) | (val & 0x0FFFFFFFu);
    }
    /* Every copy the volume has (a 1-FAT card has no mirror: the sector
     * after its FAT is the root directory or file data). */
    for (off = 0; off < v->nfats; off++)
        if (sec_write(v, lba + off * v->fat_secs, sec) != FS_OK)
            return FS_ERR_IO;
    return FS_OK;
}

/* Raw FAT entry value, WITHOUT fat_next()'s range check: that check reports
 * "end of chain" (0) for any value outside the cluster range, which in a
 * FAT16 volume is exactly an EOC marker (0xFFFF >= nclus + 2). For an
 * allocation scan that would read every allocated cluster as free and hand
 * out clusters that are already in use. Free is raw 0; on a read error report
 * "used" so a failure can never allocate something. */
static uint32_t fat_raw(const vol_t *v, uint32_t c)
{
    const uint8_t *b;

    if (v->type == T_FAT16) {
        if (!(b = sector(v, v->fat + c / 256u)))
            return 0xFFFFu;
        return le16(b + c % 256u * 2u);
    }
    if (!(b = sector(v, v->fat + c / 128u)))
        return 0x0FFFFFFFu;
    return le32(b + c % 128u * 4u) & 0x0FFFFFFFu;
}

/* Free cluster, or 0 when the volume is full. FAT32's FSInfo holds a hint
 * that Linux keeps valid; FAT16 has no FSInfo and a small FAT to scan. After
 * the first allocation of a mount the scan goes on after the cluster handed
 * out last (alloc_hint, 0 after the mount): FSInfo's hint only moves once a
 * file is complete, and restarting there for every cluster made a big file
 * on small clusters quadratic (ARTCACHE on 512-byte clusters: 188,000 reads). */
static uint32_t alloc_clus(const vol_t *v)
{
    uint32_t c, start = v->alloc_hint;

    if (start < 2u || start >= v->nclus + 2u) {
        start = 2u;
        if (v->type == T_FAT32 && v->fsi != 0u &&
            v->rd(v->base + v->fsi, 1u, s_sec) == 0) {
            const uint8_t *b = (const uint8_t *)s_sec;
            uint32_t hint = le32(b + 0x1EC);

            s_sec_vol = 0;
            if (le32(b) == 0x41615252u && le32(b + 0x1E4) == 0x61417272u &&
                hint >= 2u && hint < v->nclus + 2u)
                start = hint;
        }
    }
    for (c = start; c < v->nclus + 2u; c++)
        if (fat_raw(v, c) == 0u)
            goto got;
    for (c = 2u; c < start; c++)
        if (fat_raw(v, c) == 0u)
            goto got;
    return 0u;
got:
    ((vol_t *)v)->alloc_hint = c + 1u;
    return c;
}

/* Give back the `n` clusters of a chain from `c` that no entry points at:
 * the entry of a new file or directory did not fit (FAT16 root full, every
 * short name taken), or the volume filled up while the chain was made. */
static void fat_free(const vol_t *v, uint32_t c, uint32_t n)
{
    while (n-- > 0u && c >= 2u) {
        uint32_t nx = fat_next(v, c);

        if (fat_set(v, c, 0u) != FS_OK)
            return;
        c = nx;
    }
}

/* FSInfo bookkeeping after taking `n` clusters from `first`. The free count
 * is set to "unknown" (0xFFFFFFFF, always valid) rather than decremented:
 * this code cannot know the true count without a full FAT scan, and a count
 * that drifts from reality is exactly what fsck reports ("Free cluster
 * summary wrong"). The allocation hint is still moved past what we handed
 * out, which is what keeps the next allocation fast. */
static void fsi_note(const vol_t *v, uint32_t first, uint32_t n)
{
    uint32_t sec[128];
    uint8_t *b = (uint8_t *)sec;

    if (v->type != T_FAT32 || v->fsi == 0u || n == 0u)
        return;
    if (v->rd(v->base + v->fsi, 1u, sec) != 0)
        return;
    if (le32(b) != 0x41615252u || le32(b + 0x1E4) != 0x61417272u)
        return;
    put_le32(b + 0x1E8, 0xFFFFFFFFu);
    put_le32(b + 0x1EC, first + n);
    (void)sec_write(v, v->fsi, sec);
}

/* Directory part of `path` resolved into s_ent, last component into `name`.
 * Rejects anything that is not "volume/dir.../name". */
static int resolve_parent(const char *path, const vol_t **pv, char *name,
                          size_t cap, size_t *nlen)
{
    const char *cur, *last = NULL;
    size_t n, ln = 0, cut;
    char dir[256];
    int r;

    if (path == NULL || cap == 0u)
        return FS_ERR_ARG;
    cur = path;
    while ((cur = component(cur, &n)) != NULL && n != 0u) {
        last = cur;
        ln = n;
        cur += n;
    }
    if (last == NULL || ln + 1u > cap)
        return FS_ERR_ARG;
    for (size_t i = 0; i < ln; i++)
        if ((unsigned char)last[i] >= 0x80u)
            return FS_ERR_UNSUPPORTED;  /* LFN writer is ASCII-only */
    memcpy(name, last, ln);
    name[ln] = '\0';
    *nlen = ln;
    cut = (size_t)(last - path);
    if (cut == 0u || cut >= sizeof dir)
        return FS_ERR_ARG;
    while (cut > 0u && path[cut - 1u] == '/')
        cut--;
    if (cut == 0u || cut >= sizeof dir)
        return FS_ERR_ARG;
    memcpy(dir, path, cut);
    dir[cut] = '\0';
    r = resolve(dir, pv);
    if (r != 0)
        return FS_ERR_OPEN;
    return 0;
}

/* A free slot in `dir` where `need` consecutive 32-byte entries fit,
 * extending the directory by a cluster when it is full (chained directories
 * only: the FAT16 root is fixed). Returns the first slot's volume-relative
 * LBA and byte offset, not `need` slots of coordinates. */
/* FAT: an entry whose first byte is 0x00 ends the directory for every
 * reader. A new set that goes behind such entries (it skipped the free tail
 * of a sector, or the directory grew) would be invisible, so they become
 * 0xE5 (free, keep reading) first: every one before (lba, off). */
static int dir_unend_before(const vol_t *v, const ent_t *dir, uint32_t lba,
                            uint32_t off)
{
    cur_t d;
    const uint8_t *p;
    uint32_t cur = 0, sec[128];
    int have = 0;

    cur_init(&d, v, dir);
    while ((p = cur_next(&d)) != NULL) {
        uint32_t l = d.clus == 0u ? v->root + d.sec
                                  : clus_lba(v, d.clus) + d.sec;

        if (l == lba && d.off - 32u == off)
            break;                       /* the new set starts here */
        if (p[0] != 0x00)
            continue;
        if (!have || l != cur) {
            if (have && sec_write(v, cur, sec) != FS_OK)
                return FS_ERR_IO;
            if (v->rd(v->base + l, 1u, sec) != 0)
                return FS_ERR_IO;
            cur = l;
            have = 1;
        }
        ((uint8_t *)sec)[d.off - 32u] = 0xE5u;
    }
    return (have && sec_write(v, cur, sec) != FS_OK) ? FS_ERR_IO : FS_OK;
}

static int dir_slots(const vol_t *v, const ent_t *dir, unsigned need,
                     uint32_t *lba, uint32_t *off)
{
    cur_t d;
    const uint8_t *p;
    unsigned run = 0;
    uint32_t run_lba = 0, run_off = 0;

    cur_init(&d, v, dir);
    while ((p = cur_next(&d)) != NULL) {
        if (p[0] == 0x00 || p[0] == 0xE5) {
            uint32_t l = d.clus == 0u ? v->root + d.sec
                                      : clus_lba(v, d.clus) + d.sec;

            /* A set stays inside one sector: dirent_add() writes its
             * entries at off, off + 32, ... of the sector at lba. */
            if (run != 0u && l != run_lba)
                run = 0u;
            if (run == 0u) {
                run_lba = l;
                run_off = d.off - 32u;
            }
            if (++run >= need) {
                *lba = run_lba;
                *off = run_off;
                return dir_unend_before(v, dir, run_lba, run_off);
            }
            continue;
        }
        run = 0;
    }
    if (!walk_ended())
        return FS_ERR_IO;                /* not read to its end */
    if (dir->clus < 2u || dir->contig)
        return FS_ERR_UNSUPPORTED;       /* cannot grow this directory */
    if (dir_unend_before(v, dir, 0xFFFFFFFFu, 0u) != FS_OK)
        return FS_ERR_IO;                /* the new cluster must stay visible */
    {
        uint32_t last = dir->clus, next = fat_next(v, last), fresh, s;

        while (next >= 2u) {
            last = next;
            next = fat_next(v, last);
        }
        if (!at_end(fs_target_fat_raw))
            return FS_ERR_IO;            /* not the real last cluster */
        fresh = alloc_clus(v);
        if (fresh < 2u)
            return FS_ERR_IO;            /* volume full */
        if (fat_set(v, fresh, eoc(v)) != FS_OK)
            return FS_ERR_IO;
        for (s = 0; s < v->spc; s++)
            if (sec_zero(v, clus_lba(v, fresh) + s) != FS_OK)
                return FS_ERR_IO;
        if (fat_set(v, last, fresh) != FS_OK)
            return FS_ERR_IO;
        fsi_note(v, fresh, 1u);
        *lba = clus_lba(v, fresh);
        *off = 0u;
        return FS_OK;
    }
}

static int slot_write(const vol_t *v, uint32_t lba, uint32_t off,
                      const uint8_t *ent)
{
    uint32_t sec[128];

    if (v->rd(v->base + lba, 1u, sec) != 0)
        return FS_ERR_IO;
    memcpy((uint8_t *)sec + off, ent, 32u);
    return sec_write(v, lba, sec);
}

static void short_entry(uint8_t *e, const char *base, const char *ext,
                        uint8_t attr, int lower_base, int lower_ext,
                        uint32_t clus, uint32_t size)
{
    memset(e, 0, 32);
    memset(e, ' ', 11);
    memcpy(e, base, strlen(base) > 8u ? 8u : strlen(base));
    memcpy(e + 8, ext, strlen(ext) > 3u ? 3u : strlen(ext));
    e[11] = attr;
    /* NT lower-case flags live in byte 12: bit 3 = base, bit 4 = extension
     * (byte 13 is the created-time tenths, NOT a flag byte). */
    e[12] = (uint8_t)((lower_base ? 0x08u : 0u) | (lower_ext ? 0x10u : 0u));
    e[13] = 0;
    /* Valid DOS timestamp (2024-01-01 00:00): the fields are cosmetic here,
     * but a month/day of 0 makes some tools complain. */
    e[14] = 0; e[15] = 0; e[16] = 0x21; e[17] = 0x58;
    e[22] = 0; e[23] = 0; e[24] = 0x21; e[25] = 0x58;
    e[20] = (uint8_t)(clus >> 16);
    e[21] = (uint8_t)(clus >> 24);
    e[26] = (uint8_t)clus;
    e[27] = (uint8_t)(clus >> 8);
    put_le32(e + 28, size);
}

/* 1 when a live short entry of `dir` already has these 11 name bytes (or
 * the directory could not be read to the end: then nothing is "free"). */
static int sfn_taken(const vol_t *v, const ent_t *dir, const uint8_t *n11)
{
    cur_t d;
    const uint8_t *p;

    cur_init(&d, v, dir);
    while ((p = cur_next(&d)) != NULL && p[0] != 0x00)
        if (p[0] != 0xE5 && p[11] != 0x0F && memcmp(p, n11, 11) == 0)
            return 1;
    return p == NULL && fs_target_dir_end == 'R';
}

/* The 8.3 dot: the reader's inverse. Names that fit 8.3 (base <= 8, ext <= 3,
 * safe characters) are stored as a short entry with the NT lower-case flags,
 * so the displayed name keeps its exact case; anything else gets a long-name
 * set plus a generated "BASE~1" short name. */
static int dirent_add(const vol_t *v, const ent_t *dir, const char *name,
                      int is_dir, uint32_t clus, uint32_t size)
{
    static const uint8_t k_lfn_off[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
    uint32_t sec[128];
    uint8_t *sh, *lfn;
    char base[9], ext[4];
    const char *dot = NULL;
    size_t nlen = strlen(name), blen, elen, units, i;
    uint16_t u[13];
    uint32_t sum = 0, lba, off;
    int fits = 1, lower_base = 0, lower_ext = 0, need_lfn;
    unsigned need;
    int r;

    for (i = 0; i < nlen; i++) {
        char ch = name[i];

        if (ch == '.') {
            if (i == 0u || dot != NULL)
                fits = 0;                /* leading / second dot */
            else
                dot = name + i;
            continue;
        }
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
              (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '$' ||
              ch == '~' || ch == '#' || ch == '%' || ch == '&' || ch == '\'' ||
              ch == '(' || ch == ')' || ch == '@' || ch == '^' || ch == '!' ||
              ch == '{' || ch == '}' || ch == '`'))
            fits = 0;                    /* + , ; = [ ] and space: long only */
    }
    blen = dot ? (size_t)(dot - name) : nlen;
    elen = dot ? nlen - blen - 1u : 0u;
    if (blen == 0u || blen > 8u || elen > 3u)
        fits = 0;
    need_lfn = !fits;

    if (!need_lfn) {
        for (i = 0; i < blen; i++) {
            if (name[i] >= 'a' && name[i] <= 'z')
                lower_base = 1;
            base[i] = (char)(name[i] >= 'a' && name[i] <= 'z'
                                 ? name[i] - 32 : name[i]);
        }
        base[blen] = '\0';
        for (i = 0; i < elen; i++) {
            if (dot[1 + i] >= 'a' && dot[1 + i] <= 'z')
                lower_ext = 1;
            ext[i] = (char)(dot[1 + i] >= 'a' && dot[1 + i] <= 'z'
                                ? dot[1 + i] - 32 : dot[1 + i]);
        }
        ext[elen] = '\0';
        need = 1u;
    } else {
        /* Short name: up to 6 characters of the long name (no dots,
         * uppercase, anything but A-Z 0-9 - as '_'), then "~1".."~4" or,
         * from the 5th try, 4 hex digits of a hash of the long name in
         * characters 3..6 + "~1".."~5": the first that no short entry of
         * the directory has. One short name twice is a corrupt directory:
         * fsck renames one and its long name is lost with the checksum
         * (game saves and checkpoints of a ROM, "Playlist 1" / "2"). */
        uint8_t sn[11];
        unsigned t, h = 0;
        size_t k;

        for (i = 0; i < nlen; i++)
            h = h * 31u + (unsigned char)name[i];
        for (t = 1u;; t++) {
            k = 0;
            if (t > 9u)
                return FS_ERR_UNSUPPORTED;   /* every candidate taken */
            for (i = 0; i < nlen && k < 6u; i++) {
                char ch = name[i];

                if (ch == '.')
                    continue;
                if (ch >= 'a' && ch <= 'z')
                    ch = (char)(ch - 32);
                else if (!((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                           ch == '-'))
                    ch = '_';
                if (t > 4u && k >= 2u)
                    ch = "0123456789ABCDEF"[(h >> (4u * (k - 2u))) & 15u];
                base[k++] = ch;
            }
            base[k++] = '~';
            base[k++] = (char)('0' + (t > 4u ? t - 4u : t));
            memset(sn, ' ', 11);
            memcpy(sn, base, k);
            if (!sfn_taken(v, dir, sn))
                break;
        }
        base[k] = '\0';
        ext[0] = '\0';
        elen = 0u;
        units = (nlen + 12u) / 13u;
        if (units == 0u || units > 15u)
            return FS_ERR_UNSUPPORTED;   /* the set fits one sector: <= 195 */
        need = (unsigned)units + 1u;
    }

    r = dir_slots(v, dir, need, &lba, &off);
    if (r != FS_OK)
        return r;

    /* The whole set is in the sector at lba (dir_slots() keeps it in one):
     * built in a copy of that sector and written ONCE, so an interruption
     * leaves no part of a set (fsck: "Orphaned long file name part", "A new
     * long file name starts within an old one", not fixed automatically). */
    if (v->rd(v->base + lba, 1u, sec) != 0)
        return FS_ERR_IO;
    sh = (uint8_t *)sec + off + (need - 1u) * 32u;  /* the short entry, last */
    if (need_lfn) {
        /* The long-name checksum is computed over the short entry's 11 NAME
         * bytes, truncated to 8 bits at every step (a wider accumulator gives
         * a different low byte and the reader then rejects the whole set). */
        short_entry(sh, base, ext, (uint8_t)((is_dir ? 0x10u : 0u) |
                                             (name[0] == '.' ? 0x02u : 0u)),
                    0, 0, clus, size);
        for (i = 0; i < 11u; i++)
            sum = (uint8_t)(((sum & 1u) << 7) + (sum >> 1) + sh[i]);
        /* Entries are stored highest-ordinal-first, 0x40 on the first one. */
        for (i = 0; i < units; i++) {
            unsigned ord = (unsigned)(units - i);
            unsigned k;

            lfn = (uint8_t *)sec + off + (uint32_t)i * 32u;
            memset(lfn, 0xFF, 32);
            memset(u, 0xFFFF, sizeof u);
            for (k = 0; k < 13u; k++) {
                size_t idx = (ord - 1u) * 13u + k;

                if (idx < nlen)
                    u[k] = (uint16_t)(unsigned char)name[idx];
                else if (idx == nlen)
                    u[k] = 0;        /* the name is NUL-terminated, then
                                  * 0xFFFF padding (fsck and Windows both
                                  * expect the terminator, not raw padding) */
            }
            lfn[0] = (uint8_t)(ord | (i == 0u ? 0x40u : 0u));
            lfn[11] = 0x0F;
            lfn[12] = 0;                     /* long-entry type: always 0 */
            lfn[13] = (uint8_t)sum;
            lfn[26] = 0;                     /* first cluster: always 0 */
            lfn[27] = 0;
            for (k = 0; k < 13u; k++) {
                lfn[k_lfn_off[k]] = (uint8_t)u[k];
                lfn[k_lfn_off[k] + 1] = (uint8_t)(u[k] >> 8);
            }
        }
        return sec_write(v, lba, sec);
    }

    short_entry(sh, base, ext, (uint8_t)(is_dir ? 0x10u : 0u),
                lower_base, lower_ext, clus, size);
    return sec_write(v, lba, sec);
}

/* Find `name` in `dir` (case-insensitive, as the reader sees it). Returns 1
 * and fills *out when it is there, 0 otherwise. */
static int dir_find(const vol_t *v, const ent_t *dir, const char *name,
                    size_t n, ent_t *out)
{
    cur_t d;
    ent_t e;

    cur_init(&d, v, dir);
    while (dir_read(&d, &e) == 1)
        if (name_eq(name, e.name, n)) {
            *out = e;
            return 1;
        }
    /* Not read to the end: unknown, never "missing" (-1 leaves *out as it
     * is: mkdir then reports the parent, create refuses). */
    return walk_ended() ? 0 : -1;
}

/* ---- exFAT writes ---------------------------------------------------------
 *
 * Model (exFAT spec, written from the on-disk format):
 *  - Files Aerogel creates are FAT-chained (NoFatChain = 0) so they can grow;
 *    every cluster taken is marked in the allocation bitmap AND chained in
 *    the FAT. Single-FAT volumes only (TexFAT's second FAT/bitmap: refused).
 *  - DataLength is the allocation (whole clusters), ValidDataLength the
 *    file's real length (bytes past it read as zero by definition). A
 *    rewrite or truncate only moves ValidDataLength, so the "preallocate,
 *    then rewrite shorter" pattern never frees or re-allocates.
 *  - Any change to a stream entry recomputes the entry-set checksum.
 *  - Data first, the directory entry set last (same rule as FAT).
 *  - Directories are not grown: one fresh cluster holds Aerogel's files.
 */

#define EX_TS 0x5C210000u            /* 2026-01-01 00:00 (DOS date:time)   */

static int ex_writable(const vol_t *v)
{
    return v->type == T_EXFAT && v->wr != 0 && v->nfats == 1u;
}

static uint16_t ex_set_sum(const uint8_t *set, unsigned n)
{
    uint16_t s = 0;

    for (unsigned i = 0; i < n * 32u; i++) {
        if (i == 2u || i == 3u)
            continue;
        s = (uint16_t)(((s & 1u) ? 0x8000u : 0u) + (s >> 1) + set[i]);
    }
    return s;
}

/* NameHash over the up-cased UTF-16 name (ASCII names: plain toupper is the
 * up-case table's mapping). */
static uint16_t ex_name_hash(const char *name, size_t n)
{
    uint16_t h = 0;

    for (size_t i = 0; i < n; i++) {
        uint16_t c = (uint8_t)name[i];

        if (c >= 'a' && c <= 'z')
            c = (uint16_t)(c - 32u);
        h = (uint16_t)(((h & 1u) ? 0x8000u : 0u) + (h >> 1) + (c & 0xFFu));
        h = (uint16_t)(((h & 1u) ? 0x8000u : 0u) + (h >> 1) + (c >> 8));
    }
    return h;
}

static int ex_fat_set(const vol_t *v, uint32_t c, uint32_t val)
{
    uint32_t sec[128];
    uint32_t lba = v->fat + c / 128u;

    if (c < 2u || c >= v->nclus + 2u)
        return FS_ERR_ARG;
    if (v->rd(v->base + lba, 1u, sec) != 0)
        return FS_ERR_IO;
    sec[c % 128u] = val;
    return sec_write(v, lba, sec);
}

/* The allocation bitmap's first cluster, from the root's 0x81 entry. */
static int ex_bitmap(vol_t *v)
{
    ent_t root;
    cur_t d;
    const uint8_t *p;

    if (v->bmp_clus >= 2u)
        return FS_OK;
    memset(&root, 0, sizeof root);
    root.clus = v->root;
    cur_init(&d, v, &root);
    while ((p = cur_next(&d)) != NULL && p[0] != 0) {
        if (p[0] == 0x81 && (p[1] & 1u) == 0u) {   /* first bitmap */
            v->bmp_clus = le32(p + 20);
            return v->bmp_clus >= 2u ? FS_OK : FS_ERR_IO;
        }
    }
    return FS_ERR_IO;
}

/* Volume-relative LBA of bitmap sector `s` (the bitmap is FAT-chained). */
static uint32_t ex_bmp_lba(const vol_t *v, uint32_t s)
{
    uint32_t c = v->bmp_clus;

    for (uint32_t k = s / v->spc; k; k--)
        if ((c = fat_next(v, c)) < 2u)
            return 0;
    return clus_lba(v, c) + s % v->spc;
}

/* Take one free cluster: bitmap bit set on disk before it is returned.
 * 0 = volume full or an I/O error (nothing allocated). */
static uint32_t ex_alloc(vol_t *v)
{
    uint32_t total = v->nclus, i, last_s = 0xFFFFFFFFu, lba = 0;

    if (ex_bitmap(v) != FS_OK)
        return fs_target_err = 21, 0;
    for (i = 0; i < total; i++) {
        uint32_t c = 2u + (v->alloc_hint - 2u + i) % total;
        uint32_t idx = c - 2u, s = idx / 4096u;
        const uint8_t *b;

        if (s != last_s) {
            last_s = s;
            if ((lba = ex_bmp_lba(v, s)) == 0u)
                return fs_target_err = 22, 0;
        }
        if (!(b = sector(v, lba)))
            return fs_target_err = 23, 0;
        if (b[(idx / 8u) % 512u] == 0xFFu && (idx % 8u) == 0u && i + 8u < total) {
            i += 7u;                     /* whole byte used: skip it */
            continue;
        }
        if (!(b[(idx / 8u) % 512u] & (1u << (idx % 8u)))) {
            uint32_t sec[128];

            memcpy(sec, b, 512);
            ((uint8_t *)sec)[(idx / 8u) % 512u] |= (uint8_t)(1u << (idx % 8u));
            if (sec_write(v, lba, sec) != FS_OK)
                return fs_target_err = 25, 0;
            v->alloc_hint = c + 1u < v->nclus + 2u ? c + 1u : 2u;
            return c;
        }
    }
    return fs_target_err = 24, 0;        /* volume full */
}

/* Append `n` fresh clusters to the chain ending at *last (0 = no chain yet:
 * *first gets the head). FAT entries written as they go; EOC = 0xFFFFFFFF. */
static int ex_grow(vol_t *v, uint32_t n, uint32_t *first, uint32_t *last)
{
    for (uint32_t k = 0; k < n; k++) {
        uint32_t c = ex_alloc(v);

        if (c < 2u)
            return FS_ERR_IO;                /* ex_alloc set 21..25 */
        if (ex_fat_set(v, c, 0xFFFFFFFFu) != FS_OK)
            return FERR(26);
        if (*last >= 2u) {
            if (ex_fat_set(v, *last, c) != FS_OK)
                return FERR(26);
        } else {
            *first = c;
        }
        *last = c;
    }
    return FS_OK;
}

/* `need` free entries in `dir` (exFAT: type byte bit 7 clear), each slot's
 * own sector/offset recorded since a set may cross a sector or cluster. */
static int ex_slots(const vol_t *v, const ent_t *dir, unsigned need,
                    uint32_t *lba, uint32_t *off)
{
    cur_t d;
    const uint8_t *p;
    unsigned run = 0;

    cur_init(&d, v, dir);
    while ((p = cur_next(&d)) != NULL) {
        if (p[0] & 0x80u) {
            run = 0;
            continue;
        }
        lba[run] = d.clus == 0u ? v->root + d.sec : clus_lba(v, d.clus) + d.sec;
        off[run] = d.off - 32u;
        if (++run >= need)
            return FS_OK;
    }
    return FS_ERR_UNSUPPORTED;           /* full: directories are not grown */
}

static int ex_set_store(const vol_t *v, const uint32_t *lba, const uint32_t *off,
                        const uint8_t *set, unsigned n)
{
    /* Secondaries first, the primary (0x85) last: until it lands the set
     * does not exist for any reader. */
    for (unsigned i = n; i-- > 0u;) {
        int r = slot_write(v, lba[i], off[i], set + i * 32u);

        if (r != FS_OK)
            return r;
    }
    return FS_OK;
}

static void put_le64(uint8_t *p, uint32_t lo)
{
    put_le32(p, lo);
    put_le32(p + 4, 0u);
}

/* The slots for the entry set of an `nlen`-character name, looked for BEFORE
 * any cluster is taken: exFAT directories are not grown, and the clusters of
 * a file or directory whose entry then did not fit stayed allocated. */
static int ex_room(const vol_t *v, const ent_t *dir, size_t nlen,
                   uint32_t *lba, uint32_t *off)
{
    if (nlen == 0u || nlen > 255u)
        return FS_ERR_ARG;
    return ex_slots(v, dir, 2u + (unsigned)((nlen + 14u) / 15u), lba, off);
}

/* The entry set, written to the slots ex_room() found. */
static int ex_dirent_add(const vol_t *v, const uint32_t *lba,
                         const uint32_t *off, const char *name,
                         size_t nlen, int is_dir, uint32_t first,
                         uint32_t valid, uint32_t alloc)
{
    uint8_t set[EX_SET_MAX * 32u];
    unsigned names = (unsigned)((nlen + 14u) / 15u), n = 2u + names, i;
    uint16_t sum;

    memset(set, 0, n * 32u);
    set[0] = 0x85;                                   /* File */
    set[1] = (uint8_t)(n - 1u);
    set[4] = is_dir ? 0x10u : 0x20u;
    put_le32(set + 8, EX_TS);                        /* created  */
    put_le32(set + 12, EX_TS);                       /* modified */
    put_le32(set + 16, EX_TS);                       /* accessed */
    set[32] = 0xC0;                                  /* Stream Extension */
    set[33] = 0x01;                                  /* AllocationPossible, FAT chain */
    set[35] = (uint8_t)nlen;
    {
        uint16_t h = ex_name_hash(name, nlen);

        set[36] = (uint8_t)h;
        set[37] = (uint8_t)(h >> 8);
    }
    put_le64(set + 40, valid);                       /* ValidDataLength */
    put_le32(set + 52, first);
    put_le64(set + 56, alloc);                       /* DataLength */
    for (i = 0; i < nlen; i++) {
        uint8_t *e = set + (2u + i / 15u) * 32u;

        e[0] = 0xC1;                                 /* File Name */
        e[2 + (i % 15u) * 2u] = (uint8_t)name[i];
    }
    sum = ex_set_sum(set, n);
    set[2] = (uint8_t)sum;
    set[3] = (uint8_t)(sum >> 8);
    return ex_set_store(v, lba, off, set, n);
}

/* Commit a size change to the set dir_read() last returned (s_x_*): the
 * stream's ValidDataLength / DataLength / first cluster, then the checksum.
 * Clears NoFatChain when the file now has a FAT chain (`chained`). */
static int ex_set_update(const vol_t *v, uint32_t valid, uint32_t alloc,
                         uint32_t first, int chained)
{
    uint8_t set[EX_SET_MAX * 32u];
    uint32_t sec[128];
    unsigned n = s_x_n;
    uint16_t sum;

    if (n < 2u)
        return FERR(51);
    for (unsigned i = 0; i < n; i++) {
        if (v->rd(v->base + s_x_lba[i], 1u, sec) != 0)
            return FERR(52);
        memcpy(set + i * 32u, (uint8_t *)sec + s_x_off[i], 32u);
    }
    if (set[0] != 0x85 || set[32] != 0xC0 || set[1] + 1u != n)
        return FERR(53);                 /* not the set we read: refuse */
    set[33] |= 0x01u;
    if (chained)
        set[33] &= (uint8_t)~0x02u;
    put_le64(set + 40, valid);
    put_le32(set + 52, first);
    put_le64(set + 56, alloc);
    sum = ex_set_sum(set, n);
    set[2] = (uint8_t)sum;
    set[3] = (uint8_t)(sum >> 8);
    /* Names are unchanged. The stream entry and the primary (new checksum)
     * usually share a sector: then ONE write, so a power cut leaves the old
     * set or the new one. Written one at a time, a cut in between left a set
     * whose checksum is wrong, which fsck.exfat / chkdsk delete and Linux
     * hides (power-cut sweep: every LOG/state/playlist store on exFAT). */
    if (s_x_lba[1] == s_x_lba[0]) {
        if (v->rd(v->base + s_x_lba[0], 1u, sec) != 0)
            return FERR(54);
        memcpy((uint8_t *)sec + s_x_off[1], set + 32u, 32u);
        memcpy((uint8_t *)sec + s_x_off[0], set, 32u);
        return sec_write(v, s_x_lba[0], sec) != FS_OK ? FERR(55) : FS_OK;
    }
    if (slot_write(v, s_x_lba[1], s_x_off[1], set + 32u) != FS_OK)
        return FERR(54);
    if (slot_write(v, s_x_lba[0], s_x_off[0], set) != FS_OK)
        return FERR(55);
    return FS_OK;
}

/* Clusters a file owns: contiguous = by DataLength, else the FAT chain. */
static uint32_t ex_owned(const vol_t *v, const ent_t *e, uint32_t *last)
{
    uint32_t cl = v->spc * 512u, n = 0, c = e->clus;

    *last = 0;
    if (c < 2u)
        return 0;
    if (e->contig) {
        n = (e->cap + cl - 1u) / cl;
        *last = c + n - 1u;
        return n;
    }
    for (;;) {
        uint32_t nx;

        n++;
        *last = c;
        nx = fat_next(v, c);
        if (nx < 2u || n > v->nclus)
            break;
        c = nx;
    }
    return n;
}

static int ex_zero_clus(const vol_t *v, uint32_t c)
{
    /* One zeroed sector at a time from the sector cache (invalidated first):
     * a dedicated 4-sector zero table cost 2 KiB of .bss. mkdir is rare. */
    s_sec_vol = 0;
    memset(s_sec, 0, sizeof s_sec);
    for (uint32_t s = 0; s < v->spc; s++) {
        if (v->wr(v->base + clus_lba(v, c) + s, 1u, s_sec) != 0)
            return FS_ERR_IO;
    }
    s_lc_v = NULL;
    return FS_OK;
}

int fs_target_mkdir(const char *path)
{
    const vol_t *v;
    ent_t parent;
    char name[FS_NAME_MAX];
    size_t nlen = 0;
    uint32_t clus, ssec;
    uint8_t e[32];
    int r;

    r = resolve_parent(path, &v, name, sizeof name, &nlen);
    if (r != 0)
        return r;
    if (!s_ent.is_dir)
        return FS_ERR_OPEN;
    if (v->type == T_EXFAT ? !ex_writable(v) : v->wr == 0)
        return FS_ERR_UNSUPPORTED;
    parent = s_ent;                      /* dir_read() overwrites s_ent */
    if (dir_find(v, &parent, name, nlen, &s_ent))
        return s_ent.is_dir ? FS_OK : FS_ERR_OPEN;  /* exists: idempotent */
    if (name[0] == '.')                  /* no "." / ".." aliases */
        if (nlen == 1u || (nlen == 2u && name[1] == '.'))
            return FS_ERR_ARG;

    if (v->type == T_EXFAT) {            /* one zeroed cluster, no "."/".." */
        uint32_t first = 0, last = 0, lba[EX_SET_MAX], off[EX_SET_MAX];

        if ((r = ex_room(v, &parent, nlen, lba, off)) != FS_OK)
            return r;
        if (ex_grow((vol_t *)v, 1u, &first, &last) != FS_OK)
            return FS_ERR_IO;
        if (ex_zero_clus(v, first) != FS_OK)
            return FS_ERR_IO;
        return ex_dirent_add(v, lba, off, name, nlen, 1, first,
                             v->spc * 512u, v->spc * 512u);   /* commit */
    }

    clus = alloc_clus(v);
    if (clus < 2u)
        return FS_ERR_IO;                /* volume full */
    if (fat_set(v, clus, eoc(v)) != FS_OK)
        return FS_ERR_IO;
    for (ssec = 0; ssec < v->spc; ssec++)
        if (sec_zero(v, clus_lba(v, clus) + ssec) != FS_OK)
            return FS_ERR_IO;
    /* "." points at the new directory; ".." points at the parent, and 0 when
     * that parent is the volume root (fsck: "Invalid '..' entry in the second
     * slot" otherwise on FAT32, whose root has a real cluster number). */
    short_entry(e, ".", "", 0x10u, 0, 0, clus, 0);
    if (slot_write(v, clus_lba(v, clus), 0u, e) != FS_OK)
        return FS_ERR_IO;
    {
        uint32_t up = (parent.clus == 0u || parent.clus == v->root)
                          ? 0u : parent.clus;

        short_entry(e, "..", "", 0x10u, 0, 0, up, 0);
    }
    if (slot_write(v, clus_lba(v, clus), 32u, e) != FS_OK)
        return FS_ERR_IO;

    fsi_note(v, clus, 1u);
    r = dirent_add(v, &parent, name, 1, clus, 0);      /* commit */
    if (r == FS_ERR_UNSUPPORTED)
        fat_free(v, clus, 1u);           /* no room: no entry was written */
    return r;
}

int fs_target_file_create(const char *path, uint32_t bytes)
{
    const vol_t *v;
    ent_t parent;
    char name[FS_NAME_MAX];
    size_t nlen = 0;
    uint32_t first = 0, prev = 0, need, i, ssec;
    int r;

    r = resolve_parent(path, &v, name, sizeof name, &nlen);
    if (r != 0)
        return r;
    if (!s_ent.is_dir)
        return FS_ERR_OPEN;
    if (v->type == T_EXFAT ? !ex_writable(v) : v->wr == 0)
        return FS_ERR_UNSUPPORTED;
    parent = s_ent;
    if (dir_find(v, &parent, name, nlen, &s_ent))
        return s_ent.is_dir ? FS_ERR_OPEN : FS_OK;  /* exists: idempotent */

    if (v->type == T_EXFAT) {
        /* Preallocate `bytes` as a chain, zeroed, and size the file to
         * `bytes` as on FAT (fs.h: "allocated and zero-filled up front").
         * It used to start EMPTY (ValidDataLength 0), and every caller that
         * patches inside the preallocation was refused: the cover cache
         * (ARTCACHE) never stored a cover on an exFAT card. */
        uint32_t cl = v->spc * 512u, n = (bytes + cl - 1u) / cl;
        uint32_t head = 0, tail = 0, c, lba[EX_SET_MAX], off[EX_SET_MAX];

        if ((r = ex_room(v, &parent, nlen, lba, off)) != FS_OK)
            return r;
        if (n && ex_grow((vol_t *)v, n, &head, &tail) != FS_OK)
            return FS_ERR_IO;
        for (c = head, i = 0; i < n; i++, c = fat_next(v, c))
            if (c < 2u || ex_zero_clus(v, c) != FS_OK)
                return FS_ERR_IO;
        return ex_dirent_add(v, lba, off, name, nlen, 0, head, bytes,
                             n * cl);                         /* commit */
    }

    need = bytes == 0u ? 0u
                       : (bytes + v->spc * 512u - 1u) / (v->spc * 512u);
    for (i = 0; i < need; i++) {
        uint32_t c = alloc_clus(v);

        if (c < 2u) {
            fat_free(v, first, i);       /* volume full (nothing committed) */
            return FS_ERR_IO;
        }
        if (fat_set(v, c, eoc(v)) != FS_OK)
            return FS_ERR_IO;
        if (prev >= 2u) {
            if (fat_set(v, prev, c) != FS_OK)
                return FS_ERR_IO;
        } else {
            first = c;
        }
        prev = c;
        for (ssec = 0; ssec < v->spc; ssec++)
            if (sec_zero(v, clus_lba(v, c) + ssec) != FS_OK)
                return FS_ERR_IO;
    }
    fsi_note(v, first, need);
    r = dirent_add(v, &parent, name, 0, first, bytes);  /* commit */
    if (r == FS_ERR_UNSUPPORTED)
        fat_free(v, first, need);        /* no room: no entry was written */
    return r;
}



int fs_target_set_writer(int idx, fs_block_write_t wr)
{
    if (idx < 0 || idx >= FS_VOLUMES)
        return FS_ERR_ARG;
    s_vol[idx].wr = wr;
    return FS_OK;
}

int fs_target_file_rewrite(const char *path, const void *data, uint32_t len)
{
    const vol_t *v;
    uint32_t sec[128];
    uint32_t c, sectors, done, i;
    int r;

    if (path == 0 || (data == 0 && len > 0))
        return FS_ERR_ARG;
    r = resolve(path, &v);
    if (r != 0 || s_ent.is_dir)
        return fs_target_err = 41, FS_ERR_OPEN;
    /* exFAT's file size lives in the stream entry, covered by the entry-set
     * checksum: its commit goes through ex_set_update(), which recomputes
     * it (fsck: "checksum of a file is wrong" otherwise). */
    if (v->type == T_EXFAT && !ex_writable(v))
        return fs_target_err = 42, FS_ERR_UNSUPPORTED;
    if (v->wr == 0)
        return fs_target_err = 42, FS_ERR_UNSUPPORTED;  /* read-only volume */
    if (len > 0 && s_ent.clus == 0u)
        return fs_target_err = 43, FS_ERR_UNSUPPORTED;  /* no clusters owned */
    if (v->type == T_EXFAT && s_ent.contig && len > s_ent.cap)
        return fs_target_err = 44, FS_ERR_UNSUPPORTED;  /* NoFatChain run */

    /* Data sectors first (zero-padded), walking the file's own clusters. */
    sectors = (len + 511u) / 512u;

    /* Pre-flight: the file must ALREADY own enough clusters. A rejected
     * oversize rewrite must not touch the data at all. The cluster size
     * differs per volume, and exFAT's NoFatChain files have no chain to
     * probe — their run length follows the file size — so the two cases are
     * computed differently. */
    {
        uint32_t alloc_sectors;

        if (s_ent.contig) {
            uint32_t clus_bytes = v->spc * 512u;

            alloc_sectors = ((s_ent.cap + clus_bytes - 1u) / clus_bytes) *
                            v->spc;
        } else {
            uint32_t have = 0, probe = s_ent.clus;

            while (have < sectors) {
                have += v->spc;
                if (have >= sectors)
                    break;
                probe = fat_next(v, probe);
                if (probe < 2u)
                    return fs_target_err = 45, FS_ERR_UNSUPPORTED;  /* too small */
            }
            alloc_sectors = have;
        }
        if (sectors > alloc_sectors)
            return fs_target_err = 45, FS_ERR_UNSUPPORTED;
    }

    c = s_ent.clus;
    done = 0;
    for (i = 0; i < sectors; i++) {
        uint32_t chunk = len - done;

        if (i > 0u && (i % v->spc) == 0u) {         /* next cluster */
            c = s_ent.contig ? c + 1u : fat_next(v, c);
            if (c < 2u)
                return fs_target_err = 45, FS_ERR_UNSUPPORTED;
        }
        if (chunk > 512u)
            chunk = 512u;
        memset(sec, 0, sizeof sec);
        memcpy(sec, (const uint8_t *)data + done, chunk);
        /* clus_lba() is volume-relative; the block I/O contract is absolute
         * device LBAs (the volume may sit behind an MBR / at s_user). */
        if (v->wr(v->base + clus_lba(v, c) + i % v->spc, 1u, sec) != 0)
            return FERR(46);
        done += chunk;
    }

    /* exFAT commit: ValidDataLength = len in the stream entry (+ checksum).
     * DataLength may only rise within the clusters already owned (a PC-made
     * file whose last cluster is part-used). */
    if (v->type == T_EXFAT) {
        uint32_t last, owned = ex_owned(v, &s_ent, &last);
        uint32_t alloc = s_ent.cap;

        (void)last;
        if (len > alloc)
            alloc = len;
        if (alloc > owned * v->spc * 512u)
            return fs_target_err = 47, FS_ERR_UNSUPPORTED;
        return ex_set_update(v, len, alloc, s_ent.clus, 0);   /* 51..55 */
    }

    /* Commit: patch the 4-byte size field in the dirent. This is the only
     * FS metadata byte this path touches (same narrow pattern the updater's
     * retire step proves); the FAT table and the directory layout are
     * untouched and nothing is allocated. */
    if (v->rd(v->base + s_size_lba, 1u, sec) != 0)
        return FERR(48);
    sec[s_size_off / 4u] = len;
    if (v->wr(v->base + s_size_lba, 1u, sec) != 0)
        return FERR(48);
    s_sec_vol = 0;                       /* cached sectors are stale now   */
    return FS_OK;
}

/* Write `len` bytes at byte `off` inside a file that starts at cluster
 * `first`, which must already own enough clusters. The sector the range
 * starts in is read first (bytes before `off` must survive), every sector the
 * range only partly fills is zero-padded, and the chain is walked as needed.
 * Used by both the append (after growing) and the patch (no growth at all).
 * `zero_tail` zero-pads the remainder of every sector the range only partly
 * fills: right for an append (bytes past the old end are new), wrong for a
 * patch (they belong to the file). */
static int write_range(const vol_t *v, uint32_t first, int contig, uint32_t off,
                       const void *data, uint32_t len, int zero_tail)
{
    uint32_t sec[128];
    uint32_t c = first, coff, done = 0, start_sec = off / 512u;
    uint32_t i;

    coff = start_sec % v->spc;
    for (i = 0; i < start_sec / v->spc; i++) {
        c = contig ? c + 1u : fat_next(v, c);   /* exFAT NoFatChain: a run */
        if (c < 2u)
            return FERR(31);                 /* chain shorter than offset */
    }
    off %= 512u;
    while (done < len) {
        uint32_t chunk = len - done;

        if (coff == v->spc) {                /* next cluster */
            coff = 0u;
            c = contig ? c + 1u : fat_next(v, c);
            if (c < 2u)
                return FERR(32);
        }
        if (chunk > 512u - off)
            chunk = 512u - off;
        if (v->rd(v->base + clus_lba(v, c) + coff, 1u, sec) != 0)
            return FERR(33);
        if (zero_tail)
            memset((uint8_t *)sec + off, 0, 512u - off);
        memcpy((uint8_t *)sec + off, (const uint8_t *)data + done, chunk);
        if (v->wr(v->base + clus_lba(v, c) + coff, 1u, sec) != 0)
            return FERR(34);
        done += chunk;
        off = 0u;
        coff++;
    }
    return FS_OK;
}

int fs_target_file_append(const char *path, const void *data, uint32_t len)
{
    const vol_t *v;
    uint32_t sec[128];
    uint32_t first, last, have, need, c, i, start;
    int r;

    if (path == 0 || (data == 0 && len > 0))
        return FS_ERR_ARG;
    if (len == 0u)
        return FS_OK;
    r = resolve(path, &v);
    if (r != 0 || s_ent.is_dir)
        return fs_target_err = 1, FS_ERR_OPEN;
    if (v->type == T_EXFAT ? !ex_writable(v) : v->wr == 0)
        return fs_target_err = 2, FS_ERR_UNSUPPORTED;
    if (v->spc == 0u)
        return FERR(9);

    if (v->type == T_EXFAT) {
        uint32_t cl = v->spc * 512u, end = s_ent.size + len;
        uint32_t head = s_ent.clus, tail, owned, need_cl;
        ent_t e = s_ent;                 /* s_x_* still describe this file */

        int run = e.contig && e.clus >= 2u;   /* NoFatChain run */

        if (end < s_ent.size)
            return FS_ERR_ARG;
        owned = ex_owned(v, &e, &tail);
        need_cl = (end + cl - 1u) / cl;
        if (need_cl > owned) {
            if (run) {
                /* A NoFatChain run (how Windows writes files) cannot grow in
                 * place: chain its clusters in the FAT first, then grow it
                 * like any chain. Refusing failed every index update once
                 * the index outgrew a slot the PC had written (field report:
                 * "failed, previous index kept"). */
                for (c = head; c < tail; c++)
                    if (ex_fat_set(v, c, c + 1u) != FS_OK)
                        return FERR(3);
                if (ex_fat_set(v, tail, 0xFFFFFFFFu) != FS_OK)
                    return FERR(3);
                run = 0;
            } else if (tail >= 2u && !at_end(fs_target_fat_raw)) {
                return FERR(4);              /* read error / broken chain */
            }
            if (ex_grow((vol_t *)v, need_cl - owned, &head, &tail) != FS_OK)
                return FS_ERR_IO;            /* ex_alloc set 21..25 */
            owned = need_cl;
        }
        if (write_range(v, head, run, e.size, data, len, 1) != FS_OK)
            return FS_ERR_IO;                /* 31..34 */
        s_sec_vol = 0;
        /* DataLength: a chain must cover exactly its clusters; a run keeps
         * its own length unless the data now reaches past it. When the data
         * ends in the last of those clusters, the exact size covers the same
         * clusters: store that, so a PC does not read the preallocated tail
         * as NUL bytes (the scrobble log is read by PC tools). */
        need_cl = run ? (e.cap > end ? e.cap : end) : owned * cl;
        if ((end + cl - 1u) / cl == (need_cl + cl - 1u) / cl)
            need_cl = end;
        return ex_set_update(v, end, need_cl, head, !run);
    }

    start = s_ent.size;

    /* What the file owns today, at cluster granularity (a file with no
     * clusters yet owns none: it grows from here). */
    first = s_ent.clus;
    last = 0u;
    have = 0u;
    if (first >= 2u) {
        c = first;
        for (;;) {
            uint32_t nx;

            have += v->spc;
            last = c;
            nx = fat_next(v, c);
            if (nx < 2u)
                break;
            if (have > v->nclus * v->spc)
                return FERR(10);             /* looped chain */
            c = nx;
        }
    }

    /* Grow the chain FIRST (an interruption here leaks clusters, which fsck
     * recovers; the file keeps its previous, valid size until the commit). */
    need = (start + len + 511u) / 512u;
    if (need > have) {
        uint32_t extra = (need - have + v->spc - 1u) / v->spc;
        uint32_t k;

        if (last >= 2u && !at_end(fs_target_fat_raw))
            return FERR(10);                 /* read error / broken chain */

        for (k = 0; k < extra; k++) {
            uint32_t nc = alloc_clus(v);

            if (nc < 2u)
                return FERR(11);             /* volume full */
            if (fat_set(v, nc, eoc(v)) != FS_OK)
                return FERR(12);
            if (last >= 2u) {
                if (fat_set(v, last, nc) != FS_OK)
                    return FERR(12);
            } else {
                first = nc;
            }
            last = nc;
            for (i = 0; i < v->spc; i++)
                if (sec_zero(v, clus_lba(v, nc) + i) != FS_OK)
                    return FERR(13);
        }
        fsi_note(v, last, 1u);
    }

    if (write_range(v, first, 0, start, data, len, 1) != FS_OK)
        return FS_ERR_IO;                    /* 31..34 */

    /* Commit: the new size, and the first cluster when the file had none (a
     * zero-length file owns no clusters until its first append). Both live in
     * the same dirent sector: +20 is the FAT32 high word, +26 the low one. */
    if (v->rd(v->base + s_size_lba, 1u, sec) != 0)
        return FERR(15);
    if (s_ent.clus < 2u) {
        uint8_t *b = (uint8_t *)sec;

        b[s_size_off - 8u] = (uint8_t)(first >> 16);
        b[s_size_off - 7u] = (uint8_t)(first >> 24);
        b[s_size_off - 2u] = (uint8_t)first;
        b[s_size_off - 1u] = (uint8_t)(first >> 8);
    }
    sec[s_size_off / 4u] = start + len;
    if (v->wr(v->base + s_size_lba, 1u, sec) != 0)
        return FERR(16);
    s_sec_vol = 0;                           /* cached sectors are stale */
    return FS_OK;
}

int fs_target_file_patch(const char *path, uint32_t off, const void *data,
                         uint32_t len)
{
    const vol_t *v;
    int r;

    if (path == 0 || (data == 0 && len > 0))
        return FS_ERR_ARG;
    if (len == 0u)
        return FS_OK;
    r = resolve(path, &v);
    if (r != 0 || s_ent.is_dir)
        return fs_target_err = 61, FS_ERR_OPEN;
    if (v->type == T_EXFAT ? !ex_writable(v) : v->wr == 0)
        return fs_target_err = 62, FS_ERR_UNSUPPORTED;
    /* A patch never changes the file's size: it must land inside what the
     * file already owns, which is what makes it a single-sector commit. */
    if (off > s_ent.size || len > s_ent.size - off)
        return fs_target_err = 63, FS_ERR_ARG;
    if (s_ent.clus < 2u)
        return FERR(64);
    if (write_range(v, s_ent.clus, v->type == T_EXFAT && s_ent.contig, off,
                    data, len, 0) != FS_OK)
        return FS_ERR_IO;
    s_sec_vol = 0;
    return FS_OK;
}

/* fs.h whole-file entry points: the target backend implements them on the
 * primitives above (only one backend is linked, so the host's own versions
 * never clash). */
int fs_append(const char *path, const void *buf, uint32_t len)
{
    return fs_target_file_append(path, buf, len);
}

int fs_patch(const char *path, uint32_t off, const void *buf, uint32_t len)
{
    return fs_target_file_patch(path, off, buf, len);
}

int fs_truncate(const char *path)
{
    int r = fs_target_file_rewrite(path, "", 0u);

    if (r != FS_OK)
        return r;
    return FS_OK;
}

/* ---- whole-file helpers (fs.h): size by path + first-boot creation ------ */

int fs_size_file(const char *path, unsigned long *out)
{
    const vol_t *v;

    if (path == 0 || out == 0)
        return FS_ERR_ARG;
    /* resolve() fills s_ent and needs no read handle, so this works while
     * all four are held by playback (the log rotation probe). */
    if (resolve(path, &v) != 0 || s_ent.is_dir)
        return FS_ERR_OPEN;
    *out = s_ent.size;
    return FS_OK;
}

int fs_ensure_file(const char *path, uint32_t bytes, const char *template_text)
{
    const vol_t *v;
    unsigned n;
    int r;

    if (path == 0)
        return FS_ERR_ARG;
    /* By path, not through a read handle: with all four handles busy, or a
     * read error on the way, the old probe took an existing file for
     * missing and wrote the template over it (favorites, EQ, pairing). */
    r = resolve(path, &v);
    if (r == 0)
        return s_ent.is_dir ? FS_ERR_OPEN : FS_OK;  /* exists: never touched */
    if (r != FS_ERR_OPEN || !walk_ended())
        return FS_ERR_IO;              /* not known to be missing */
    if (fs_target_file_create(path, bytes) != FS_OK)
        return FS_ERR_IO;
    if (template_text != 0 && template_text[0] != '\0') {
        n = (unsigned)strlen(template_text);
        if (fs_target_file_rewrite(path, template_text, n) != FS_OK)
            return FS_ERR_IO;
    }
    return FS_OK;
}

int fs_target_file_extent(const char *path, uint32_t *lba0, uint32_t *nsec,
                          fs_block_read_t *rd)
{
    const vol_t *v;
    uint32_t c, n, secs;

    if (path == 0 || resolve(path, &v) != 0 || s_ent.is_dir ||
        s_ent.clus < 2u || s_ent.size == 0u)
        return -1;
    secs = (s_ent.size + 511u) / 512u;
    c = s_ent.clus;
    if (!s_ent.contig)
        for (n = v->spc; n < secs; n += v->spc) {
            uint32_t nx = fat_next(v, c);

            if (nx != c + 1u)
                return -2;              /* fragmented: not raw-readable */
            c = nx;
        }
    *lba0 = v->base + clus_lba(v, s_ent.clus);
    *nsec = secs;
    *rd = v->rd;
    return 0;
}

int fs_target_file_sectors(const char *path, uint32_t *lba, unsigned max)
{
    const vol_t *v;
    uint32_t c, secs;
    unsigned i;

    /* exFAT is fine here: the crash path rewrites data sectors in place and
     * never touches the entry set, so ValidDataLength stays as stored. */
    if (path == 0 || lba == 0 || resolve(path, &v) != 0 || s_ent.is_dir ||
        v->wr == 0 || s_ent.clus < 2u)
        return 0;
    secs = (s_ent.size + 511u) / 512u;
    c = s_ent.clus;
    for (i = 0; i < max && i < secs; i++) {
        if (i > 0u && i % v->spc == 0u) {
            c = s_ent.contig ? c + 1u : fat_next(v, c);
            if (c < 2u)
                break;
        }
        lba[i] = v->base + clus_lba(v, c) + i % v->spc;
    }
    return (int)i;
}
