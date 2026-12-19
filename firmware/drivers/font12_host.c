/*
 * font12_host.c -- font12.h for the host tests: no FONT12.BIN, so font.c
 * keeps the built-in 8x8 font, as on a card without the file. (font12.c
 * reads the file's sectors through fs_target, which the host tests lack.)
 */
#include "font12.h"

unsigned char g_font12;

int font12_advance(uint32_t cp)
{
    (void)cp;
    return 0;
}

int font12_skip(uint32_t cp)
{
    (void)cp;
    return 0;
}

void font12_draw_text(const font_surface_t *dst, int x, int y,
                      const char *s, uint16_t fg, uint16_t bg)
{
    (void)dst; (void)x; (void)y; (void)s; (void)fg; (void)bg;
}
