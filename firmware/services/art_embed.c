/*
 * art_embed.c — the cover embedded in the track (FLAC PICTURE block),
 * decoded on the device to a 112x112 RGB565 thumbnail (see art_embed.h).
 *
 * The FLAC metadata is walked block by block; the first front-cover picture
 * (type 3) wins, else the first JPEG picture. The JPEG streams through
 * jpeg_small in sector-aligned reads; fs_read() already runs the audio pump
 * after every read, and the loop below pumps every 256 MCUs as well.
 */
#include <string.h>

#include "art_embed.h"
#include "fs.h"
#include "jpeg_small.h"
#ifdef BOARD_AP30
#include "../startup/apx.h"     /* AP30: the JPEG decoder runs from aerogel.apx */
#include "art_png.h"            /* AP30: PNG covers (cache + Core B), apx too */
#define ART_JPG_READY() apx_ok()
#else
#define ART_JPG_READY() 1
#endif

/* 4-byte aligned: the card reads/writes it in whole sectors (ARTCACHE). */
static uint16_t s_img[ART_EMBED_SIDE * ART_EMBED_SIDE] __attribute__((aligned(4)));
static int s_ok;

typedef struct {
    fs_file_t *f;
    uint32_t pos;                /* file offset of the next read */
    uint32_t left;               /* picture bytes still to hand out */
} src_t;

static int pic_read(void *user, uint8_t *buf, int n)
{
    src_t *s = (src_t *)user;
    uint32_t want = (uint32_t)n;
    uint32_t head = s->pos & 511u;
    long got;

    if (s->left == 0u)
        return 0;
    if (head != 0u && want > 512u - head)
        want = 512u - head;      /* align once: the rest is multi-block */
    if (want > s->left)
        want = s->left;
    got = fs_read(s->f, buf, want);
    if (got <= 0)
        return 0;
    s->pos += (uint32_t)got;
    s->left -= (uint32_t)got;
    return (int)got;
}

static void pump(void)
{
    if (fs_pump != 0)
        fs_pump();
}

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

/* Decode [off, off+len) of an open file (`path`); closes it. A PNG goes to
 * the cover cache / Core B decoder (art_png.c, in aerogel.apx). */
static int decode_from(fs_file_t *f, const char *path, uint32_t off, uint32_t len)
{
    src_t s;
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
    if (ART_JPG_READY() && fs_seek(f, (long)off) == (long)off) {
        s.f = f;
        s.pos = off;
        s.left = len;
        rc = jpg_begin(pic_read, &s, s_img, ART_EMBED_SIDE);
        while (rc == JPG_MORE) {
            rc = jpg_step(256);
            pump();
        }
    }
    fs_close(f);
    s_ok = rc == JPG_OK;
    return s_ok ? 0 : rc;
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
    return s_img;
}

static int load_embedded(const char *path)
{
    uint32_t off, len;
    fs_file_t *f = locate(path, &off, &len);

    return f != 0 ? decode_from(f, path, off, len) : -1;
}

/* Fallback: cover / folder .jpg / .png next to the track (untagged albums,
 * or a cover the tag does not carry). */
static int load_folder(const char *path)
{
    static const char *const k_names[] = { "cover.jpg", "folder.jpg",
                                           "cover.png", "folder.png" };
    char p[256];
    size_t d = strlen(path);
    unsigned i;

    while (d > 0 && path[d - 1] != '/')
        d--;
    for (i = 0; i < sizeof k_names / sizeof k_names[0]; i++) {
        size_t n = strlen(k_names[i]);
        fs_file_t *f;

        if (d == 0 || d + n + 1 > sizeof p)
            return -1;
        memcpy(p, path, d);
        memcpy(p + d, k_names[i], n + 1);
        f = fs_open_read(p);
        s_kind = i >= 2u ? ART_PIC_PNG : ART_PIC_JPEG;
        if (f != 0 && decode_from(f, p, 0, 0x7FFFFFFFu) == 0)
            return 0;
    }
    return -1;
}

int art_embed_load(const char *path)
{
    s_ok = 0;
    if (path == 0)
        return -1;
    if (load_embedded(path) == 0)
        return 0;
    return load_folder(path);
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
