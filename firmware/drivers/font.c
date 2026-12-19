/*
 * font.c -- ReChord clean-room bitmap font renderer.
 *
 * Pure integer pixel blitting into a caller-supplied RGB565 surface
 * (font_surface_t). No globals, no hardware access: the display driver
 * hands it the framebuffer, the host tests hand it plain arrays.
 */

#include <stddef.h>
#include <string.h>

#include "font.h"
#include "font12.h"

/* Glyph table, generated from our own designs (see tools/gen_font8x8.py). */
extern const uint8_t font8x8_data[FONT_GLYPH_COUNT][FONT_CELL_H];

const uint8_t *font_glyph(uint8_t ch)
{
    if (ch < FONT_FIRST_CODE || ch > FONT_LAST_CODE) {
        ch = (uint8_t)'?';   /* replacement glyph for control/8-bit codes */
    }
    return font8x8_data[ch - FONT_FIRST_CODE];
}

/* ---- UTF-8 (AP30 field report: every non-ASCII letter drew as '?') ------
 *
 * Text is UTF-8 everywhere (FAT long names via put_utf8, Vorbis comments).
 * U+00A0..U+017F (Latin-1 + Latin Extended-A: French, Spanish, German,
 * Nordic, Polish, Czech, ...) draw as the ASCII base glyph with an accent
 * drawn on top; a few typographic marks map to their ASCII look-alikes.
 * Anything else draws ONE '?' per character (not one per byte). A broken
 * sequence (e.g. a byte-truncated name) draws nothing. */

/* U+00A0..U+017F: the ASCII base glyph, and the accent drawn on top (1 grave,
 * 2 acute, 3 circumflex, 4 tilde, 5 diaeresis, 6 ring, 7 caron, 8 cedilla/
 * ogonek, 9 macron, 10 breve, 11 dot above), two accents per byte, the even
 * code point in the low nibble. Generated from Unicode NFD decompositions. */
static const char latin_base[0x180 - 0xA0] = {
    ' ', '!', 'c', 'L', 'o', 'Y', '|', 'S', '"', 'c', 'a', '<',
    '-', '-', 'R', '-', 'o', '+', '2', '3', '\'', 'u', 'P', '.',
    ',', '1', 'o', '>', '4', '2', '4', '?', 'A', 'A', 'A', 'A',
    'A', 'A', 'A', 'C', 'E', 'E', 'E', 'E', 'I', 'I', 'I', 'I',
    'D', 'N', 'O', 'O', 'O', 'O', 'O', 'x', 'O', 'U', 'U', 'U',
    'U', 'Y', 'P', 'B', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'c',
    'e', 'e', 'e', 'e', 'i', 'i', 'i', 'i', 'd', 'n', 'o', 'o',
    'o', 'o', 'o', '/', 'o', 'u', 'u', 'u', 'u', 'y', 'p', 'y',
    'A', 'a', 'A', 'a', 'A', 'a', 'C', 'c', 'C', 'c', 'C', 'c',
    'C', 'c', 'D', 'd', 'D', 'd', 'E', 'e', 'E', 'e', 'E', 'e',
    'E', 'e', 'E', 'e', 'G', 'g', 'G', 'g', 'G', 'g', 'G', 'g',
    'H', 'h', 'H', 'h', 'I', 'i', 'I', 'i', 'I', 'i', 'I', 'i',
    'I', 'i', 'J', 'j', 'J', 'j', 'K', 'k', 'k', 'L', 'l', 'L',
    'l', 'L', 'l', 'L', 'l', 'L', 'l', 'N', 'n', 'N', 'n', 'N',
    'n', 'n', 'N', 'n', 'O', 'o', 'O', 'o', 'O', 'o', 'O', 'o',
    'R', 'r', 'R', 'r', 'R', 'r', 'S', 's', 'S', 's', 'S', 's',
    'S', 's', 'T', 't', 'T', 't', 'T', 't', 'U', 'u', 'U', 'u',
    'U', 'u', 'U', 'u', 'U', 'u', 'U', 'u', 'W', 'w', 'Y', 'y',
    'Y', 'Z', 'z', 'Z', 'z', 'Z', 'z', 'f',
};
static const uint8_t latin_accent[(0x180 - 0xA0) / 2] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x21, 0x43, 0x65, 0x80, 0x21, 0x53, 0x21, 0x53,
    0x40, 0x21, 0x43, 0x05, 0x10, 0x32, 0x25, 0x00, 0x21, 0x43, 0x65, 0x80,
    0x21, 0x53, 0x21, 0x53, 0x40, 0x21, 0x43, 0x05, 0x10, 0x32, 0x25, 0x50,
    0x99, 0xAA, 0x88, 0x22, 0x33, 0xBB, 0x77, 0x77, 0x00, 0x99, 0xAA, 0xBB,
    0x88, 0x77, 0x33, 0xAA, 0xBB, 0x88, 0x33, 0x00, 0x44, 0x99, 0xAA, 0x88,
    0x0B, 0x00, 0x33, 0x88, 0x20, 0x82, 0x78, 0x07, 0x00, 0x20, 0x82, 0x78,
    0x07, 0x00, 0x99, 0xAA, 0x22, 0x00, 0x22, 0x88, 0x77, 0x22, 0x33, 0x88,
    0x77, 0x88, 0x77, 0x00, 0x44, 0x99, 0xAA, 0x66, 0x22, 0x88, 0x33, 0x33,
    0x25, 0xB2, 0x7B, 0x07,
};

