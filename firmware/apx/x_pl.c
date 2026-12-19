/*
 * x_pl.c -- playlists, bookmarks and the context items of Quick settings
 * (see x_pl.h). Runs from aerogel.apx.
 *
 * Bookmarks reuse the playlist screens and files: one M3U per book in
 * /SD/Bookmarks, each entry preceded by VLC's "#EXTVLCOPT:start-time=<s>"
 * (so a PC player opens it at the same place).
 *
 * Files are read a line at a time through a 256-byte window (there is no RAM
 * for a whole playlist); edits other than "add" stream the file through
 * /.rechord/pl.tmp and back, so the original never grows during an edit.
 */
#include <stdio.h>
#include <string.h>

#include "x_pl.h"
#include "drivers/display.h"
#include "drivers/font.h"
#include "drivers/panel_io.h"
#include "services/fs.h"
#include "services/fs_target.h"
#include "services/log.h"
#include "services/scratch.h"
#include "services/library_extras.h"
#include "services/media_scan.h"
#include "player/player.h"
#include "player/playlist.h"
#include "ui/theme.h"
#include "ui/screens/screens.h"

#define PL_LINE   256
#define PL_BYTES  65536u                /* new playlists are pre-sized */
#define PL_TMP    "/Internal/.rechord/pl.tmp"
#define PL_REDO   "/Internal/.rechord/pl.redo"  /* non-empty: copy PL_TMP there */
#define PL_LISTS  24
#define PL_MARK   16                    /* an offset kept every 16 entries */
#define PL_MARKS  (PLAYLIST_MAX / PL_MARK)
#define PL_PATH   208
#define BM_DIR    "/SD/Bookmarks"
#define BM_OFF    "/Internal/.rechord/bm.off"  /* non-empty = feature off */
#define BM_OPT    "#EXTVLCOPT:start-time="

static unsigned char s_bm;              /* the list screens show bookmarks */
static unsigned char s_pick;            /* 1: choosing where to add */
#define LBM       (s_bm && !s_pick)     /* the book list (picking = playlists) */
#define LIST_DIR  (LBM ? BM_DIR : PL_DIR)
#define FIRST     (LBM ? 0 : 1)         /* playlists: row 0 = "+ New playlist" */

/* "#EXTVLCOPT:start-time=754" -> 754; -1 for any other line. */
static long bm_secs(const char *s)
{
    long v = 0;

    if (strncmp(s, BM_OPT, sizeof BM_OPT - 1) != 0)
        return -1;
    for (s += sizeof BM_OPT - 1; *s >= '0' && *s <= '9'; s++)
        v = v * 10 + (*s - '0');
    return v;
}

/* 754 -> "12:34", 4000 -> "1:06:40". */
static void bm_time(long s, char *out, int cap)
{
    if (s >= 3600)
        snprintf(out, (size_t)cap, "%ld:%02ld:%02ld", s / 3600, s / 60 % 60, s % 60);
    else
        snprintf(out, (size_t)cap, "%ld:%02ld", s / 60, s % 60);
}

/* ---- small helpers -------------------------------------------------------- */

/* "dir/Name.ext" -> "Name" into out. */
static void base_noext(const char *p, char *out, int cap)
{
    const char *b = strrchr(p, '/'), *dot;
    int n;

    b = b ? b + 1 : p;
    dot = strrchr(b, '.');
    n = dot && dot > b ? (int)(dot - b) : (int)strlen(b);
    if (n > cap - 1)
        n = cap - 1;
    memcpy(out, b, (size_t)n);
    out[n] = '\0';
}

static void toast(const char *msg)
{
    int w = font_cells(msg) * THEME_FONT_W + 24;
    int x = (DISPLAY_W - w) / 2, y = DISPLAY_H / 2 - 16;

    display_fill_rect(x, y, x + w - 1, y + 31, THEME_COLOR_FG);
    display_fill_rect(x + 2, y + 2, x + w - 3, y + 29, THEME_COLOR_BG);
    display_draw_text(x + 12, y + 16 - THEME_FONT_H / 2, msg, THEME_COLOR_FG,
                      THEME_COLOR_BG);
    display_flush_rows(y, y + 31);
    panel_io_delay_ms(900);
    ui_invalidate_all();
}

static void title_bar(const char *title, const char *right)
{
    display_clear(THEME_COLOR_BG);
    display_fill_rect(0, 0, DISPLAY_W - 1, THEME_TITLE_H - 1, THEME_COLOR_TITLE_BG);
    display_draw_text(THEME_PAD, THEME_TITLE_TEXT_Y + THEME_TEXT_YOFF, title,
                      THEME_COLOR_ACCENT, THEME_COLOR_TITLE_BG);
    display_fill_rect(0, THEME_TITLE_H - 1, DISPLAY_W - 1, THEME_TITLE_H - 1,
                      THEME_COLOR_FG);
    if (right)
        display_draw_text(DISPLAY_W - THEME_PAD - THEME_TEXT_W(font_cells(right)),
                          THEME_TITLE_TEXT_Y + THEME_TEXT_YOFF, right,
                          THEME_COLOR_DIM, THEME_COLOR_TITLE_BG);
}

/* ---- reading -------------------------------------------------------------- */

typedef struct {
    fs_file_t *f;
    long off;                           /* file offset of buf[pos] */
    int len, pos;
    int cut;                            /* a line was longer than the window */
    char buf[PL_LINE];
} rd_t;

static int rd_open(rd_t *r, const char *path, long off)
{
    r->f = fs_open_read(path);
    r->len = r->pos = r->cut = 0;
    r->off = off;
    if (r->f == 0)
        return -1;
    if (off > 0 && fs_seek(r->f, off) != off) {
        fs_close(r->f);
        r->f = 0;
        return -1;
    }
    return 0;
}

