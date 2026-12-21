/*
 * gb_host.c -- run the gb overlay on a PC (tests).
 *
 *   gb_host ROM FRAMES OUT.ppm [KEYS@FRAME ...] [@KEYFILE]
 *
 * Env SAV_IN loads cart RAM before the game starts (as the AP does) and
 * SAV_OUT dumps it after the run; STA_IN / STA_OUT do the same with the
 * suspend block (header checked as game_ap.c does). @KEYFILE reads more KEYS@FRAME lines.
 *
 * Feeds the ROM through a stdio codec_io (standing in for the file ring),
 * emulates FRAMES frames as fast as possible, and writes the last frame as a
 * 160x144 RGB PPM (for GAME_FB_RGB565) or greyscale PGM (for legacy 2-bit).
 * Optional KEYS@FRAME presses the JOYPAD_* bits KEYS (hex) for 5 frames starting at FRAME.
 * Build: cc -DOVL_HOST -Ifirmware -Ifirmware/player -Ifirmware/ovl/gb
 *        firmware/ovl/gb/tests/gb_host.c firmware/ovl/gb/ovl_gb.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ovl_abi.h"

void gb_host_run(ovl_game_ctl_t *ctl, const ovl_svc_t *svc);
extern const uint16_t *const gb_host_fb16;
extern uint8_t *const gb_host_cram;
uint8_t *gb_host_st(void);

static FILE *s_f;
static ovl_game_ctl_t s_ctl;
#define MAX_PRESS 4096
static long s_frames, s_press_at[MAX_PRESS];
static unsigned s_press_keys[MAX_PRESS];
static int s_npress;
static uint32_t s_clock;

static long h_read(void *c, void *b, long n) { (void)c; return (long)fread(b, 1, (size_t)n, s_f); }
static long h_seek(void *c, long o) { (void)c; return fseek(s_f, o, SEEK_SET) == 0 ? o : -1; }
static long h_tell(void *c) { (void)c; return ftell(s_f); }
static long h_size(void *c)
{
    long p = ftell(s_f), n;

    (void)c;
    fseek(s_f, 0, SEEK_END);
    n = ftell(s_f);
    fseek(s_f, p, SEEK_SET);
    return n;
}
static void h_close(void *c) { (void)c; }
static codec_io_t s_io = { 0, h_read, h_seek, h_tell, h_size, h_close };

void gb_host_idle(void)
{
    const char *p = getenv("SAV_IN");
    FILE *f;

    if (s_ctl.state != GAME_ST_READY || s_ctl.go)
        return;
    if (p && (f = fopen(p, "rb")) != 0) {
        printf("save in: %ld bytes\n",
               (long)fread(gb_host_cram, 1, s_ctl.cram_size, f));
        fclose(f);
    }
    p = getenv("STA_IN");
    if (p && (f = fopen(p, "rb")) != 0) {
        uint32_t hdr[GAME_ST_HDR];

        if (fread(hdr, 1, sizeof hdr, f) == sizeof hdr && hdr[0] == GAME_ST_MAGIC &&
            hdr[1] == s_ctl.st_size && hdr[2] == s_ctl.cram_size) {
            size_t rest = s_ctl.st_size - sizeof hdr;

            printf("state in: %ld bytes\n",
                   (long)fread(gb_host_st() + sizeof hdr, 1, rest, f));
            s_ctl.restore = 1;
        } else
            printf("state in: header rejected\n");
        fclose(f);
    }
    s_ctl.go = 1;
}

static void add_press(const char *a)
{
    unsigned k;
    long at;

    if (s_npress < MAX_PRESS && sscanf(a, "%x@%ld", &k, &at) == 2) {
        s_press_keys[s_npress] = k;
        s_press_at[s_npress++] = at;
    }
}

static codec_io_t *io_open(void) { return &s_io; }
static void io_close(codec_io_t *io) { (void)io; }

/* Fake cycle clock: each call advances a whole frame, so pacing never
 * waits; the frame hook below drives keys and the stop condition. */
static uint32_t now(void)
{
    long f = (long)s_ctl.frame;
    unsigned k = 0;
    int i;

    for (i = 0; i < s_npress; i++)
        if (f >= s_press_at[i] && f < s_press_at[i] + 5)
            k |= s_press_keys[i];
    s_ctl.keys = k;
    if (f >= s_frames)
        s_ctl.quit = 1;
    s_clock += 3348540u;
    return s_clock;
}

int main(int argc, char **argv)
{
    static const ovl_svc_t svc = { OVL_ABI, io_open, io_close, now };
    FILE *o;
    clock_t t0;
    int i, x, y;

    if (argc < 4)
        return 2;
    s_f = fopen(argv[1], "rb");
    if (!s_f)
        return 2;
    s_frames = atol(argv[2]);
    for (i = 4; i < argc; i++) {
        if (argv[i][0] == '@') {
            char line[64];
            FILE *kf = fopen(argv[i] + 1, "r");

            while (kf && fgets(line, sizeof line, kf))
                add_press(line);
            if (kf)
                fclose(kf);
        } else
            add_press(argv[i]);
    }
    t0 = clock();
    gb_host_run(&s_ctl, &svc);
    printf("state %u error %u frames %u title '%s' cram %u misses %u fmt %u (%.2f s)\n",
           s_ctl.state, s_ctl.error, s_ctl.frame, s_ctl.title, s_ctl.cram_size,
           s_ctl.misses, s_ctl.fb_fmt, (double)(clock() - t0) / CLOCKS_PER_SEC);
    if (getenv("SAV_OUT") && s_ctl.cram_size) {
        FILE *sf = fopen(getenv("SAV_OUT"), "wb");

        fwrite(gb_host_cram, 1, s_ctl.cram_size, sf);
        fclose(sf);
    }
    if (getenv("STA_OUT") && s_ctl.state == GAME_ST_DONE) {
        FILE *sf = fopen(getenv("STA_OUT"), "wb");
        uint32_t *hdr = (uint32_t *)gb_host_st();

        hdr[0] = GAME_ST_MAGIC;
        hdr[1] = s_ctl.st_size;
        hdr[2] = s_ctl.cram_size;
        fwrite(hdr, 1, s_ctl.st_size, sf);
        fclose(sf);
    }
    o = fopen(argv[3], "wb");
    if (!o)
        return 1;
    if (s_ctl.fb_fmt == GAME_FB_RGB565) {
        const uint16_t *fb = gb_host_fb16;

        fprintf(o, "P6\n160 144\n255\n");
        for (y = 0; y < 144; y++)
            for (x = 0; x < 160; x++) {
                uint16_t p = fb[y * 160 + x];
                unsigned r = (p >> 11) & 0x1Fu;
                unsigned g = (p >> 5) & 0x3Fu;
                unsigned b = p & 0x1Fu;

                fputc((int)((r << 3) | (r >> 2)), o);
                fputc((int)((g << 2) | (g >> 4)), o);
                fputc((int)((b << 3) | (b >> 2)), o);
            }
    } else {
        const uint8_t *fb = (const uint8_t *)gb_host_fb16;

        fprintf(o, "P5\n160 144\n255\n");
        for (y = 0; y < 144; y++)
            for (x = 0; x < 160; x++) {
                unsigned v = (fb[y * 40 + x / 4] >> (6 - 2 * (x & 3))) & 3u;
                fputc(255 - (int)v * 85, o);
            }
    }
    fclose(o);
    return s_ctl.state == GAME_ST_DONE ? 0 : 1;
}