/* Two rows above the letter; cedilla is the one mark below. */
static const uint8_t accent_rows[12][2] = {
    { 0x00, 0x00 }, { 0x40, 0x20 }, { 0x10, 0x20 }, { 0x20, 0x50 },
    { 0x68, 0xB0 }, { 0x50, 0x00 }, { 0x20, 0x20 }, { 0x50, 0x20 },
    { 0x00, 0x00 }, { 0x70, 0x00 }, { 0x48, 0x30 }, { 0x20, 0x00 },
};

static const uint8_t glyph_inf[8] = { 0x00, 0x00, 0x6C, 0x92, 0x92, 0x6C, 0x00, 0x00 };
/* U+26A1 high voltage: the charging mark beside the battery. */
static const uint8_t glyph_bolt[8] = { 0x18, 0x30, 0x60, 0xF8, 0x30, 0x60, 0x80, 0x00 };
/* Title-row symbols (font.h FONT_SYM_*). The speaker sits at the right of
 * its cell so the waves cell reads as one icon: <  <)  <))  <))). */
static const uint8_t glyph_spk[8]  = { 0x02, 0x06, 0x3E, 0x3E, 0x3E, 0x3E, 0x06, 0x02 };
static const uint8_t glyph_bt[8]   = { 0x10, 0x18, 0x54, 0x38, 0x38, 0x54, 0x18, 0x10 };
static const uint8_t glyph_mute[8] = { 0x00, 0x00, 0x44, 0x28, 0x10, 0x28, 0x44, 0x00 };
static const uint8_t wave_arc[3][8] = {               /* inner, middle, outer */
    { 0x00, 0x00, 0x80, 0x40, 0x40, 0x80, 0x00, 0x00 },
    { 0x00, 0x20, 0x10, 0x10, 0x10, 0x10, 0x20, 0x00 },
    { 0x08, 0x04, 0x02, 0x02, 0x02, 0x02, 0x04, 0x08 },   /* col 7 kept clear */
};

int font_sym8(uint32_t cp, uint8_t g[8])
{
    int r;

    if (cp == FONT_SYM_SPK || cp == FONT_SYM_BT || cp == FONT_SYM_MUTE) {
        memcpy(g, cp == FONT_SYM_SPK ? glyph_spk : cp == FONT_SYM_BT ? glyph_bt
                                                                    : glyph_mute, 8);
        return 1;
    }
    if (cp >= FONT_SYM_WAVE1 && cp < FONT_SYM_WAVE1 + 3u) {
        unsigned n = cp - FONT_SYM_WAVE1;              /* 0..2: arcs 1..3 */

        for (r = 0; r < 8; r++)
            g[r] = (uint8_t)(wave_arc[0][r] | (n >= 1 ? wave_arc[1][r] : 0) |
                             (n >= 2 ? wave_arc[2][r] : 0));
        return 1;
    }
    if (cp >= FONT_SYM_BATT && cp < FONT_SYM_BATT + 22u) {
        /* 16 px battery: outline cols 0..13, nub cols 14..15 (rows 3..4),
         * fill cols 2..1+level on rows 3..4. */
        unsigned level = (cp - FONT_SYM_BATT) >> 1, right = cp & 1u;
        uint16_t fill = (uint16_t)(((1u << level) - 1u) << (14u - level));

        for (r = 0; r < 8; r++) {
            uint16_t b = r == 1 || r == 6 ? 0xFFFCu
                       : r == 2 || r == 5 ? 0x8004u
                       : r == 3 || r == 4 ? (uint16_t)(0x8007u | fill) : 0u;

            g[r] = (uint8_t)(right ? b : b >> 8);
        }
        return 1;
    }
    return 0;
}

uint32_t font_utf8_next(const char **ps)
{
    const unsigned char *s = (const unsigned char *)*ps;
    uint32_t c = *s++;
    int n = 0;

    if (c >= 0xF0u && c < 0xF8u) { c &= 0x07u; n = 3; }
    else if (c >= 0xE0u) { c &= 0x0Fu; n = 2; }
    else if (c >= 0xC0u) { c &= 0x1Fu; n = 1; }
    else if (c >= 0x80u) { c = 0xFFFFFFFFu; }       /* stray continuation */
    while (n-- > 0) {
        if ((*s & 0xC0u) != 0x80u) {
            c = 0xFFFFFFFFu;                         /* broken sequence    */
            break;
        }
        c = (c << 6) | (*s++ & 0x3Fu);
    }
    *ps = (const char *)s;
    return c;
}

/* Cells = THEME_FONT_W units: 8x8 = one per character; 12 px font =
 * 6 px half-width units (a CJK character is 2). */
