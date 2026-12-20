/*
 * art_embed.c — the cover embedded in the track (FLAC PICTURE block),
 * decoded on the device to a 112x112 RGB565 thumbnail (see art_embed.h).
 *
 * The FLAC metadata is walked block by block; the first front-cover picture
 * (type 3) wins, else the first JPEG picture. A lookup only finds the
 * picture and reads its JPEG headers; the decode runs in slices from the AP
 * loop afterwards (art_jpg.c), so a track change never waits for it.
 */
#include <string.h>

#include "art_embed.h"
#include "fs.h"
#include "jpeg_small.h"
#ifdef BOARD_AP30
#include "../startup/apx.h"     /* AP30: the JPEG decoder runs from aerogel.apx */
#include "art_png.h"            /* AP30: PNG covers (cache + Core B), apx too */
#include "art_jpg.h"            /* AP30: JPEG covers decoded in slices */
#include "fs_target.h"          /* AP30: fs_target_mount_gen */
#define ART_JPG_READY() apx_ok()
#else
#define ART_JPG_READY() 1
#endif

/* 4-byte aligned: the card reads/writes it in whole sectors (ARTCACHE). */
static uint16_t s_img[ART_EMBED_SIDE * ART_EMBED_SIDE] __attribute__((aligned(4)));
static int s_ok;

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
           (uint32_t)p[2] << 8 | p[3];
}

static int read_exact(fs_file_t *f, void *buf, uint32_t n)
{
    return fs_read(f, buf, n) == (long)n ? 0 : -1;
}

/* Kind of the picture the finders chose (art_embed.h ART_PIC_*). */
static int s_kind;

/* Offset + length of the chosen JPEG/PNG inside the file; -1 = none. */
static int find_picture(fs_file_t *f, uint32_t *off, uint32_t *len)
{
    uint8_t h[8];
    uint32_t pos = 4, best_off = 0, best_len = 0;
    int best_front = 0, blocks, png;

    if (read_exact(f, h, 4) != 0 || memcmp(h, "fLaC", 4) != 0)
        return -1;
    for (blocks = 0; blocks < 64; blocks++) {
        uint32_t blen, type;
        int last;

        if (fs_seek(f, (long)pos) != (long)pos || read_exact(f, h, 4) != 0)
            break;
        last = (h[0] & 0x80) != 0;
        type = h[0] & 0x7Fu;
        blen = (uint32_t)h[1] << 16 | (uint32_t)h[2] << 8 | h[3];
        pos += 4;
        if (type == 6u && blen >= 32u) {         /* PICTURE */
            uint8_t mime[16];
            uint32_t ptype, mlen, dlen, p = pos;

            if (read_exact(f, h, 8) != 0)
                break;
            ptype = be32(h);
            mlen = be32(h + 4);
            p += 8;
            if (mlen < sizeof mime && read_exact(f, mime, mlen) == 0) {
                mime[mlen] = '\0';
                p += mlen;
                if (fs_seek(f, (long)p) == (long)p && read_exact(f, h, 4) == 0) {
                    p += 4 + be32(h) + 16;       /* description, w/h/depth/colors */
                    if (fs_seek(f, (long)p) == (long)p &&
                        read_exact(f, h, 4) == 0) {
                        dlen = be32(h);
                        p += 4;
                        png = strcmp((char *)mime, "image/png") == 0;
                        if ((png || strcmp((char *)mime, "image/jpeg") == 0 ||
                             strcmp((char *)mime, "image/jpg") == 0) &&
                            dlen > 0u && p + dlen <= pos + blen &&
                            (best_len == 0u || (ptype == 3u && !best_front))) {
                            best_off = p;
                            best_len = dlen;
                            best_front = ptype == 3u;
                            s_kind = png ? ART_PIC_PNG : ART_PIC_JPEG;
                        }
                    }
                }
            }
        }
        pos += blen;
        if (last || best_front)
            break;
    }
    if (best_len == 0u)
        return -1;
    *off = best_off;
    *len = best_len;
    return 0;
}

static uint32_t ss32(const uint8_t *p)          /* ID3 synchsafe */
{
    return (uint32_t)p[0] << 21 | (uint32_t)p[1] << 14 | (uint32_t)p[2] << 7 | p[3];
}

/* Cover from an ID3v2.2/2.3/2.4 tag at `base` (PIC / APIC frame): the first
 * front cover (type 3) wins, else the first JPEG or PNG. */
