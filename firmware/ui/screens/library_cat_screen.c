/*
 * library_cat_screen.c — one library category, two modes (BRNOMT-78).
 *
 *   names  : the unique values of the category ("Undefined" first)
 *   songs  : the records matching the chosen value (or the whole library)
 *
 * Deliberately thin: all the list work lives in services/media_query.c, which
 * is host-tested and puts its arrays in the shared scratch region instead of
 * statics (the AP has almost no .bss margin).
 */
#include <stdio.h>
#include <string.h>

#include "screens.h"
#include "theme_ui.h"
#include "../theme.h"
#include "../internal/hal.h"

#include "../../services/media_db.h"
#include "../../services/media_query.h"
#include "../../services/library_extras.h"
#include "../../services/scratch.h"

/* Rows that fit between the list top and the footer row; page == window. */
static int cat_rows(void)
{
    int rows = (DISPLAY_H - THEME_ITEM_H - THEME_MENU_TOP) / THEME_ITEM_H;

    return rows < 1 ? 1 : rows;
}

typedef struct {
    int  cat;
    int  mode;                 /* 0 = names, 1 = songs, 2 = an artist's albums */
    int  cursor;
    int  top;
    char value[24];            /* the chosen name (songs mode) */
    int  name_cursor;          /* names-list position to return to on BACK */
    int  name_top;
    char album[48];            /* artist > album: the album ("" = all songs) */
    int  alb_cursor;           /* albums-list position to return to on BACK */
    int  alb_top;
} cat_state_t;

#define SONGS  (s_cat.mode == 1)
#define ALBUMS (s_cat.mode == 2)

/* Artists (and album artists) open their albums first, then the songs. */
static int cat_has_albums(int cat)
{
    return cat == MQ_ARTIST || cat == MQ_ALBUM_ARTIST;
}

static cat_state_t s_cat;
static int s_use_skin;

static unsigned cat_total(void);
static void cat_ensure_visible(unsigned total);
static const char *cat_value(int index, char *buf, int cap);

/* Right column: "Fav" for favorites, "Nx" for the play count in Most played.
 * The Favorites view itself shows no marker (every row is one). */
static const char *cat_value(int index, char *buf, int cap)
{
    media_rec_t rec;
    char full[MEDIA_PATH_MAX + 1];
    size_t n;
    uint32_t hash;

    if (!SONGS || index < 0 || (unsigned)index >= cat_total())
        return 0;
    if (mq_filter_get((unsigned)index, &rec) != FS_OK)
        return 0;
    n = strlen(rec.path);
    if (n + 2u > sizeof full)
        return 0;
    full[0] = '/';
    memcpy(full + 1, rec.path, n + 1u);
    hash = extras_path_hash(full);
    if (s_cat.cat == MQ_MOST_PLAYED) {
        unsigned plays = extras_plays_for_hash(hash);

        if (plays > 0) {
            snprintf(buf, (size_t)cap, "%ux", plays);
            return buf;
        }
        return 0;
    }
    if (s_cat.cat != MQ_FAVORITES && extras_is_favorite_hash(hash))
        return "Fav";
    return 0;
}

static const char *cat_label(int index, char *buf, int cap)
{
    const char *label;
    media_rec_t rec;

    if (index < 0 || (unsigned)index >= cat_total()) {
        buf[0] = '\0';
        return buf;
    }
    if (SONGS)
        label = mq_filter_get((unsigned)index, &rec) == FS_OK ? rec.title : "?";
    else if (ALBUMS)
        label = index == 0 ? "All songs" : mq_names_get((unsigned)index - 1u);
    else
        label = mq_names_get((unsigned)index);
    snprintf(buf, (size_t)cap, "%s", label != 0 ? label : "");
    return buf;
}

static theme_skin_list_source_t s_source = { 0, cat_label, cat_value };

/* Rows the active screen shows: the skin's list window when one is loaded,
 * otherwise the compiled geometry. */