/* Next line without its CR/LF (cut at cap - 1). Length, or -1 at the end. */
static int rd_line(rd_t *r, char *out, int cap)
{
    int n = 0, any = 0;

    for (;;) {
        char ch;

        if (r->pos >= r->len) {
            long g = fs_read(r->f, r->buf, sizeof r->buf);

            if (g <= 0) {
                out[n] = '\0';
                return any ? n : -1;
            }
            r->len = (int)g;
            r->pos = 0;
        }
        ch = r->buf[r->pos++];
        r->off++;
        any = 1;
        if (ch == '\n')
            break;
        if (ch != '\r') {
            if (n < cap - 1)
                out[n++] = ch;
            else
                r->cut = 1;
        }
    }
    out[n] = '\0';
    return n;
}

/* An entry line: not empty, not a #comment (a UTF-8 BOM is skipped). */
static const char *entry_of(const char *s)
{
    if ((unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB &&
        (unsigned char)s[2] == 0xBF)
        s += 3;
    while (*s == ' ' || *s == '\t')
        s++;
    return (*s == '\0' || *s == '#') ? 0 : s;
}

/* Drop "." and ".." segments of an absolute path, in place. */
static void norm(char *p)
{
    char *w = p, *r = p;

    while (*r) {
        char *seg = r + 1, *e = strchr(seg, '/');
        size_t n = e ? (size_t)(e - seg) : strlen(seg);

        if (n == 0 || (n == 1 && seg[0] == '.')) {
            /* skip */
        } else if (n == 2 && seg[0] == '.' && seg[1] == '.') {
            while (w > p && *--w != '/')
                ;
        } else {
            *w++ = '/';
            memmove(w, seg, n);
            w += n;
        }
        r = seg + n;
    }
    *w = '\0';
}

static int hexv(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
         : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* A playlist line -> "/SD/..." path. Absolute paths (with or without a
 * drive letter, "\" or "/"), file:// URLs and paths relative to the
 * playlist's folder are all understood. */
static int to_dev(const char *pl, const char *e, char *out, int cap)
{
    char t[PL_LINE];
    int n = 0, url = 0, i;
    const char *slash;

    if (strncmp(e, "file://", 7) == 0) {
        e += 7;
        url = 1;
    }
    while (*e && n < PL_LINE - 1) {
        char c = *e++;

        if (url && c == '%' && hexv(e[0]) >= 0 && hexv(e[1]) >= 0) {
            c = (char)(hexv(e[0]) * 16 + hexv(e[1]));
            e += 2;
        }
        t[n++] = c == '\\' ? '/' : c;
    }
    while (n > 0 && (t[n - 1] == ' ' || t[n - 1] == '\t'))
        n--;
    t[n] = '\0';
    i = (t[0] && t[1] == ':') ? 2 : 0;      /* "E:/Music/..." */
    if (t[i] == '/') {
        if (strncmp(t + i, "/SD/", 4) == 0)
            i += 3;
        else if (url && t[i + 1] && t[i + 2] == ':')
            i += 3;                          /* file:///E:/... */
        if ((int)strlen(t + i) + 4 > cap)
            return -1;
        snprintf(out, (size_t)cap, "/SD%s", t + i);
    } else {
        slash = strrchr(pl, '/');
        if (slash == 0 || (int)(slash - pl) + n + 2 > cap)
            return -1;
        memcpy(out, pl, (size_t)(slash - pl) + 1);
        strcpy(out + (slash - pl) + 1, t);
    }
    norm(out);
    return 0;
}

/* Count entries, noting every PL_MARK-th entry's offset when marks != 0. */
static int pl_scan(const char *path, uint32_t *marks)
{
    rd_t r;
    char line[PL_LINE];
    int n = 0;
    long at = 0;                        /* start of this entry's lines */

    if (rd_open(&r, path, 0) != 0)
        return -1;
    for (;;) {
        if (rd_line(&r, line, sizeof line) < 0)
            break;
        if (!entry_of(line))
            continue;
        if (marks && n % PL_MARK == 0 && n / PL_MARK < PL_MARKS)
            marks[n / PL_MARK] = (uint32_t)at;
        at = r.off;                     /* comment lines after belong to the next */
        if (++n >= PLAYLIST_MAX)
            break;
    }
    fs_close(r.f);
    return n;
}

/* Entry `i` (0-based) as the raw line, starting from `marks` if given. */
static int pl_entry(const char *path, const uint32_t *marks, int i, char *line)
{
    rd_t r;
    int k = 0;

    if (marks) {
        k = (i / PL_MARK) * PL_MARK;
        if (rd_open(&r, path, (long)marks[i / PL_MARK]) != 0)
            return -1;
    } else if (rd_open(&r, path, 0) != 0) {
        return -1;
    }
    while (rd_line(&r, line, PL_LINE) >= 0) {
        const char *e = entry_of(line);

        if (!e)
            continue;
        if (k++ == i) {
            memmove(line, e, strlen(e) + 1);
            fs_close(r.f);
            return 0;
        }
    }
    fs_close(r.f);
    return -1;
}

/* ---- playback --------------------------------------------------------------- */

static char s_qpath[PL_PATH];          /* the playing playlist */

int x_pl_resolve(uint16_t idx, char *path, int cap)
{
    char line[PL_LINE];

    if (pl_entry(s_qpath, 0, idx & 0x7FFF, line) != 0)
        return -1;
    return to_dev(s_qpath, line, path, cap);
}

int x_pl_play_file(const char *path, int start)
{
    uint16_t *list;
    int n, i, rc;

    n = pl_scan(path, 0);
    if (n <= 0 || start >= n || strlen(path) >= sizeof s_qpath)
        return PLAYER_ERR;
    list = (uint16_t *)scratch_claim(SCRATCH_OWNER_INDEX);
    if (list == 0)
        return PLAYER_ERR;
    for (i = 0; i < n; i++)
        list[i] = (uint16_t)(BROWSER_FOLDER_TAG | (unsigned)i);
    strcpy(s_qpath, path);
    g_pl_queue = 1;
    player_set_queue_source(PLAYER_QUEUE_FOLDER, "", -1);
    rc = player_play_list(list, n, start);
    scratch_release(SCRATCH_OWNER_INDEX);
    log_printf("pl: play %s from %d of %d rc %d", path, start, n, rc);
    return rc;
}

static void play_and_show(const char *path, int start)
{
    track_info_t ti;

    if (x_pl_play_file(path, start) != PLAYER_OK) {
        toast("Cannot play this track");
        return;
    }
    player_screen_set_status(NULL);
    if (player_get_track(&ti) == PLAYER_OK)
        player_screen_set_track(ti.title, ti.duration_ms > 0
                                              ? (uint32_t)(ti.duration_ms / 1000) : 0);
    ui_push_screen(&player_screen);
}

/* ---- editing ------------------------------------------------------------------ */

#define OP_REMOVE 0
#define OP_DOWN   1                     /* swap entries a and a + 1 */
#define OP_NAME   2                     /* header -> "#PLAYLIST:" s_kb */

static char s_kb[29];                   /* keyboard text */

/* The header lines a rename replaces (a UTF-8 BOM is dropped too). */
static int is_head(const char *t)
{
    if ((unsigned char)t[0] == 0xEF && (unsigned char)t[1] == 0xBB &&
        (unsigned char)t[2] == 0xBF)
        t += 3;
    return strncmp(t, "#EXTM3U", 7) == 0 || strncmp(t, "#PLAYLIST:", 10) == 0;
}

static int out_put(char *ob, int *on, const char *s)
{
    int n = (int)strlen(s);

    if (*on + n + 1 > 512) {
        if (fs_append(PL_TMP, ob, (uint32_t)*on) != FS_OK)
            return -1;
        *on = 0;
    }
    memcpy(ob + *on, s, (size_t)n);
    *on += n;
    ob[(*on)++] = '\n';
    return 0;
}

/* Copy src -> dst (dst truncated first, once src is open: with every
 * handle busy it used to be emptied all the same) in 512-byte pieces. */
static int copy_file(const char *src, const char *dst)
{
    char b[512];
    fs_file_t *f = fs_open_read(src);
    long g;
    int rc;

    if (f == 0)
        return -1;
    rc = fs_truncate(dst);
    while (rc == FS_OK && (g = fs_read(f, b, sizeof b)) > 0)
        rc = fs_append(dst, b, (uint32_t)g);
    fs_close(f);
    return rc;
}

/* The copy over the playlist is a truncate and then appends: a power cut in
 * it left the playlist empty or cut. PL_REDO names the playlist (one in-place
 * store, after PL_TMP holds the whole new text) until the copy is done, and
 * pl_finish() redoes a copy that was cut short: the copy only appends, so a
 * playlist shorter than PL_TMP is one it did not finish. */
static int pl_copy(const char *path)
{
    if (fs_ensure_file(PL_REDO, 512, 0) != FS_OK ||
        fs_store_file(PL_REDO, path, (uint32_t)strlen(path)) != FS_OK ||
        copy_file(PL_TMP, path) != FS_OK)
        return -1;
    (void)fs_truncate(PL_REDO);
    return 0;
}

static void pl_finish(void)
{
    char path[PL_PATH];
    unsigned long want = 0, have = 0;

    if (fs_load_file(PL_REDO, path, sizeof path) <= 0)
        return;
    if (fs_size_file(PL_TMP, &want) == FS_OK &&
        fs_size_file(path, &have) == FS_OK && have < want &&
        copy_file(PL_TMP, path) != FS_OK)
        return;                         /* tried again next time */
    (void)fs_truncate(PL_REDO);
}

/* Remove entry a, or swap entries a and a + 1. An "#EXTINF" line travels
 * with the entry after it. */
static int pl_edit(const char *path, int op, int a)
{
    rd_t r;
    char line[PL_LINE], pend[PL_LINE], held[2][PL_LINE], ob[512];
    int k = 0, on = 0, rc = 0, have = 0;

    (void)fs_truncate(PL_REDO);          /* PL_TMP is about to change */
    if (fs_ensure_file(PL_TMP, PL_BYTES, 0) != FS_OK || fs_truncate(PL_TMP) != FS_OK ||
        rd_open(&r, path, 0) != 0)
        return -1;
    pend[0] = '\0';
    if (op == OP_NAME) {
        strcpy(line, "#PLAYLIST:");
        strcpy(line + 10, s_kb);
        rc = out_put(ob, &on, "#EXTM3U");
        if (rc == 0)
            rc = out_put(ob, &on, line);
        a = -1;
    }
    while (rc == 0 && rd_line(&r, line, sizeof line) >= 0) {
        if (!entry_of(line)) {
            if (strncmp(line, "#EXTINF", 7) == 0 || bm_secs(line) >= 0) {
                size_t pn = strlen(pend);   /* both may precede one entry */

                if (pn == 0)
                    strcpy(pend, line);
                else if (pn + strlen(line) + 2 <= sizeof pend)
                    snprintf(pend + pn, sizeof pend - pn, "\n%s", line);
                else
                    rc = -1;            /* would drop a line: refuse */
            }
            else if (op != OP_NAME || !is_head(line))
                rc = out_put(ob, &on, line);
            continue;
        }
        if (k == a) {                    /* removed, or held for the swap */
            if (op == OP_DOWN) {
                strcpy(held[0], pend);
                strcpy(held[1], line);
                have = 1;
            }
        } else {
            if (pend[0])
                rc = out_put(ob, &on, pend);
            if (rc == 0)
                rc = out_put(ob, &on, line);
            if (rc == 0 && have && k == a + 1) {
                if (held[0][0])
                    rc = out_put(ob, &on, held[0]);
                if (rc == 0)
                    rc = out_put(ob, &on, held[1]);
                have = 0;
            }
        }
        pend[0] = '\0';
        k++;
    }
    fs_close(r.f);
    /* The file is rewritten from what was read: a line cut at the window
     * (a long path or title, easy with UTF-8) would be cut in the user's
     * own playlist too. Leave the file as it is instead. */
    if (r.cut)
        rc = -1;
    if (rc == 0 && have) {               /* the last entry moved "down" */
        if (held[0][0])
            rc = out_put(ob, &on, held[0]);
        if (rc == 0)
            rc = out_put(ob, &on, held[1]);
    }
    if (rc == 0 && on > 0 && fs_append(PL_TMP, ob, (uint32_t)on) != FS_OK)
        rc = -1;
    if (rc == 0)
        rc = pl_copy(path);
    log_printf("pl: edit %d %d rc %d", op, a, rc);
    return rc;
}

/* Append dev (a "/SD/..." path) as an entry relative to the playlist. */
static int pl_add(const char *pl, const char *dev)
{
    char e[PL_LINE + 2];
    const char *p = pl, *q = dev;
    int n = 0, ups = 0;
    unsigned long size = 0;

    /* common leading folders */
    while (*p && *p == *q) {
        if (*p == '/')
            n = (int)(q - dev) + 1;
        p++, q++;
    }
    for (p = pl + n; *p; p++)
        if (*p == '/')
            ups++;
    e[0] = '\0';
    if (fs_size_file(pl, &size) == FS_OK && size > 0) {
        fs_file_t *f = fs_open_read(pl);
        char last = '\n';

        if (f && fs_seek(f, (long)size - 1) == (long)size - 1)
            (void)fs_read(f, &last, 1);
        fs_close(f);
        if (last != '\n')
            strcpy(e, "\n");
    } else {
        strcpy(e, "#EXTM3U\n");
    }
    {
        size_t k = strlen(e), m = strlen(dev + n);

        if (k + (size_t)ups * 3u + m + 2u > sizeof e)
            return -1;
        while (ups-- > 0) {
            memcpy(e + k, "../", 3);
            k += 3;
        }
        memcpy(e + k, dev + n, m);
        k += m;
        e[k++] = '\n';
        e[k] = '\0';
    }
    n = fs_append(pl, e, (uint32_t)strlen(e));
    log_printf("pl: add rc %d", n);
    return n == FS_OK ? 0 : -1;
}

/* "/SD/Playlists/<s_kb>.m3u8", named inside too. An empty (deleted) file
 * of that name is reused. 0, -2 when the name is taken, else -1. */
static int pl_new(char *out)
{
    char head[48];
    unsigned long size = 1;

    snprintf(out, PL_PATH, PL_DIR "/%s.m3u8", s_kb);
    snprintf(head, sizeof head, "#EXTM3U\n#PLAYLIST:%s\n", s_kb);
    (void)fs_target_mkdir(PL_DIR);
    if (fs_size_file(out, &size) != FS_OK)
        return fs_ensure_file(out, PL_BYTES, head) == FS_OK ? 0 : -1;
    if (size != 0)
        return -2;
    return fs_append(out, head, (uint32_t)strlen(head)) == FS_OK ? 0 : -1;
}

/* "Playlist N": the first N not in use. */
static void pl_default(void)
{
    char path[PL_PATH];
    int i;

    for (i = 1; i < 100; i++) {
        unsigned long size = 0;

        snprintf(s_kb, sizeof s_kb, "Playlist %d", i);
        snprintf(path, sizeof path, PL_DIR "/%s.m3u8", s_kb);
        if (fs_size_file(path, &size) != FS_OK || size == 0)
            return;
    }
}

/* Display name: "#PLAYLIST:" in the first lines, else the file name. */
static void pl_name(const char *path, char *out, int cap)
{
    rd_t r;
    char line[PL_LINE];
    int k;

    base_noext(path, out, cap);
    if (rd_open(&r, path, 0) != 0)
        return;
    for (k = 0; k < 4 && rd_line(&r, line, sizeof line) >= 0; k++)
        if (strncmp(line, "#PLAYLIST:", 10) == 0 && line[10]) {
            snprintf(out, (size_t)cap, "%s", line + 10);
            break;
        }
    fs_close(r.f);
}

/* ---- on-screen keyboard --------------------------------------------------- */

static const char k_keys[4][11] = {
    "ABCDEFGHIJ", "KLMNOPQRST", "UVWXYZ-'&!", "0123456789"
};
static const char *const k_act[4] = { "aA", "Space", "Del", "Done" };
static const unsigned char k_a0[5] = { 0, 2, 6, 8, 10 };
static int s_kn, s_kr, s_kc, s_klow;
static const char *s_ktitle;
static void (*s_kdone)(void);

static int kb_act(int c)
{
    int a = 0;

    while (c >= k_a0[a + 1])
        a++;
    return a;
}

static void kb_draw(void)
{
    int top = THEME_MENU_TOP + 34, cw = DISPLAY_W / 10;
    int ch = (DISPLAY_H - top) / 5, r, c;
    char t[32];

    title_bar(s_ktitle, 0);
    {
        int y0 = THEME_MENU_TOP + 4, y1 = THEME_MENU_TOP + 28;
        int x1 = DISPLAY_W - THEME_PAD;

        /* the name being typed, in a box, with a block cursor after it */
        display_fill_rect(THEME_PAD, y0, x1, y1, THEME_COLOR_FG);
        display_fill_rect(THEME_PAD + 1, y0 + 1, x1 - 1, y1 - 1, THEME_COLOR_BG);
        display_draw_text(THEME_PAD + 4, y0 + (y1 - y0 + 1 - THEME_FONT_H) / 2,
                          s_kb, THEME_COLOR_FG, THEME_COLOR_BG);
        r = THEME_PAD + 4 + THEME_TEXT_W(font_cells(s_kb));
        display_fill_rect(r, y0 + 4, r + THEME_FONT_W - 1, y1 - 4,
                          THEME_COLOR_FG);
    }
    for (r = 0; r < 5; r++)
        for (c = 0; c < 10; c++) {
            int x0 = c * cw, w = cw, sel;
            const char *lab = t;

            if (r == 4) {
                int a = kb_act(c);

                if (c != k_a0[a])
                    continue;
                x0 = k_a0[a] * cw;
                w = (k_a0[a + 1] - k_a0[a]) * cw;
                lab = k_act[a];
                sel = s_kr == 4 && kb_act(s_kc) == a;
            } else {
                t[0] = k_keys[r][c];
                if (s_klow && t[0] >= 'A' && t[0] <= 'Z')
                    t[0] |= 32;
                t[1] = '\0';
                sel = s_kr == r && s_kc == c;
            }
            /* focus = inverted cell, like every list (mono-safe) */
            display_fill_rect(x0 + 1, top + r * ch + 1, x0 + w - 2,
                              top + r * ch + ch - 2,
                              sel ? THEME_COLOR_FG : THEME_COLOR_BG);
            display_draw_text(x0 + (w - THEME_TEXT_W(font_cells(lab))) / 2,
                              top + r * ch + (ch - THEME_FONT_H) / 2, lab,
                              sel ? THEME_COLOR_BG : THEME_COLOR_FG,
                              sel ? THEME_COLOR_FG : THEME_COLOR_BG);
        }
}

static void kb_put(char ch)
{
    if (s_kn < (int)sizeof s_kb - 1) {
        s_kb[s_kn++] = ch;
        s_kb[s_kn] = '\0';
    }
}

static void kb_event(const input_event_t *ev)
{
    if (ev->kind == INPUT_LONG || ev->kind == INPUT_RELEASE)
        return;
    switch (ev->type) {
    case KEY_UP:
        s_kr = (s_kr + 4) % 5;
        break;
    case KEY_DOWN:
        s_kr = (s_kr + 1) % 5;
        break;
    case KEY_LEFT:
    case KEY_RIGHT: {
        int d = ev->type == KEY_LEFT ? -1 : 1;

        if (s_kr == 4)
            s_kc = k_a0[(kb_act(s_kc) + 4 + d) % 4];
        else
            s_kc = (s_kc + 10 + d) % 10;
        break;
    }
    case KEY_SELECT:
        if (s_kr < 4) {
            char ch = k_keys[s_kr][s_kc];

            kb_put(s_klow && ch >= 'A' && ch <= 'Z' ? (char)(ch | 32) : ch);
            if (s_kn == 1)
                s_klow = 1;             /* capital first, then lower case */
        } else {
            int a = kb_act(s_kc);

            if (a == 0)
                s_klow = !s_klow;
            else if (a == 1)
                kb_put(' ');
            else if (a == 2 && s_kn > 0)
                s_kb[--s_kn] = '\0';
            else if (a == 3) {
                while (s_kn > 0 && s_kb[s_kn - 1] == ' ')
                    s_kb[--s_kn] = '\0';   /* trailing spaces */
                if (s_kn == 0 || s_kb[0] == ' ') {
                    toast("Type a name");
                    break;
                }
                ui_pop_screen();
                s_kdone();
                return;
            }
        }
        break;
    case KEY_BACK:                      /* B: cancel, nothing saved (Del deletes) */
        ui_pop_screen();
        return;
    default:
        return;
    }
    ui_invalidate_all();
}

const ui_screen_t x_kb_screen = { "keyboard", NULL, NULL, kb_draw, kb_event };

/* Edit s_kb (already holding the starting text); done() runs on Done. */
static void kb_open(const char *title, void (*done)(void))
{
    s_ktitle = title;
    s_kdone = done;
    s_kn = (int)strlen(s_kb);
    s_kr = s_kc = 0;
    s_klow = s_kn > 0;
    if (!ui_push_screen(&x_kb_screen))
        toast("Too many screens open");
}

/* ---- Library > Playlists ------------------------------------------------- */

static uint16_t s_pos[PL_LISTS];        /* listing position in PL_DIR */
static char s_nm[PL_LISTS][32];
static int s_npl;
static menu_view_t s_lv;
static char s_target[PL_PATH];          /* the track being added */
static fs_dirent_t s_ent;

static void pls_scan(void)
{
    uint32_t pos = 0, got = 0, total = 0;

    s_npl = 0;
    do {
        if (fs_list_dir(LIST_DIR, pos, &s_ent, 1, &got, &total) != 0 || got == 0)
            break;
        if (!s_ent.is_dir && s_ent.size > 0 && x_pl_is_playlist(s_ent.name) &&
            s_npl < PL_LISTS) {
            char path[PL_PATH];

            s_pos[s_npl] = (uint16_t)pos;
            snprintf(path, sizeof path, "%s/%s", LIST_DIR, s_ent.name);
            pl_name(path, s_nm[s_npl], sizeof s_nm[0]);
            s_npl++;
        }
        pos++;
    } while (pos < total);
}

static int pls_path(int i, char *out)
{
    uint32_t got = 0, total = 0;

    if (i < 0 || i >= s_npl ||
        fs_list_dir(LIST_DIR, s_pos[i], &s_ent, 1, &got, &total) != 0 || got != 1)
        return -1;
    if (strlen(LIST_DIR) + strlen(s_ent.name) + 2 > PL_PATH)
        return -1;
    snprintf(out, PL_PATH, "%s/%s", LIST_DIR, s_ent.name);
    return 0;
}

static void open_tracks(const char *path);
static void bm_play(int i);
static void q_bookmark(void);

/* Keyboard Done on "+ New playlist": make it, then add or open. */
static void new_done(void)
{
    char path[PL_PATH];
    int rc = pl_new(path);

    if (rc != 0) {
        toast(rc == -2 ? "Name already used" : "Cannot make a playlist");
        return;
    }
    pls_scan();
    if (s_pick) {
        if (pl_add(path, s_target) == 0) {
            toast("Added");
            s_pick = 0;
            ui_pop_screen();            /* back under Quick settings */
            ui_pop_screen();
        } else {
            toast("Could not add");
        }
        return;
    }
    open_tracks(path);
}

static void pls_enter(void)
{
    pl_finish();
    pls_scan();
    if (s_lv.cursor >= s_npl + FIRST)
        menu_view_init(&s_lv);
}

static void pls_draw(void)
{
    int page = menu_page_size(), row;

    title_bar(s_pick ? "Add to playlist" : s_bm ? "Bookmarks" : "Playlists", 0);
    if (LBM && s_npl == 0) {
        display_draw_text(THEME_PAD, THEME_MENU_TOP + 8, "No bookmarks yet.",
                          THEME_COLOR_FG, THEME_COLOR_BG);
        display_draw_text(THEME_PAD, THEME_MENU_TOP + 30, "While a book plays:",
                          THEME_COLOR_DIM, THEME_COLOR_BG);
        display_draw_text(THEME_PAD, THEME_MENU_TOP + 48, "MENU > Add bookmark",
                          THEME_COLOR_DIM, THEME_COLOR_BG);
        return;
    }
    for (row = 0; row < page; row++) {
        int i = s_lv.top + row;

        if (i >= s_npl + FIRST)
            break;
        menu_draw_item(THEME_MENU_TOP + row * THEME_ITEM_H,
                       i < FIRST ? "+ New playlist" : s_nm[i - FIRST], 0,
                       i == s_lv.cursor);
    }
}

static void pls_event(const input_event_t *ev)
{
    char path[PL_PATH];
    int i = s_lv.cursor;

    if (ev->kind == INPUT_LONG || ev->kind == INPUT_RELEASE)
        return;
    switch (ev->type) {
    case KEY_UP:
    case KEY_DOWN:
        menu_view_move(&s_lv, ev->type == KEY_UP ? -1 : 1, s_npl + FIRST,
                       menu_page_size());
        ui_invalidate_all();
        break;
    case KEY_SELECT:
    case KEY_RIGHT:
        if (i < FIRST) {
            pl_default();
            kb_open("Name the playlist", new_done);
            break;
        }
        if (pls_path(i - FIRST, path) != 0) {
            break;
        }
        if (s_pick) {
            if (pl_add(path, s_target) == 0) {
                toast("Added");
                s_pick = 0;
                ui_pop_screen();        /* back under Quick settings */
                ui_pop_screen();
            } else {
                toast("Playlist file is full");
            }
            break;
        }
        open_tracks(path);
        break;
    case KEY_BACK:
    case KEY_LEFT:
        s_pick = 0;
        ui_pop_screen();
        break;
    default:
        break;
    }
}

const ui_screen_t x_pls_screen = { "playlists", pls_enter, NULL, pls_draw, pls_event };

/* ---- one playlist ----------------------------------------------------------- */

static char s_path[PL_PATH], s_title[32];
static int s_n;
static uint32_t s_mark[PL_MARKS];
static menu_view_t s_tv;

static void plt_load(void)
{
    s_n = pl_scan(s_path, s_mark);
    if (s_n < 0)
        s_n = 0;
    if (s_tv.cursor >= s_n)
        s_tv.cursor = s_n > 0 ? s_n - 1 : 0;
    menu_view_move(&s_tv, 0, s_n, menu_page_size());
}

static void open_tracks(const char *path)
{
    strcpy(s_path, path);
    pl_name(path, s_title, sizeof s_title);
    menu_view_init(&s_tv);
    plt_load();
    ui_push_screen(&x_plt_screen);
}

static void plt_enter(void)
{
    plt_load();
}

static void plt_draw(void)
{
    char count[16], line[PL_LINE], name[48], tm[12];
    int page = menu_page_size(), row;
    rd_t r;
    int k;
    long secs = -1;

    snprintf(count, sizeof count, "%d", s_n);
    title_bar(s_title, count);
    if (s_n == 0) {
        display_draw_text(THEME_PAD, THEME_MENU_TOP + 8,
                          s_bm ? "No bookmarks." : "Empty playlist.",
                          THEME_COLOR_FG, THEME_COLOR_BG);
        if (s_bm)
            return;
        display_draw_text(THEME_PAD, THEME_MENU_TOP + 30, "Add tracks: MENU >",
                          THEME_COLOR_DIM, THEME_COLOR_BG);
        display_draw_text(THEME_PAD, THEME_MENU_TOP + 48, "Add to playlist",
                          THEME_COLOR_DIM, THEME_COLOR_BG);
        return;
    }
    /* one pass from the mark before the first visible row */
    k = (s_tv.top / PL_MARK) * PL_MARK;
    if (rd_open(&r, s_path, (long)s_mark[s_tv.top / PL_MARK]) != 0)
        return;
    row = 0;
    while (row < page && rd_line(&r, line, sizeof line) >= 0) {
        const char *e = entry_of(line);
        char dev[PL_PATH];

        if (!e) {
            if (bm_secs(line) >= 0)
                secs = bm_secs(line);
            continue;
        }
        if (k >= s_tv.top) {
            if (to_dev(s_path, e, dev, sizeof dev) == 0)
                base_noext(dev, name, sizeof name);
            else
                base_noext(e, name, sizeof name);
            if (s_bm && secs >= 0)
                bm_time(secs, tm, sizeof tm);
            menu_draw_item(THEME_MENU_TOP + row * THEME_ITEM_H, name,
                           s_bm && secs >= 0 ? tm : 0, k == s_tv.cursor);
            row++;
        }
        secs = -1;
        k++;
    }
    fs_close(r.f);
}

static void plt_event(const input_event_t *ev)
{
    if (ev->kind == INPUT_LONG || ev->kind == INPUT_RELEASE)
        return;
    switch (ev->type) {
    case KEY_UP:
    case KEY_DOWN:
        menu_view_move(&s_tv, ev->type == KEY_UP ? -1 : 1, s_n, menu_page_size());
        ui_invalidate_all();
        break;
    case KEY_SELECT:
    case KEY_RIGHT:
        if (s_n > 0 && s_bm)
            bm_play(s_tv.cursor);
        else if (s_n > 0)
            play_and_show(s_path, s_tv.cursor);
        break;
    case KEY_BACK:
    case KEY_LEFT:
        ui_pop_screen();
        break;
    default:
        break;
    }
}

const ui_screen_t x_plt_screen = { "playlist", plt_enter, NULL, plt_draw, plt_event };

/* ---- Quick settings context items -------------------------------------------- */

static const ui_screen_t *s_under;
static char s_qname[40];
static int s_qok;

static void q_remove(void)
{
    if (pl_edit(s_path, OP_REMOVE, s_tv.cursor) != 0)
        toast("Could not change the playlist");
    plt_load();
    ui_pop_screen();
}

static void q_up(void)
{
    if (s_tv.cursor > 0 && pl_edit(s_path, OP_DOWN, s_tv.cursor - 1) == 0)
        s_tv.cursor--;
    plt_load();
    ui_pop_screen();
}

static void q_down(void)
{
    if (s_tv.cursor + 1 < s_n && pl_edit(s_path, OP_DOWN, s_tv.cursor) == 0)
        s_tv.cursor++;
    plt_load();
    ui_pop_screen();
}

static void q_delete(void)
{
    char path[PL_PATH];

    ui_pop_screen();
    if (pls_path(s_lv.cursor - FIRST, path) == 0 && fs_truncate(path) == FS_OK) {
        toast(LBM ? "Book's bookmarks deleted" : "Playlist deleted");
        pls_scan();
        if (s_lv.cursor >= s_npl + FIRST)
            s_lv.cursor = s_npl + FIRST > 0 ? s_npl + FIRST - 1 : 0;
    }
}

static char s_rpath[PL_PATH];

static void ren_done(void)
{
    if (pl_edit(s_rpath, OP_NAME, 0) != 0) {
        toast("Could not rename");
        return;
    }
    if (strcmp(s_rpath, s_path) == 0)
        snprintf(s_title, sizeof s_title, "%s", s_kb);
    pls_scan();
    toast("Renamed");
}

static void q_rename(void)
{
    ui_pop_screen();                    /* Quick settings */
    if (s_under == &x_plt_screen)
        strcpy(s_rpath, s_path);
    else if (pls_path(s_lv.cursor - FIRST, s_rpath) != 0)
        return;
    pl_name(s_rpath, s_kb, sizeof s_kb);
    kb_open(s_bm ? "Rename book" : "Rename playlist", ren_done);
}

static const char *q_fav_value(void)
{
    return extras_is_favorite(s_target) ? "on" : "off";
}

static void q_fav(void)
{
    int rc = extras_toggle_favorite(s_target);

    log_printf("fav: %d %s", rc, s_target);
    toast(rc < 0 ? "Could not save favourites"
                 : rc ? "Added to favourites" : "Removed from favourites");
}

static void q_add(void)
{
    s_pick = 1;
    menu_view_init(&s_lv);
    if (!ui_push_screen(&x_pls_screen))
        toast("Too many screens open");
}

/* The track the items act on: the row selected in the list under Quick
 * settings, else the one playing. */
static int q_target(void)
{
    track_info_t ti;
    char line[PL_LINE];

    if (s_under == &browser_screen) {
        const browser_state_t *st = browser_screen_state();
        int w = st->cursor - (int)st->win_start;

        if (w >= 0 && w < (int)st->win_count && !st->window[w].is_dir &&
            media_scan_is_audio(st->window[w].name) &&
            strlen(st->path) + strlen(st->window[w].name) + 2 <= sizeof s_target) {
            snprintf(s_target, sizeof s_target, "%s%s%s", st->path,
                     st->path[strlen(st->path) - 1] == '/' ? "" : "/",
                     st->window[w].name);
            return 1;
        }
    } else if (s_under == &library_cat_screen) {
        if (library_cat_selected(s_target, sizeof s_target) == 0)
            return 1;
    } else if (s_under == &x_plt_screen) {
        if (s_n > 0 && pl_entry(s_path, s_mark, s_tv.cursor, line) == 0 &&
            to_dev(s_path, line, s_target, sizeof s_target) == 0)
            return 1;
    }
    if (player_get_track(&ti) == PLAYER_OK && ti.path[0] &&
        strlen(ti.path) < sizeof s_target) {
        strcpy(s_target, ti.path);
        return 1;
    }
    return 0;
}

void x_quick_enter(void)
{
    int d = ui_stack_depth();

    s_under = d >= 2 ? ui_stack_at(d - 2) : 0;
    s_pick = 0;
    s_qok = q_target();
    if (s_qok)
        base_noext(s_target, s_qname, sizeof s_qname);
}

int x_quick_items(menu_item_t *it)
{
    int n = 0;

    int on_list = s_under == &x_pls_screen && s_npl > 0 && s_lv.cursor >= FIRST;

    if (s_under == &x_plt_screen && s_n > 0) {
        it[n++] = (menu_item_t){ s_bm ? "Remove bookmark" : "Remove from playlist",
                                 0, q_remove };
        if (!s_bm) {
            it[n++] = (menu_item_t){ "Move up", 0, q_up };
            it[n++] = (menu_item_t){ "Move down", 0, q_down };
        }
    }
    if (s_under == &x_plt_screen || on_list)
        it[n++] = (menu_item_t){ s_bm ? "Rename book" : "Rename playlist", 0, q_rename };
    if (on_list)
        it[n++] = (menu_item_t){ LBM ? "Delete book" : "Delete playlist", 0, q_delete };
    if (s_qok) {
        it[n++] = (menu_item_t){ "Favourite", q_fav_value, q_fav };
        if (n < 6)
            it[n++] = (menu_item_t){ "Add to playlist", 0, q_add };
    }
    if (n < 6 && x_bm_on() && player_get_state() != PLAYER_STOPPED)
        it[n++] = (menu_item_t){ "Add bookmark", 0, q_bookmark };
    return n;
}

int x_quick_tail(menu_item_t *it)
{
    if (!s_qok)
        return 0;
    it[0] = (menu_item_t){ s_qname, 0, 0 };   /* a long name needs the row */
    return 1;
}

void x_pls_open(void)
{
    s_pick = 0;
    if (s_bm) {                         /* the screens were showing bookmarks */
        s_bm = 0;
        menu_view_init(&s_lv);
    }
    ui_push_screen(&x_pls_screen);
}

/* ---- bookmarks ------------------------------------------------------------- */

static signed char s_bm_off = -1;       /* cached BM_OFF state, -1 = unread */

int x_bm_on(void)
{
    if (s_bm_off < 0) {
        unsigned long size = 0;

        s_bm_off = (signed char)(fs_size_file(BM_OFF, &size) == FS_OK && size > 0);
    }
    return !s_bm_off;
}

const char *x_bm_value(void)
{
    return x_bm_on() ? "On" : "Off";
}

/* Settings > Playback > Bookmarks. Off hides Library > Bookmarks and the
 * Quick settings item; the bookmark files stay on the card. */
void x_bm_toggle(void)
{
    int off = x_bm_on();

    /* the device truncate cannot create a missing file: create it first */
    if (fs_ensure_file(BM_OFF, 512u, 0) == FS_OK && fs_truncate(BM_OFF) == FS_OK &&
        (!off || fs_append(BM_OFF, "off\n", 4) == FS_OK))
        s_bm_off = (signed char)off;
}

void x_bm_open(void)
{
    s_pick = 0;
    if (!s_bm) {
        s_bm = 1;
        menu_view_init(&s_lv);
    }
    ui_push_screen(&x_pls_screen);
}

/* Bookmark `i` of the open book: play its track inside its folder (the book
 * goes on to the next chapter) and seek to the saved time. */
static void bm_play(int i)
{
    char line[PL_LINE], dev[PL_PATH];
    const char *name;
    rd_t r;
    long secs = -1;
    int k = (i / PL_MARK) * PL_MARK, found = 0;
    uint32_t pos = 0, got = 0, total = 0;
    track_info_t ti;

    if (rd_open(&r, s_path, (long)s_mark[i / PL_MARK]) != 0)
        return;
    while (!found && rd_line(&r, line, sizeof line) >= 0) {
        const char *e = entry_of(line);

        if (!e) {
            if (bm_secs(line) >= 0)
                secs = bm_secs(line);
            continue;
        }
        if (k++ == i)
            found = to_dev(s_path, e, dev, sizeof dev) == 0;
        else
            secs = -1;
    }
    fs_close(r.f);
    name = found ? strrchr(dev, '/') : 0;
    if (name == 0 || name == dev) {
        toast("Bookmark not readable");
        return;
    }
    *(char *)name++ = '\0';            /* dev = folder, name = file */
    do {
        if (fs_list_dir(dev, pos, &s_ent, 1, &got, &total) != 0 || got == 0) {
            toast("Track not found");
            return;
        }
    } while (strcmp(s_ent.name, name) != 0 && ++pos < total);
    if (pos >= total || browser_play_folder(dev, pos) != PLAYER_OK) {
        toast("Track not found");
        return;
    }
    if (secs > 0)
        (void)player_seek(secs * 1000L);
    log_printf("bm: play %s/%s at %ld s", dev, name, secs);
    player_screen_set_status(NULL);
    if (player_get_track(&ti) == PLAYER_OK)
        player_screen_set_track(ti.title, ti.duration_ms > 0
                                              ? (uint32_t)(ti.duration_ms / 1000) : 0);
    ui_push_screen(&player_screen);
}

/* Quick settings > Add bookmark: the playing track and position, into the
 * book named after the track's folder. */
static void q_bookmark(void)
{
    char book[64], path[PL_PATH], head[96], opt[40], tm[12];
    track_info_t ti;
    const char *end, *beg;
    unsigned long size = 1;
    long secs = player_get_position_ms() / 1000;
    int rc = -1;

    ui_pop_screen();                    /* Quick settings */
    if (player_get_track(&ti) != PLAYER_OK || ti.path[0] == '\0') {
        toast("Nothing playing");
        return;
    }
    end = strrchr(ti.path, '/');
    beg = end;
    while (beg && beg > ti.path && beg[-1] != '/')
        beg--;
    if (end == 0 || beg == 0 || end - beg < 1 || end - beg >= (long)sizeof book ||
        strncmp(ti.path, "/SD/", 4) != 0 || end == ti.path + 3)
        base_noext(ti.path, book, sizeof book);     /* a file in the root */
    else
        snprintf(book, sizeof book, "%.*s", (int)(end - beg), beg);
    snprintf(path, sizeof path, BM_DIR "/%s.m3u8", book);
    snprintf(head, sizeof head, "#EXTM3U\n#PLAYLIST:%s\n", book);
    snprintf(opt, sizeof opt, BM_OPT "%ld\n", secs < 0 ? 0L : secs);
    (void)fs_target_mkdir(BM_DIR);
    if (fs_size_file(path, &size) != FS_OK)
        rc = fs_ensure_file(path, PL_BYTES, head);
    else
        rc = size == 0 ? fs_append(path, head, (uint32_t)strlen(head)) : FS_OK;
    if (rc == FS_OK)
        rc = fs_append(path, opt, (uint32_t)strlen(opt));
    if (rc == FS_OK)
        rc = pl_add(path, ti.path);
    log_printf("bm: add %s %ld s rc %d", path, secs, rc);
    if (rc != 0) {
        toast("Could not save the bookmark");
        return;
    }
    bm_time(secs, tm, sizeof tm);
    snprintf(head, sizeof head, "Bookmarked at %s", tm);
    toast(head);
}