static int find_id3_picture(fs_file_t *f, uint32_t base, uint32_t *off,
                            uint32_t *len)
{
    uint8_t h[10], b[96];
    uint32_t pos, end, best_off = 0, best_len = 0, hl;
    int ver, best_front = 0, frames;

    if (fs_seek(f, (long)base) != (long)base || read_exact(f, h, 10) != 0 ||
        memcmp(h, "ID3", 3) != 0 || h[3] < 2 || h[3] > 4 || (h[5] & 0xC0))
        return -1;
    ver = h[3];
    hl = ver == 2 ? 6u : 10u;                    /* v2.2: 3-byte id + size */
    end = base + 10 + ss32(h + 6);
    for (pos = base + 10, frames = 0; pos + hl <= end && frames < 128; frames++) {
        uint32_t fsz, body;
        int pic;

        if (fs_seek(f, (long)pos) != (long)pos || read_exact(f, h, hl) != 0 ||
            h[0] == 0)
            break;
        if (ver == 2) {
            fsz = (uint32_t)h[3] << 16 | (uint32_t)h[4] << 8 | h[5];
            pic = memcmp(h, "PIC", 3) == 0;
        } else {
            fsz = ver == 4 ? ss32(h + 4) : be32(h + 4);
            pic = memcmp(h, "APIC", 4) == 0 && h[9] == 0;
        }
        body = pos + hl;
        if (fsz > end - body)
            break;
        if (pic && fsz > 6u) {
            uint32_t n = fsz < sizeof b ? fsz : sizeof b, i = 1;
            int enc, jpeg, png;

            if (read_exact(f, b, n) != 0)
                break;
            enc = b[0];
            if (ver == 2) {                      /* 3-char image format */
                png = (b[1] | 0x20) == 'p' && (b[2] | 0x20) == 'n';
                jpeg = (b[1] | 0x20) == 'j';
                i = 3;                           /* picture type is b[4] */
            } else {
                while (i < n && b[i])
                    i++;
                jpeg = i >= 5u && (memcmp(b + i - 4, "jpeg", 4) == 0 ||
                                   memcmp(b + i - 3, "jpg", 3) == 0);
                png = i >= 4u && memcmp(b + i - 3, "png", 3) == 0;
            }
            if (i + 2u < n) {
                int ptype = b[i + 1];

                i += 2;                          /* NUL + picture type */
                if (enc == 1 || enc == 2) {      /* UTF-16 description */
                    while (i + 1u < n && (b[i] || b[i + 1]))
                        i += 2;
                    i += 2;
                } else {
                    while (i < n && b[i])
                        i++;
                    i += 1;
                }
                if ((jpeg || png) && i < n && i < fsz &&
                    (best_len == 0u || (ptype == 3 && !best_front))) {
                    best_off = body + i;
                    best_len = fsz - i;
                    best_front = ptype == 3;
                    s_kind = png ? ART_PIC_PNG : ART_PIC_JPEG;
                }
            }
        }
        pos = body + fsz;
        if (best_front)
            break;
    }
    if (best_len == 0u)
        return -1;
    *off = best_off;
    *len = best_len;
    return 0;
}

/* Where the ID3v2 tag of an MP3/DSF/DFF starts; -1 = none. */
static long id3_base(fs_file_t *f, int dff)
{
    uint8_t h[28];
    uint32_t pos;
    int n;

    if (fs_seek(f, 0) != 0 || read_exact(f, h, 28) != 0)
        return -1;
    if (memcmp(h, "ID3", 3) == 0)
        return 0;
    if (!dff && memcmp(h, "DSD ", 4) == 0)       /* DSF metadata pointer */
        return (h[20] | h[21] << 8 | h[22] << 16 | (uint32_t)h[23] << 24) &&
               !(h[24] | h[25] | h[26] | h[27])
                   ? (long)(h[20] | h[21] << 8 | h[22] << 16 |
                            (uint32_t)h[23] << 24)
                   : -1;
    if (!dff || memcmp(h, "FRM8", 4) != 0)
        return -1;
    for (pos = 16, n = 0; n < 32; n++) {        /* DSDIFF top-level chunks */
        uint32_t sz;

        if (fs_seek(f, (long)pos) != (long)pos || read_exact(f, h, 12) != 0 ||
            (h[4] | h[5] | h[6] | h[7]))
            return -1;
        sz = be32(h + 8);
        if (memcmp(h, "ID3 ", 4) == 0)
            return (long)(pos + 12);
        if (pos + 12u + sz < pos)
            return -1;
        pos += 12u + sz + (sz & 1u);
    }
    return -1;
}

static int has_ext(const char *path, const char *ext)
{
    size_t n = strlen(path), e = strlen(ext), i;

    if (n < e)
        return 0;
    for (i = 0; i < e; i++) {
        char c = path[n - e + i];

        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
        if (c != ext[i])
            return 0;
    }
    return 1;
}

static const char *s_track;     /* the track of art_embed_load()        */

/* Decode [off, off+len) of an open file (`path`); closes it. A PNG goes to
 * the cover cache / Core B decoder (art_png.c, in aerogel.apx), a JPEG to
 * the cover cache or the decode in slices (art_jpg.c). 0 = shown now,
 * 1 = decoding, < 0 = none. */
static int decode_from(fs_file_t *f, const char *path, uint32_t off, uint32_t len)
{
    int rc = JPG_ERR_DATA;

    if (s_kind == ART_PIC_PNG) {
        fs_close(f);
#ifdef BOARD_AP30
        if (ART_JPG_READY())
            rc = art_png_get(path, off, len, s_img);
#endif
        s_ok = rc == 0;
        return s_ok ? 0 : -1;
    }
#ifdef BOARD_AP30
    if (ART_JPG_READY())
        rc = art_jpg_start(f, s_track, off, len, s_img);
#endif
    fs_close(f);
    s_ok = rc == 0;                     /* from the cover cache */
    return rc;
}