static int cat_page(void)
{
    if (s_use_skin) {
        int rows = theme_ui_rows();

        if (rows > 0)
            return rows;
    }
    return cat_rows();
}

static int cat_is_special(int cat)
{
    return cat == MQ_FAVORITES || cat == MQ_RECENT || cat == MQ_MOST_PLAYED;
}

/* (Re)build the current view. Special entries have no names step. */
static int cat_query_init(void)
{
    mq_set_and(0, 0);
    if (ALBUMS) {
        mq_set_and(s_cat.cat, s_cat.value);
        return mq_names_init(MQ_ALBUM);
    }
    if (SONGS && s_cat.album[0] != '\0') {
        mq_set_and(s_cat.cat, s_cat.value);
        return mq_filter_init(MQ_ALBUM, s_cat.album);
    }
    if (!s_cat.mode)
        return mq_names_init(s_cat.cat);
    if (s_cat.cat == MQ_FAVORITES)
        return mq_favorites_init();
    if (s_cat.cat == MQ_RECENT)
        return mq_recent_init();
    if (s_cat.cat == MQ_MOST_PLAYED)
        return mq_most_played_init();
    return mq_filter_init(s_cat.cat, s_cat.value[0] ? s_cat.value : 0);
}

/* Called by the Library menu before pushing this screen. */
void library_cat_open(int cat)
{
    s_cat.cat = cat;
    s_cat.mode = (cat == MQ_ALL || cat_is_special(cat)) ? 1 : 0;
    s_cat.cursor = 0;
    s_cat.top = 0;
    s_cat.name_cursor = 0;
    s_cat.name_top = 0;
    s_cat.value[0] = '\0';
    s_cat.album[0] = '\0';
    (void)cat_query_init();
}

static unsigned cat_total(void)
{
    return SONGS ? mq_filter_count()
                 : ALBUMS ? mq_names_count() + 1u : mq_names_count();
}

static void cat_on_enter(void)
{
    /* Uncovered (Now Playing, Quick settings, the screen going dark and on
     * again) or just built by library_cat_open(): the list is still this
     * screen's while media_query holds the region and the index is open;
     * every mq_done() ends both. Favorites, Recent and Most played change
     * without the index changing (a toggle in Quick settings, a play), so
     * they are rebuilt every time, as before. */
    if (cat_is_special(s_cat.cat) ||
        scratch_owner() != SCRATCH_OWNER_INDEX || !media_db_is_open())
        (void)cat_query_init();
    s_use_skin = theme_ui_load(THEME_UI_LIBRARY_CAT);
    s_source.count = (int)cat_total();
    if (s_use_skin)
        theme_ui_list(&s_source);
    ui_invalidate_all();
}

static void cat_on_exit(void)
{
    mq_done();
}

static void cat_title(char *title, size_t cap)
{
    if (SONGS && s_cat.album[0] != '\0')
        snprintf(title, cap, "%s / %s", s_cat.value, s_cat.album);
    else if (s_cat.mode && s_cat.value[0] != '\0')
        snprintf(title, cap, "%s / %s", mq_category_name(s_cat.cat), s_cat.value);
    else
        snprintf(title, cap, "%s", mq_category_name(s_cat.cat));
}