static int cp_cells(uint32_t cp)
{
    int a;

    if (cp == 0xFFFFFFFFu)
        return 0;
    if (!g_font12)
        return 1;
    if (font12_skip(cp))
        return 0;                       /* a Hebrew point: not drawn */
    a = font12_advance(cp);
    if (a == 0)
        a = font12_advance('?');
    return (a + 5) / 6;
}

int font_cells(const char *s)
{
    int n = 0;

    if (s == NULL)
        return 0;
    while (*s != '\0')
        n += cp_cells(font_utf8_next(&s));
    return n;
}

int font_fit(const char *s, int max_cells)
{
    const char *p = s;
    int n = 0;

    if (s == NULL)
        return 0;
    while (*p != '\0') {
        const char *q = p;
        int c = cp_cells(font_utf8_next(&q));

        if (n + c > max_cells)
            break;
        n += c;
        p = q;
    }
    return (int)(p - s);
}

/* Glyph for one code point into g[8]; 0 = draw nothing. */
static int glyph_cp(uint32_t c, uint8_t g[FONT_CELL_H])
{
    unsigned acc = 0;
    int r;

    if (c == 0xFFFFFFFFu)
        return 0;
    if (c == 0x221Eu) {                                  /* infinity        */
        memcpy(g, glyph_inf, FONT_CELL_H);
        return 1;
    }
    if (c == 0x26A1u) {                                  /* charging bolt   */
        memcpy(g, glyph_bolt, FONT_CELL_H);
        return 1;
    }
    if (font_sym8(c, g))                                 /* title symbols   */
        return 1;
    if (c >= 0xA0u && c < 0x180u) {
        unsigned i = c - 0xA0u;

        c = (uint8_t)latin_base[i];
        acc = (latin_accent[i / 2u] >> (i % 2u * 4u)) & 0x0Fu;
    } else if (c == 0x2018u || c == 0x2019u || c == 0x201Au || c == 0x2032u) {
        c = '\'';
    } else if (c == 0x201Cu || c == 0x201Du || c == 0x201Eu || c == 0x2033u) {
        c = '"';
    } else if (c >= 0x2010u && c <= 0x2015u) {
        c = '-';
    } else if (c == 0x2026u) {
        c = '.';
    } else if (c == 0x2022u) {
        c = '*';
    } else if (c >= 0x80u) {
        c = '?';
    }
    memcpy(g, font_glyph((uint8_t)c), FONT_CELL_H);
    if (acc == 0 || acc > 11)
        return 1;
    if (acc == 8) {                                     /* mark below      */
        g[7] |= 0x20;
        return 1;
    }
    if (c == 'i' || c == 'j') {
        g[0] = 0;                                       /* dotless first   */
    } else if (g[0] != 0) {                             /* tall: squash    */
        uint8_t t[7];                                   /* rows 0,1,3,4,6  */

        memcpy(t, g, 7);
        g[2] = t[0]; g[3] = t[1]; g[4] = t[3]; g[5] = t[4]; g[6] = t[6];
    }
    for (r = 0; r < 2; r++)
        g[r] = accent_rows[acc][r];
    return 1;
}

int font_glyph_next(const char **ps, uint8_t g[FONT_CELL_H])
{
    if ((unsigned char)**ps < 0x80u) {
        memcpy(g, font_glyph((uint8_t)*(*ps)++), FONT_CELL_H);
        return 1;
    }
    return glyph_cp(font_utf8_next(ps), g);
}

void font_draw_text(const font_surface_t *dst, int x, int y,
                    const char *s, uint16_t fg, uint16_t bg)
{
    int pen;   /* pen position of the current cell, in pixels */
    uint8_t gb[FONT_CELL_H];

    if (dst == NULL || dst->fb == NULL || s == NULL) {
        return;
    }
    if (g_font12) {
        font12_draw_text(dst, x, y, s, fg, bg);
        return;
    }

    for (pen = x; *s != '\0'; ) {
        const uint8_t *glyph = gb;
        int row;

        if ((unsigned char)*s < 0x80u) {
            glyph = font_glyph((uint8_t)*s++);
        } else if (!glyph_cp(font_utf8_next(&s), gb)) {
            continue;
        }

        /* Early-out: a cell fully outside the clip box writes nothing. */
        if (pen + FONT_CELL_W <= 0 || pen >= dst->w ||
            y + FONT_CELL_H <= 0 || y >= dst->h) {
            pen += FONT_CELL_W;
            continue;
        }

        for (row = 0; row < FONT_CELL_H; row++) {
            uint8_t bits = glyph[row];
            int py = y + row;
            int col;

            if (py < 0 || py >= dst->h) {
                continue;   /* row clipped: skip whole row */
            }
            for (col = 0; col < FONT_CELL_W; col++) {
                int px = pen + col;
                if (px < 0 || px >= dst->w) {
                    continue;   /* column clipped */
                }
                dst->fb[py * dst->pitch_px + px] =
                    (bits & (uint8_t)(0x80u >> col)) ? fg : bg;
            }
        }
        pen += FONT_CELL_W;
    }
}