uint32_t art_embed_sig;

/* The track's own cover (FLAC PICTURE / ID3 PIC/APIC, JPEG or PNG): the file,
 * open, with *off and *len set and s_kind; NULL = none. */
static fs_file_t *locate(const char *path, uint32_t *off, uint32_t *len)
{
    fs_file_t *f;
    int flac = has_ext(path, ".flac"), dff = has_ext(path, ".dff"), rc;
    long base;

    art_embed_sig = 0;
    if (!flac && !dff && !has_ext(path, ".dsf") && !has_ext(path, ".mp3"))
        return 0;
    f = fs_open_read(path);
    if (f == 0)
        return 0;
    s_kind = 0;
    if (flac) {
        rc = find_picture(f, off, len);
    } else {
        base = id3_base(f, dff);
        rc = base < 0 ? -1 : find_id3_picture(f, (uint32_t)base, off, len);
    }
    if (rc != 0) {
        fs_close(f);
        return 0;
    }
    if (s_kind == ART_PIC_PNG) {         /* see art_embed.h */
        base = (long)(*off + *len / 2u);
        if (fs_seek(f, base) == base)
            (void)read_exact(f, &art_embed_sig, 4);
    }
    return f;
}

int art_embed_locate(const char *path, uint32_t *off, uint32_t *len)
{
    fs_file_t *f = path != 0 ? locate(path, off, len) : 0;

    if (f == 0)
        return -1;
    fs_close(f);
    return s_kind;
}

uint16_t *art_embed_buf(void)
{
    s_ok = 0;                    /* the caller overwrites the shown cover */
#ifdef BOARD_AP30
    art_jpg_cancel();            /* and any decode into it */
#endif
    return s_img;
}

static int load_embedded(const char *path)
{
    uint32_t off, len;
    fs_file_t *f = locate(path, &off, &len);

    return f != 0 ? decode_from(f, path, off, len) : -1;
}

/* Fallback: cover / folder .jpg / .png next to the track (untagged albums,
 * or a cover the tag does not carry). Each name that is not there costs a
 * scan of the whole folder, four per track: 0.65 s per track change in a
 * folder of 400 tracks without covers on a microSD. The folder where none
 * was found (FNV of its path, and the mount: a PC may add one over USB)
 * is skipped until another folder is searched. A file that is there but
 * could not be opened (all handles busy) is not taken for "none". */
#ifdef BOARD_AP30
static uint32_t s_none_dir, s_none_gen;
#endif

static int load_folder(const char *path)
{
    static const char *const k_names[] = { "cover.jpg", "folder.jpg",
                                           "cover.png", "folder.png" };
    char p[256];
    size_t d = strlen(path);
    unsigned i;
    int busy = 0;
#ifdef BOARD_AP30
    uint32_t h = 2166136261u;
#endif

    while (d > 0 && path[d - 1] != '/')
        d--;
#ifdef BOARD_AP30
    for (i = 0; i < d; i++)
        h = (h ^ (uint8_t)path[i]) * 16777619u;
    if (h == s_none_dir && s_none_gen == fs_target_mount_gen)
        return -1;
#endif
    for (i = 0; i < sizeof k_names / sizeof k_names[0]; i++) {
        size_t n = strlen(k_names[i]);
        unsigned long sz;
        fs_file_t *f;

        if (d == 0 || d + n + 1 > sizeof p)
            return -1;
        memcpy(p, path, d);
        memcpy(p + d, k_names[i], n + 1);
        if (fs_size_file(p, &sz) != FS_OK)
            continue;                   /* not there (no handle needed) */
        f = fs_open_read(p);
        busy |= f == 0;
        s_kind = i >= 2u ? ART_PIC_PNG : ART_PIC_JPEG;
        if (f != 0 && decode_from(f, p, 0, 0x7FFFFFFFu) >= 0)
            return s_ok ? 0 : 1;
    }
#ifdef BOARD_AP30
    if (!busy) {
        s_none_dir = h;
        s_none_gen = fs_target_mount_gen;
    }
#endif
    (void)busy;
    return -1;
}

int art_embed_load(const char *path)
{
    int rc;

    s_ok = 0;
    if (path == 0)
        return -1;
#ifdef BOARD_AP30
    /* A JPEG thumbnail decoded (or being decoded) for this very track. */
    rc = ART_JPG_READY() ? art_jpg_ready(path) : 0;
    if (rc != 0) {
        s_ok = rc == 1;
        return rc - 1;
    }
#endif
    s_track = path;
    rc = load_embedded(path);
    return rc >= 0 ? (s_ok ? 0 : 1) : load_folder(path);
}

void art_embed_clear(void)
{
    s_ok = 0;
}

int art_embed_ok(void)
{
    return s_ok;
}

const uint16_t *art_embed_pixels(void)
{
    return s_ok ? s_img : 0;
}