static void cat_draw(void)
{
    unsigned total = cat_total();
    char title[48];
    char footer[24];
    int row;

    if (s_use_skin) {
        theme_skin_state_t st;

        cat_title(title, sizeof title);
        s_source.count = (int)total;
        theme_ui_list(&s_source);
        theme_ui_fill_state(&st, title);
        theme_ui_draw(&st, s_cat.cursor, s_cat.top);
        return;
    }

    display_clear(THEME_COLOR_BG);
    display_fill_rect(0, 0, DISPLAY_W - 1, THEME_TITLE_H - 1,
                      THEME_COLOR_TITLE_BG);
    cat_title(title, sizeof title);
    display_draw_text(THEME_PAD, THEME_TITLE_TEXT_Y + THEME_TEXT_YOFF, title,
                      THEME_COLOR_ACCENT, THEME_COLOR_TITLE_BG);

    if (total == 0u) {
        menu_draw_item(THEME_MENU_TOP,
                       SONGS ? "no matches" : "empty index", NULL, false);
        return;
    }
    for (row = 0; row < cat_rows(); row++) {
        int abs_idx = s_cat.top + row;
        media_rec_t rec;
        const char *label;

        if (abs_idx >= (int)total)
            break;
        label = SONGS ? (mq_filter_get((unsigned)abs_idx, &rec) == FS_OK
                             ? rec.title : "?")
              : ALBUMS ? (abs_idx == 0 ? "All songs"
                                       : mq_names_get((unsigned)abs_idx - 1u))
                       : mq_names_get((unsigned)abs_idx);
        if (label == 0)
            break;
        {
            char vbuf[8];
            const char *value = cat_value(abs_idx, vbuf, (int)sizeof vbuf);

            menu_draw_item(THEME_MENU_TOP + row * THEME_ITEM_H, label, value,
                           abs_idx == s_cat.cursor);
        }
    }
    snprintf(footer, sizeof footer, "%u / %u",
             (unsigned)(s_cat.cursor + 1), total);
    menu_draw_item(DISPLAY_H - THEME_ITEM_H, footer, NULL, false);
}

/* The selected track's "/SD/..." path (song lists only). 0 or -1. */
int library_cat_selected(char *out, int cap)
{
    media_rec_t rec;
    size_t n;

    if (!SONGS || s_cat.cursor < 0 || (unsigned)s_cat.cursor >= cat_total() ||
        mq_filter_get((unsigned)s_cat.cursor, &rec) != FS_OK)
        return -1;
    n = strlen(rec.path);
    if (n + 2u > (size_t)cap)
        return -1;
    out[0] = '/';
    memcpy(out + 1, rec.path, n + 1u);
    return 0;
}

/* Long SELECT: toggle the selected track's favorite (all songs views). */
static void cat_toggle_favorite(void)
{
    media_rec_t rec;
    char full[MEDIA_PATH_MAX + 1];
    size_t n;
    int rc;

    if (!SONGS || s_cat.cursor < 0 || (unsigned)s_cat.cursor >= cat_total())
        return;
    if (mq_filter_get((unsigned)s_cat.cursor, &rec) != FS_OK)
        return;
    n = strlen(rec.path);
    if (n + 2u > sizeof full)
        return;
    full[0] = '/';
    memcpy(full + 1, rec.path, n + 1u);
    rc = extras_toggle_favorite(full);
    if (rc >= 0)
        log_printf("fav: %s %s", rc ? "added" : "removed", rec.title);
    if (s_cat.cat == MQ_FAVORITES) {
        (void)mq_favorites_init();
        if (s_cat.cursor >= (int)cat_total())
            s_cat.cursor = (int)cat_total() - 1;
        if (s_cat.cursor < 0)
            s_cat.cursor = 0;
        cat_ensure_visible(cat_total());
    }
    ui_invalidate_all();
}

static void cat_play(int idx)
{
    unsigned n = 0;
    const uint16_t *list = mq_filter_indices(&n);

    if (list == 0 || n == 0)
        return;
    /* BRNOMT-90: play the whole filtered list, starting here — the player
     * shows "i/N" and auto-advances through the rest. The source is set first
     * so ReplayGain AUTO can resolve the first track as album playback. */
    if (s_cat.album[0] != '\0')         /* artist > album: album playback */
        player_set_queue_source(PLAYER_QUEUE_CAT, s_cat.album, MQ_ALBUM);
    else if (s_cat.cat < MQ_COUNT)
        player_set_queue_source(PLAYER_QUEUE_CAT, s_cat.value, s_cat.cat);
    else
        player_set_queue_source(PLAYER_QUEUE_NONE, "", -1);
    {
        int rc = player_play_list(list, (int)n, idx);

        /* The player copied the indices. Release the media-index handle NOW:
         * keeping it open during playback leaves only one free FS handle, and
         * the gapless pre-open needs two (ring + AP codec) -> "open failed". */
        mq_done();
        if (rc != PLAYER_OK) {
            /* mq_done() emptied the list: rebuild it, or the screen falls
             * back to "no matches" (field report). Show the error on the
             * player screen, as the Files browser does. */
            (void)cat_query_init();
            player_screen_set_status("cannot open track");
            ui_push_screen(&player_screen);
            return;
        }
    }
    {
        track_info_t ti;

        player_screen_set_status(NULL);
        if (player_get_track(&ti) == PLAYER_OK)
            player_screen_set_track(ti.title,
                                    ti.duration_ms > 0
                                        ? (uint32_t)(ti.duration_ms / 1000) : 0);
        ui_push_screen(&player_screen);
    }
}

/* Keep the cursor inside the visible window, clamped to the list (BRNOMT-93:
 * the wrap itself happens in the key handler; this just fixes the viewport). */
static void cat_ensure_visible(unsigned total)
{
    int rows = cat_page();

    if (total == 0u) {
        s_cat.cursor = 0;
        s_cat.top = 0;
        return;
    }
    if (s_cat.cursor < 0)
        s_cat.cursor = 0;
    if (s_cat.cursor >= (int)total)
        s_cat.cursor = (int)total - 1;
    if (s_cat.cursor < s_cat.top)
        s_cat.top = s_cat.cursor;
    if (s_cat.cursor >= s_cat.top + rows)
        s_cat.top = s_cat.cursor - rows + 1;
    if (s_cat.top < 0)
        s_cat.top = 0;
    if (s_cat.top > (int)total - rows)
        s_cat.top = ((int)total > rows) ? (int)total - rows : 0;
}

/* A-Z picker result: the first entry starting with letter c ('#' = the
 * first entry). Name lists: a scan in RAM ("Undefined" sorts first, so it is
 * skipped); All Songs: a binary search (sorted by title, one record read per
 * probe). Other song lists are in album / track order: no picker there. */
static int cat_first(unsigned i)
{
    char b[8];
    unsigned char c = (unsigned char)cat_label((int)i, b, sizeof b)[0];

    return (c >= 'A' && c <= 'Z') ? c + 32 : c;
}

static int cat_sorted(void)
{
    return !SONGS || s_cat.cat == MQ_ALL;
}

static void cat_jump(int c)
{
    unsigned total = cat_total(), lo = ALBUMS ? 1u : 0u, hi = total;
    char b[12];

    if (!SONGS && !ALBUMS && total &&
        strcmp(cat_label(0, b, sizeof b), "Undefined") == 0)
        lo = 1u;
    if (c != '#') {
        if (SONGS) {
            while (lo < hi) {
                unsigned m = (lo + hi) / 2u;

                if (cat_first(m) < c)
                    lo = m + 1u;
                else
                    hi = m;
            }
        } else {
            while (lo < total && cat_first(lo) < c)
                lo++;
        }
    }
    if (lo >= total)
        lo = total ? total - 1u : 0u;
    s_cat.cursor = (int)lo;
    s_cat.top = (int)lo;
    cat_ensure_visible(total);
    ui_invalidate_all();
}

static void cat_handle_event(const input_event_t *ev)
{
    unsigned total = cat_total();
    int key = ev->type;

    if (key == KEY_LEFT && total && cat_sorted() &&
        (ev->kind == INPUT_LONG ||
         (ev->kind == INPUT_PRESS && !settings_screen_get()->lr_page))) {
        alpha_open(cat_jump);          /* Left (hold Left in Page mode) */
        return;
    }
    if (ev->kind == INPUT_LONG) {
        if (key == KEY_SELECT)
            cat_toggle_favorite();
        return;
    }
    if (ev->kind == INPUT_RELEASE)
        return;                       /* listings act on PRESS/REPEAT only */

    if (key == KEY_LEFT || key == KEY_RIGHT) {   /* page up / down */
        if (total != 0u) {
            s_cat.cursor = list_page_jump(s_cat.cursor, (int)total, cat_page(),
                                          key == KEY_RIGHT ? 1 : -1);
            cat_ensure_visible(total);
            ui_invalidate_all();
        }
        return;
    }
    if (s_use_skin) {
        int nav;

        theme_ui_note_input();
        s_source.count = (int)total;
        theme_ui_list(&s_source);
        nav = theme_ui_nav(ev->type);
        if (nav == THEME_SKIN_PREV)
            key = KEY_UP;
        else if (nav == THEME_SKIN_NEXT)
            key = KEY_DOWN;
        else if (nav == THEME_SKIN_SELECT)
            key = KEY_SELECT;
        else if (nav == THEME_SKIN_BACK)
            key = KEY_BACK;
        else
            return;
    }

    switch (key) {
    case KEY_UP:
        if (total != 0u) {
            /* cyclic wrap-around (BRNOMT-93) */
            s_cat.cursor = (s_cat.cursor <= 0) ? (int)total - 1
                                               : s_cat.cursor - 1;
            cat_ensure_visible(total);
            ui_invalidate_all();
        }
        break;
    case KEY_DOWN:
        if (total != 0u) {
            s_cat.cursor = (s_cat.cursor >= (int)total - 1) ? 0
                                                            : s_cat.cursor + 1;
            cat_ensure_visible(total);
            ui_invalidate_all();
        }
        break;
    case KEY_SELECT:
        if (total == 0u)
            break;
        if (SONGS) {
            cat_play(s_cat.cursor);
        } else if (ALBUMS) {
            const char *a = s_cat.cursor > 0
                                ? mq_names_get((unsigned)s_cat.cursor - 1u) : "";

            if (a == 0)
                break;
            snprintf(s_cat.album, sizeof s_cat.album, "%s", a);
            s_cat.alb_cursor = s_cat.cursor;    /* BACK returns here */
            s_cat.alb_top = s_cat.top;
            s_cat.mode = 1;
            s_cat.cursor = 0;
            s_cat.top = 0;
            (void)cat_query_init();
            ui_invalidate_all();
        } else {
            const char *v = mq_names_get((unsigned)s_cat.cursor);

            if (v == 0)
                break;
            snprintf(s_cat.value, sizeof s_cat.value, "%s", v);
            s_cat.name_cursor = s_cat.cursor;   /* BACK returns here */
            s_cat.name_top = s_cat.top;
            s_cat.mode = cat_has_albums(s_cat.cat) ? 2 : 1;
            s_cat.album[0] = '\0';
            s_cat.cursor = 0;
            s_cat.top = 0;
            (void)cat_query_init();
            ui_invalidate_all();
        }
        break;
    case KEY_BACK:
        if (SONGS && cat_has_albums(s_cat.cat)) {
            /* back to this artist's albums, on the one that was opened */
            s_cat.mode = 2;
            s_cat.album[0] = '\0';
            s_cat.cursor = s_cat.alb_cursor;
            s_cat.top = s_cat.alb_top;
            (void)cat_query_init();
            cat_ensure_visible(cat_total());
            ui_invalidate_all();
        } else if (s_cat.mode && s_cat.cat != MQ_ALL && s_cat.cat < MQ_COUNT) {
            /* back to the names of this category, on the entry that was
             * opened (not the top of the list) */
            s_cat.mode = 0;
            s_cat.value[0] = '\0';
            s_cat.cursor = s_cat.name_cursor;
            s_cat.top = s_cat.name_top;
            (void)cat_query_init();
            cat_ensure_visible(cat_total());
            ui_invalidate_all();
        } else {
            ui_pop_screen();
        }
        break;
    default:
        break;
    }
}

const ui_screen_t library_cat_screen = {
    "library-cat",
    cat_on_enter,
    cat_on_exit,
    cat_draw,
    cat_handle_event,
    1,
};
