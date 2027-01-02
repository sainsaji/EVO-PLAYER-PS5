/*
 * tests/test_cov_ui.c - the pure UI helpers: list and shelf focus
 * (evo_focus.c), screen stack and rail sections (evo_nav.c), layout maths
 * (evo_layout.c), themes and .theme files (evo_theme.c), the software
 * drawing primitives (evo_ui.c) and native language names (evo_langname.c).
 *
 * All public API; nothing here draws to a real screen. Theme files go to
 * EVO_THEME_DIR, which run_tests.sh points at /tmp/evo_themes.
 */

#include "evo_focus.h"
#include "evo_nav.h"
#include "evo_chrome.h"
#include "evo_screens.h"
#include "evo_draw.h"
#include "evo_metrics.h"
#include "evo_theme.h"
#include "evo_ui.h"
#include "evo_langname.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

/* ---- evo_focus: one-dimensional lists ----------------------------------- */

static void focus_moves(void)
{
    evo_focus f;

    TEST_START("UI focus: wrap, clamp, page, first/last, set");

    evo_focus_init(&f, 0, 4, 0);
    TEST_ASSERT(evo_focus_move(&f, 1) == EVO_MOVE_NONE, "empty move");
    TEST_ASSERT(evo_focus_page(&f, 1) == EVO_MOVE_NONE, "empty page");
    TEST_ASSERT(evo_focus_first(&f) == EVO_MOVE_NONE, "empty first");
    TEST_ASSERT(evo_focus_last(&f) == EVO_MOVE_NONE, "empty last");
    TEST_ASSERT(evo_focus_set(&f, 3) == EVO_MOVE_NONE, "empty set");
    TEST_ASSERT(evo_focus_visible_index(&f) == -1, "empty visible index");
    TEST_ASSERT(evo_focus_scroll_permille(&f) == -1, "empty permille");

    evo_focus_init(&f, -3, 0, 0);
    TEST_ASSERT(f.count == 0 && f.visible == 1, "init clamps count and visible");

    /* Wrapping list. */
    evo_focus_init(&f, 5, 3, 1);
    TEST_ASSERT(evo_focus_move(&f, 0) == EVO_MOVE_BLOCKED, "zero delta");
    TEST_ASSERT(evo_focus_move(&f, -1) == EVO_MOVE_WRAPPED && f.index == 4, "wrap back to last");
    TEST_ASSERT(f.scroll == 2, "window follows to the end");
    TEST_ASSERT(evo_focus_move(&f, 1) == EVO_MOVE_WRAPPED && f.index == 0, "wrap to first");
    TEST_ASSERT(f.scroll == 0, "window follows to the start");
    TEST_ASSERT(evo_focus_move(&f, 2) == EVO_MOVE_OK && f.index == 2, "plain move");
    TEST_ASSERT(evo_focus_move(&f, 5) == EVO_MOVE_BLOCKED && f.index == 2, "full lap lands on itself");

    /* Clamping list. */
    evo_focus_init(&f, 10, 4, 0);
    TEST_ASSERT(evo_focus_move(&f, -1) == EVO_MOVE_BLOCKED, "blocked at top");
    TEST_ASSERT(evo_focus_move(&f, 50) == EVO_MOVE_OK && f.index == 9, "clamp to last");
    TEST_ASSERT(f.scroll == 6, "window full at bottom");
    TEST_ASSERT(evo_focus_move(&f, 1) == EVO_MOVE_BLOCKED, "blocked at bottom");
    TEST_ASSERT(evo_focus_visible_index(&f) == 3, "bottom visible row");
    TEST_ASSERT(evo_focus_scroll_permille(&f) == 1000, "scrolled all the way");
    TEST_ASSERT(evo_focus_is_visible(&f, 6) && evo_focus_is_visible(&f, 9), "tail visible");
    TEST_ASSERT(!evo_focus_is_visible(&f, 5), "head hidden");

    TEST_ASSERT(evo_focus_first(&f) == EVO_MOVE_OK && f.index == 0 && f.scroll == 0, "first");
    TEST_ASSERT(evo_focus_first(&f) == EVO_MOVE_BLOCKED, "first again");
    TEST_ASSERT(evo_focus_scroll_permille(&f) == 0, "at the top");
    TEST_ASSERT(evo_focus_last(&f) == EVO_MOVE_OK && f.index == 9, "last");
    TEST_ASSERT(evo_focus_set(&f, -4) == EVO_MOVE_OK && f.index == 0, "set clamps low");
    TEST_ASSERT(evo_focus_set(&f, 99) == EVO_MOVE_OK && f.index == 9, "set clamps high");
    TEST_ASSERT(evo_focus_set(&f, 9) == EVO_MOVE_BLOCKED, "set same index");

    /* Pages step one short of a full window and never wrap. */
    evo_focus_init(&f, 20, 6, 1);
    TEST_ASSERT(evo_focus_page(&f, 1) == EVO_MOVE_OK && f.index == 5, "page down");
    TEST_ASSERT(evo_focus_page(&f, 1) == EVO_MOVE_OK && f.index == 10, "page down twice");
    TEST_ASSERT(evo_focus_page(&f, -1) == EVO_MOVE_OK && f.index == 5, "page up");
    TEST_ASSERT(evo_focus_page(&f, -1) == EVO_MOVE_OK && f.index == 0, "page up clamps");
    TEST_ASSERT(evo_focus_page(&f, -1) == EVO_MOVE_BLOCKED, "page up at top");
    evo_focus_init(&f, 3, 1, 0);
    TEST_ASSERT(evo_focus_page(&f, 1) == EVO_MOVE_OK && f.index == 1, "one-row page steps by one");

    /* Everything fits: no scrollbar. */
    evo_focus_init(&f, 3, 4, 0);
    TEST_ASSERT(evo_focus_scroll_permille(&f) == -1, "fits, no scrollbar");
    TEST_PASS();
}

static void focus_count_and_glide(void)
{
    evo_focus f;

    TEST_START("UI focus: count changes, glide and settle clock");

    evo_focus_init(&f, 10, 4, 0);
    evo_focus_last(&f);
    evo_focus_set_count(&f, 10);
    TEST_ASSERT(f.index == 9, "same count is a no-op");
    evo_focus_set_count(&f, 5);
    TEST_ASSERT(f.index == 4 && f.scroll == 1, "shrink clamps index and window");
    evo_focus_set_count(&f, 2);
    TEST_ASSERT(f.index == 1 && f.scroll == 0, "shrink below window");
    evo_focus_set_count(&f, -1);
    TEST_ASSERT(f.count == 0 && f.index == 0 && f.scroll == 0, "empty resets");
    evo_focus_set_count(&f, 8);
    TEST_ASSERT(f.count == 8 && f.index == 0, "grow keeps cursor");

    /* Glide: the first tick seeds, later ticks halve the gap, then snap. */
    evo_focus_init(&f, 10, 4, 0);
    evo_focus_tick(&f, 100, 50, 1000);
    TEST_ASSERT(evo_focus_glide_y(&f) == 100, "first tick seeds");
    TEST_ASSERT(f.settled_ms == 0, "clock latched");
    evo_focus_tick(&f, 100, 50, 1400);
    TEST_ASSERT(f.settled_ms == 400, "settled time measured");

    evo_focus_move(&f, 1);
    TEST_ASSERT(f.settled_frames == 0, "move resets settle");
    evo_focus_tick(&f, 100, 50, 2000);
    TEST_ASSERT(evo_focus_glide_y(&f) == 125, "half way after one tick");
    TEST_ASSERT(f.settled_ms == 0, "relatched after move");
    for (int i = 0; i < 12; i++)
        evo_focus_tick(&f, 100, 50, 2000 + 16 * (uint32_t)i);
    TEST_ASSERT(evo_focus_glide_y(&f) == 150, "snaps onto the row");

    /* An empty list drops the glide so the next one re-seeds. */
    evo_focus_set_count(&f, 0);
    evo_focus_tick(&f, 100, 50, 3000);
    TEST_ASSERT(f.glide_ready == 0, "empty list un-seeds");
    TEST_PASS();
}

/* ---- evo_focus: shelves ------------------------------------------------- */

static void grid_moves(void)
{
    evo_grid g;

    TEST_START("UI grid: shelves remember columns, skip empty rows");

    evo_grid_init(&g, 0);
    TEST_ASSERT(g.rows == 1, "rows clamp low");
    evo_grid_init(&g, 99);
    TEST_ASSERT(g.rows == EVO_GRID_ROWS, "rows clamp high");
    TEST_ASSERT(evo_grid_move_v(&g, 1) == EVO_MOVE_NONE, "all rows empty");
    TEST_ASSERT(evo_grid_move_h(&g, 1) == EVO_MOVE_NONE, "empty row h");
    TEST_ASSERT(evo_grid_col(&g) == -1, "no column on empty row");

    evo_grid_init(&g, 3);
    evo_grid_set_row(&g, -1, 5, 3);         /* ignored */
    evo_grid_set_row(&g, 3, 5, 3);          /* ignored */
    evo_grid_set_row(&g, 0, 1, 1);
    evo_grid_set_row(&g, 1, 0, 3);          /* empty shelf */
    evo_grid_set_row(&g, 2, 10, 4);

    TEST_ASSERT(evo_grid_move_v(&g, 1) == EVO_MOVE_OK && g.row == 2, "skips the empty row");
    TEST_ASSERT(evo_grid_move_h(&g, -1) == EVO_MOVE_BLOCKED, "blocked at shelf start");
    TEST_ASSERT(evo_grid_move_h(&g, 6) == EVO_MOVE_OK && evo_grid_col(&g) == 6, "move along shelf");
    TEST_ASSERT(evo_grid_row_scroll(&g, 2) == 3, "shelf scrolls");
    TEST_ASSERT(evo_grid_move_h(&g, 50) == EVO_MOVE_OK && evo_grid_col(&g) == 9, "clamps, never wraps");
    TEST_ASSERT(evo_grid_row_scroll(&g, 2) == 6, "shelf scrolled to end");
    TEST_ASSERT(evo_grid_move_h(&g, 1) == EVO_MOVE_BLOCKED, "blocked at shelf end");

    TEST_ASSERT(evo_grid_move_v(&g, 1) == EVO_MOVE_WRAPPED && g.row == 0, "wraps to the top");
    TEST_ASSERT(evo_grid_row_active(&g, 0) && !evo_grid_row_active(&g, 2), "active row");
    TEST_ASSERT(evo_grid_move_v(&g, -1) == EVO_MOVE_WRAPPED && g.row == 2, "wraps up to the bottom");
    TEST_ASSERT(evo_grid_col(&g) == 9, "column remembered");
    TEST_ASSERT(evo_grid_row_col(&g, 1) == -1, "empty row has no column");
    TEST_ASSERT(evo_grid_row_col(&g, 7) == -1, "row out of range");
    TEST_ASSERT(evo_grid_row_scroll(&g, -1) == 0, "scroll out of range");
    TEST_ASSERT(evo_grid_row_col(&g, 0) == 0, "hero column");

    /* Shrinking the shelf under the cursor clamps it. */
    evo_grid_set_row(&g, 2, 3, 4);
    TEST_ASSERT(evo_grid_col(&g) == 2 && evo_grid_row_scroll(&g, 2) == 0, "shrunk shelf clamps");

    /* Emptying the cursor's row moves it somewhere it can act. */
    evo_grid_set_row(&g, 2, 0, 4);
    TEST_ASSERT(g.row == 0, "cursor leaves an emptied row");

    /* Only one non-empty row: moving vertically comes back to it. */
    evo_grid_init(&g, 2);
    evo_grid_set_row(&g, 0, 2, 2);
    TEST_ASSERT(evo_grid_move_v(&g, 1) == EVO_MOVE_BLOCKED && g.row == 0, "single row blocks");

    /* Horizontal glide. */
    evo_grid_init(&g, 2);
    evo_grid_set_row(&g, 0, 6, 6);
    evo_grid_tick(&g, 40, 200, 500);
    TEST_ASSERT(evo_grid_glide_x(&g) == 40, "grid glide seeds");
    evo_grid_tick(&g, 40, 200, 900);
    TEST_ASSERT(g.settled_ms == 400, "grid settle clock");
    evo_grid_move_h(&g, 1);
    evo_grid_tick(&g, 40, 200, 1000);
    TEST_ASSERT(evo_grid_glide_x(&g) == 140, "grid glides half way");
    for (int i = 0; i < 16; i++)
        evo_grid_tick(&g, 40, 200, 1000 + 16 * (uint32_t)i);
    TEST_ASSERT(evo_grid_glide_x(&g) == 240, "grid snaps onto the tile");
    evo_grid_set_row(&g, 0, 0, 6);
    evo_grid_tick(&g, 40, 200, 2000);
    TEST_ASSERT(g.glide_ready == 0, "empty grid un-seeds");
    TEST_PASS();
}

/* ---- evo_nav ------------------------------------------------------------ */

static void nav_stack(void)
{
    TEST_START("UI nav: sections, modal screens, screen stack");

    TEST_ASSERT(strcmp(evo_section_get(EVO_SECTION_SETTINGS)->label, "SETTINGS") == 0, "section label");
    TEST_ASSERT(evo_section_get(EVO_SECTION_COUNT) == evo_section_get(EVO_SECTION_HOME), "out of range is HOME");
    TEST_ASSERT(evo_section_get(EVO_SECTION_NONE) == evo_section_get(EVO_SECTION_HOME), "negative is HOME");

    TEST_ASSERT(evo_screen_section(EVO_SCREEN_LAUNCH) == EVO_SECTION_HOME, "launch");
    TEST_ASSERT(evo_screen_section(EVO_SCREEN_FAVORITES) == EVO_SECTION_BROWSER, "favourites");
    TEST_ASSERT(evo_screen_section(EVO_SCREEN_RECENT) == EVO_SECTION_BROWSER, "recent");
    TEST_ASSERT(evo_screen_section(EVO_SCREEN_EMBY_BROWSE) == EVO_SECTION_EMBY, "emby");
    TEST_ASSERT(evo_screen_section(EVO_SCREEN_THEME_SELECT) == EVO_SECTION_SETTINGS, "theme select");
    TEST_ASSERT(evo_screen_section(EVO_SCREEN_CHANGELOG) == EVO_SECTION_ABOUT, "changelog");
    TEST_ASSERT(evo_screen_section(EVO_SCREEN_PLAYER) == EVO_SECTION_NONE, "player has no rail");

    TEST_ASSERT(evo_screen_is_modal(EVO_SCREEN_PLAYER), "player modal");
    TEST_ASSERT(evo_screen_is_modal(EVO_SCREEN_SUBTITLE_PICKER), "picker modal");
    TEST_ASSERT(evo_screen_is_modal(EVO_SCREEN_EXIT_CONFIRM), "exit confirm modal");
    TEST_ASSERT(!evo_screen_is_modal(EVO_SCREEN_SETTINGS), "settings not modal");

    evo_nav_reset(EVO_SCREEN_LAUNCH);
    TEST_ASSERT(evo_nav_depth() == 1 && !evo_nav_can_pop(), "fresh stack");
    TEST_ASSERT(evo_nav_pop() == 0, "cannot pop the root");
    evo_nav_push(EVO_SCREEN_BROWSER);
    TEST_ASSERT(evo_nav_top() == EVO_SCREEN_BROWSER && evo_nav_section() == EVO_SECTION_BROWSER, "pushed browser");
    evo_nav_push(EVO_SCREEN_PLAYER);
    TEST_ASSERT(evo_nav_depth() == 3 && evo_nav_can_pop(), "depth 3");
    TEST_ASSERT(evo_nav_pop() == 1 && evo_nav_top() == EVO_SCREEN_BROWSER, "popped player");
    evo_nav_replace(EVO_SCREEN_SETTINGS);
    TEST_ASSERT(evo_nav_top() == EVO_SCREEN_SETTINGS && evo_nav_depth() == 2, "replaced");
    for (int i = 0; i < EVO_NAV_DEPTH + 4; i++)
        evo_nav_push(EVO_SCREEN_ABOUT);
    TEST_ASSERT(evo_nav_depth() == EVO_NAV_DEPTH, "stack caps at its depth");
    evo_nav_home();
    TEST_ASSERT(evo_nav_depth() == 1 && evo_nav_top() == EVO_SCREEN_LAUNCH, "home");
    TEST_PASS();
}

/* ---- evo_layout --------------------------------------------------------- */

static void layout_maths(void)
{
    evo_page page;
    evo_grid g;
    evo_launch_model m;
    int recent = 99, hero = 99;

    TEST_START("UI layout: content bounds, capacities, launch grid");

    memset(&page, 0, sizeof page);
    TEST_ASSERT(evo_chrome_content_x(&page) == EVO_CONTENT_X, "content x with rail");
    TEST_ASSERT(evo_chrome_content_r(&page) == EVO_CONTENT_R, "content r with rail");
    TEST_ASSERT(evo_chrome_content_x(NULL) == EVO_CONTENT_X, "NULL page");
    page.no_rail = 1;
    TEST_ASSERT(evo_chrome_content_x(&page) == EVO_BLEED_X, "bleed x");
    TEST_ASSERT(evo_chrome_content_r(&page) == EVO_BLEED_R, "bleed r");
    TEST_ASSERT(evo_chrome_content_h(&page) == EVO_CONTENT_B - EVO_CONTENT_Y, "content height");
    TEST_ASSERT(evo_chrome_row_capacity(&page) ==
                1 + (EVO_CONTENT_B - EVO_CONTENT_Y - EVO_ROW_H) / EVO_ROW_PITCH, "row capacity");
    TEST_ASSERT(evo_screen_browser_capacity() >= 1, "browser capacity");
    TEST_ASSERT(evo_screen_list_capacity() == evo_screen_browser_capacity(), "list capacity");
    TEST_ASSERT(evo_screen_picker_capacity() == 7, "picker capacity");
    TEST_ASSERT(EVO_HINTS_LIST_N == 3 && strcmp(EVO_HINTS_LIST[1].label, "BACK") == 0, "list hints");

    TEST_ASSERT(evo_sidenav_step(0, -1) == EVO_SECTION_COUNT - 1, "rail wraps up");
    TEST_ASSERT(evo_sidenav_step(EVO_SECTION_COUNT - 1, 1) == 0, "rail wraps down");
    TEST_ASSERT(evo_sidenav_step(1, 2) == 3, "rail steps");

    TEST_ASSERT(evo_screen_reader_pitch(EVO_FACE_TITLE) == 69, "title pitch");
    TEST_ASSERT(evo_screen_reader_pitch(EVO_FACE_MENU) == 58, "menu pitch");
    TEST_ASSERT(evo_screen_reader_pitch(EVO_FACE_SUB) == 38, "sub pitch");
    TEST_ASSERT(evo_screen_reader_pitch(EVO_FACE_SMALL) == 34, "small pitch");
    TEST_ASSERT(evo_screen_reader_capacity(EVO_FACE_SMALL) ==
                (EVO_CONTENT_B - EVO_CONTENT_Y) / 34, "reader capacity");
    TEST_ASSERT(evo_screen_reader_wrap_w() == EVO_CONTENT_R - EVO_CONTENT_X - 34, "reader wrap width");

    /* Launch grid: hero, recent shelf, library shelf. */
    memset(&m, 0, sizeof m);
    m.recent_count = 40;
    evo_grid_init(&g, EVO_LAUNCH_ROWS);
    evo_screen_launch_sync(&g, &m);
    TEST_ASSERT(g.count[EVO_LAUNCH_ROW_RECENT] == EVO_LAUNCH_RECENT_MAX, "recent shelf capped");
    TEST_ASSERT(g.count[EVO_LAUNCH_ROW_LIBRARY] == EVO_SECTION_COUNT - 1, "library skips HOME");
    evo_screen_launch_sync(&g, NULL);
    TEST_ASSERT(g.count[EVO_LAUNCH_ROW_RECENT] == 0, "no model, no recents");

    m.recent_count = 3;
    evo_screen_launch_sync(&g, &m);
    TEST_ASSERT(evo_screen_launch_activate(&g, &m, &recent, &hero) == EVO_SCREEN_BROWSER, "hero without resume");
    TEST_ASSERT(recent == -1 && hero == 0, "outputs cleared");
    m.has_resume = 1;
    TEST_ASSERT(evo_screen_launch_activate(&g, &m, &recent, &hero) == EVO_SCREEN_LAUNCH && hero == 1, "hero resumes");
    TEST_ASSERT(evo_screen_launch_activate(&g, &m, NULL, NULL) == EVO_SCREEN_LAUNCH, "NULL outputs");

    evo_grid_move_v(&g, 1);
    evo_grid_move_h(&g, 2);
    TEST_ASSERT(evo_screen_launch_activate(&g, &m, &recent, &hero) == EVO_SCREEN_LAUNCH && recent == 2, "recent tile");

    evo_grid_move_v(&g, 1);
    TEST_ASSERT(evo_screen_launch_activate(&g, &m, &recent, &hero) == EVO_SCREEN_BROWSER, "library browse");
    evo_grid_move_h(&g, 2);
    TEST_ASSERT(evo_screen_launch_activate(&g, &m, &recent, &hero) == EVO_SCREEN_SETTINGS, "library settings");

    g.row = 3;   /* not a launch row */
    TEST_ASSERT(evo_screen_launch_activate(&g, &m, &recent, &hero) == EVO_SCREEN_LAUNCH, "unknown row");
    TEST_PASS();
}

/* ---- evo_theme ---------------------------------------------------------- */

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (!f) return;
    fputs(text, f);
    fclose(f);
}

static void theme_files(void)
{
    const char *dir = "/tmp/evo_themes";
    const evo_theme *t;
    int base, idx;

    TEST_START("UI theme: built-ins, .theme files, select by name");

    mkdir(dir, 0755);
    write_file("/tmp/evo_themes/sunset.theme",
               "# whole-line comment\n"
               "name = SUNSET   # trailing comment\n"
               "accent = #FF8000\n"
               "accent_soft=#11223344\n"
               "  bg_top = nonsense\n"
               "danger = #12345\n"
               "radius = 22\n"
               "row_h=80\n"
               "pad_x = 9\n"
               "not a setting\n"
               " = novalue\n"
               "key_only =\n"
               "unknown = 5\n");
    write_file("/tmp/evo_themes/plain.theme", "accent = #0000FF\n");
    write_file("/tmp/evo_themes/.hidden.theme", "name = HIDDEN\n");
    write_file("/tmp/evo_themes/readme.txt", "name = TEXT\n");
    write_file("/tmp/evo_themes/.theme", "name = BARE\n");

    evo_theme_reset();
    TEST_ASSERT(strcmp(evo_theme_current()->name, "MIDNIGHT") == 0, "default is MIDNIGHT");
    base = 1;                                     /* MIDNIGHT; the rest are plugins since #399 */
    TEST_ASSERT(evo_theme_count() == base + 2, "two files loaded, others skipped");
    TEST_ASSERT(evo_theme_name(-1) == NULL && evo_theme_name(99) == NULL, "name out of range");
    TEST_ASSERT(evo_theme_at(-1) == NULL && evo_theme_at(99) == NULL, "at out of range");
    TEST_ASSERT(evo_theme_plugin_id(0) == NULL && evo_theme_plugin_id(base) == NULL, "no plugin ids");

    idx = evo_theme_set_by_name("SUNSET");
    TEST_ASSERT(idx >= base, "file theme found");
    t = evo_theme_current();
    TEST_ASSERT(t->accent == EVO_RGBA(0xFF, 0x80, 0x00, 255), "accent parsed");
    TEST_ASSERT(t->accent_soft == EVO_RGBA(0x11, 0x22, 0x33, 0x44), "alpha parsed");
    TEST_ASSERT(t->bg_top == evo_theme_at(0)->bg_top, "bad colour keeps the default");
    TEST_ASSERT(t->danger == evo_theme_at(0)->danger, "short colour keeps the default");
    TEST_ASSERT(t->radius == 22 && t->row_h == 80 && t->pad_x == 9, "numbers parsed");
    TEST_ASSERT(t->row_gap == evo_theme_at(0)->row_gap, "unset number inherited");

    idx = evo_theme_set_by_name("CUSTOM");
    TEST_ASSERT(idx >= base && evo_theme_current()->accent == EVO_RGBA(0, 0, 0xFF, 255), "unnamed file is CUSTOM");

    TEST_ASSERT(evo_theme_set_by_name("NOPE") == idx, "unknown name keeps the theme");
    TEST_ASSERT(evo_theme_set_by_name("") == idx && evo_theme_set_by_name(NULL) == idx, "empty name");
    TEST_ASSERT(evo_theme_set(-1) == base + 1, "set wraps below");
    TEST_ASSERT(evo_theme_set(base + 2) == 0, "set wraps above");
    TEST_ASSERT(evo_theme_index() == 0, "index");

    /* #399: plugin themes come after MIDNIGHT and before the files; a saved
     * name that is not there yet is picked when its plugin arrives; a theme
     * that goes away while active falls back to MIDNIGHT, and comes back. */
    evo_theme pt[2];
    evo_theme_default(&pt[0]);
    evo_theme_default(&pt[1]);
    TEST_ASSERT(evo_theme_apply_kv(&pt[0], "name", "EMBER") == 1 && evo_theme_apply_kv(&pt[0], "accent", "#FFA528") == 1,
                "apply name/accent");
    TEST_ASSERT(evo_theme_apply_kv(&pt[0], "accent_soft", "nope") == 0 && evo_theme_apply_kv(&pt[0], "what", "1") == -1,
                "bad value / unknown key");
    evo_theme_apply_kv(&pt[1], "name", "SUNSET");           /* same name as a file: the plugin wins */
    const char ids[2][96] = {"org.evo.theme.ember", "org.x.sunset"};
    const unsigned rev0 = evo_theme_revision();
    TEST_ASSERT(evo_theme_set_by_name("EMBER") == 0, "EMBER not there yet");
    TEST_ASSERT(evo_theme_set_plugin_themes(pt, ids, 2) == 0 && evo_theme_revision() != rev0, "added");
    TEST_ASSERT(strcmp(evo_theme_current()->name, "EMBER") == 0, "the saved choice is picked when it arrives");
    TEST_ASSERT(evo_theme_count() == base + 3, "MIDNIGHT, EMBER, SUNSET (plugin), CUSTOM (file)");
    TEST_ASSERT(strcmp(evo_theme_plugin_id(1), "org.evo.theme.ember") == 0 && evo_theme_plugin_id(3) == NULL, "ids");
    TEST_ASSERT(evo_theme_current()->accent == EVO_RGBA(0xFF, 0xA5, 0x28, 255), "values");
    TEST_ASSERT(evo_theme_set_plugin_themes(pt + 1, ids + 1, 1) == 1, "EMBER went away");
    TEST_ASSERT(evo_theme_index() == 0, "fell back to MIDNIGHT");
    TEST_ASSERT(evo_theme_set_plugin_themes(pt, ids, 2) == 0 && strcmp(evo_theme_current()->name, "EMBER") == 0,
                "back when the plugin is");
    evo_theme_current_mut()->accent = EVO_RGBA(1, 2, 3, 255);
    const unsigned rev1 = evo_theme_revision();
    evo_theme_touch();
    TEST_ASSERT(evo_theme_revision() != rev1 && evo_theme_current()->accent == EVO_RGBA(1, 2, 3, 255), "touch");
    evo_theme_set_plugin_themes(NULL, NULL, 0);
    evo_theme_set(0);

    /* Back to a clean default for everything after this test. */
    unlink("/tmp/evo_themes/sunset.theme");
    unlink("/tmp/evo_themes/plain.theme");
    unlink("/tmp/evo_themes/.hidden.theme");
    unlink("/tmp/evo_themes/readme.txt");
    unlink("/tmp/evo_themes/.theme");
    rmdir(dir);
    evo_theme_reset();
    TEST_ASSERT(evo_theme_count() == base, "no directory: built-ins only");
    evo_theme_set(0);
    TEST_PASS();
}

/* ---- evo_ui ------------------------------------------------------------- */

#define PX(fb, x, y) ((fb)[(y) * EVO_UI_W + (x)])

static void ui_drawing(void)
{
    uint32_t *fb = calloc((size_t)EVO_UI_W * EVO_UI_H, sizeof *fb);
    const evo_theme *th;

    TEST_START("UI draw: blend, gradients, shapes, lines, cards");
    TEST_ASSERT(fb != NULL, "framebuffer");

    TEST_ASSERT(evo_ui_blend(0xFF000000u, 0xFFFFFFFFu, 0) == 0xFF000000u, "alpha 0 keeps dst");
    TEST_ASSERT(evo_ui_blend(0xFF000000u, 0xFFFFFFFFu, 255) == 0xFFFFFFFFu, "alpha 255 is src");
    TEST_ASSERT(evo_ui_blend(0xFF000000u, 0xFFFFFFFFu, 128) == 0xFF808080u, "half blend");
    TEST_ASSERT(evo_ui_blend(0x00000000u, 0x000000FFu, 51) == 0xFF000033u, "red channel only");

    /* Gradient: top row is exactly the top colour; clipped at the edges. */
    evo_ui_vgrad(fb, -10, -10, 40, 30, 0xFF0000FFu, 0xFFFF0000u);
    TEST_ASSERT(PX(fb, 0, 0) != 0 && PX(fb, 29, 19) != 0, "gradient clipped into view");
    TEST_ASSERT(PX(fb, 30, 0) == 0, "right of gradient untouched");
    evo_ui_vgrad(fb, 100, 100, 10, 10, 0xFF0000FFu, 0xFFFF0000u);
    TEST_ASSERT(PX(fb, 100, 100) == 0xFF0000FFu, "gradient top colour");
    TEST_ASSERT(PX(fb, 105, 109) != 0xFF0000FFu, "gradient moves toward bottom");
    evo_ui_vgrad(fb, 1915, 1075, 20, 20, 0xFF00FF00u, 0xFF00FF00u);
    TEST_ASSERT(PX(fb, 1919, 1079) == 0xFF00FF00u, "clipped at bottom right");
    evo_ui_vgrad(fb, 200, 200, 10, 0, 0xFF00FF00u, 0xFF00FF00u);
    TEST_ASSERT(PX(fb, 200, 200) == 0, "zero height draws nothing");

    /* Scrim: transparent top rows are skipped, opaque bottom rows blend. */
    evo_ui_vgrad_over(fb, 300, 300, 4, 4, 0x00000000u, 0xFFFFFFFFu);
    TEST_ASSERT(PX(fb, 300, 300) == 0, "transparent row skipped");
    TEST_ASSERT(PX(fb, 300, 303) != 0, "opaque end drawn");
    evo_ui_vgrad_over(fb, -5, 1078, 10, 10, 0xFFFFFFFFu, 0xFFFFFFFFu);
    TEST_ASSERT(PX(fb, 0, 1079) == 0xFFFFFFFFu, "scrim clipped");
    evo_ui_vgrad_over(fb, 0, 0, 1, 0, 0xFFFFFFFFu, 0xFFFFFFFFu);

    /* Lines. */
    evo_ui_hline(fb, -4, 400, 10, 0xFF00FF00u);
    TEST_ASSERT(PX(fb, 0, 400) == 0xFF00FF00u && PX(fb, 5, 400) == 0xFF00FF00u && PX(fb, 6, 400) == 0, "hline");
    evo_ui_hline(fb, 1915, 401, 50, 0xFF00FF00u);
    TEST_ASSERT(PX(fb, 1919, 401) == 0xFF00FF00u, "hline clipped right");
    evo_ui_hline(fb, 0, -1, 10, 0xFF00FF00u);
    evo_ui_hline(fb, 0, EVO_UI_H, 10, 0xFF00FF00u);
    evo_ui_vline(fb, 410, -3, 6, 0xFFFF0000u);
    TEST_ASSERT(PX(fb, 410, 0) == 0xFFFF0000u && PX(fb, 410, 2) == 0xFFFF0000u && PX(fb, 410, 3) == 0, "vline");
    evo_ui_vline(fb, 411, 1075, 50, 0xFFFF0000u);
    TEST_ASSERT(PX(fb, 411, 1079) == 0xFFFF0000u, "vline clipped bottom");
    evo_ui_vline(fb, -1, 0, 10, 0xFFFF0000u);
    evo_ui_vline(fb, EVO_UI_W, 0, 10, 0xFFFF0000u);

    /* Circle: solid in the middle, untouched well outside. */
    evo_ui_circle(fb, 600, 600, 20, 0xFF123456u);
    TEST_ASSERT(PX(fb, 600, 600) == 0xFF123456u, "circle centre");
    TEST_ASSERT(PX(fb, 630, 600) == 0, "outside circle");
    evo_ui_circle(fb, 2, 2, 5, 0xFF123456u);         /* clipped at top left */
    evo_ui_circle(fb, 1918, 1078, 5, 0xFF123456u);   /* clipped at bottom right */
    TEST_ASSERT(PX(fb, 1919, 1079) == 0xFF123456u, "clipped circle");
    evo_ui_circle(fb, 700, 700, 0, 0xFF123456u);
    TEST_ASSERT(PX(fb, 700, 700) == 0, "zero radius draws nothing");

    /* Rounded rectangle with border and shadow. */
    evo_ui_round_rect(fb, 800, 300, 100, 60, 12, 0xFF0000AAu, 0xFF0000AAu,
                      0xFF00AA00u, 2, 0xC0000000u, 10);
    TEST_ASSERT(PX(fb, 850, 330) == 0xFF0000AAu, "fill inside");
    TEST_ASSERT(PX(fb, 850, 300) == 0xFF00AA00u, "border on the edge");
    TEST_ASSERT(PX(fb, 800, 300) == 0 || PX(fb, 800, 300) != 0xFF0000AAu, "corner is rounded");
    TEST_ASSERT(PX(fb, 850, 365) != 0, "shadow under the card");
    evo_ui_round_rect(fb, 1000, 300, 0, 10, 4, 0xFFFFFFFFu, 0xFFFFFFFFu, 0, 0, 0, 0);
    TEST_ASSERT(PX(fb, 1000, 300) == 0, "zero width draws nothing");
    evo_ui_round_rect(fb, -20, -20, 40, 40, 999, 0xFFFFFFFFu, 0xFFFFFFFFu, 0, 0, 0x80000000u, 8);
    TEST_ASSERT(PX(fb, 0, 0) == 0xFFFFFFFFu, "radius clamped, clipped at origin");
    evo_ui_round_rect(fb, 1900, 1060, 40, 40, -3, 0xFFFFFFFFu, 0xFFFFFFFFu, 0, 0, 0, 0);
    TEST_ASSERT(PX(fb, 1919, 1079) == 0xFFFFFFFFu, "negative radius is square");

    /* Cards use the theme; a selected card gets the accent rail. */
    evo_theme_set(0);
    th = evo_theme_current();
    memset(fb, 0, (size_t)EVO_UI_W * EVO_UI_H * sizeof *fb);
    evo_ui_card(fb, 200, 500, 300, 100, 0);
    TEST_ASSERT(PX(fb, 350, 550) != 0, "resting card drawn");
    evo_ui_card(fb, 200, 700, 300, 100, 1);
    if (th->rail_px > 0)
        TEST_ASSERT(PX(fb, 211, 750) == th->accent, "selected card rail");
    evo_ui_card(fb, 600, 700, 300, 15, 1);           /* too short for a rail */

    /* Background fills every pixel. */
    memset(fb, 0, (size_t)EVO_UI_W * EVO_UI_H * sizeof *fb);
    evo_ui_background(fb);
    TEST_ASSERT(PX(fb, 0, 0) != 0 && PX(fb, 1919, 1079) != 0 && PX(fb, 960, 540) != 0, "background fills");
    TEST_ASSERT((PX(fb, 960, 540) >> 24) == 0xFF, "background opaque");

    free(fb);
    TEST_PASS();
}

/* ---- evo_langname ------------------------------------------------------- */

static void lang_names(void)
{
    TEST_START("UI langname: 639-1/2T/2B codes, regions, unknowns");
    TEST_ASSERT(strcmp(evo_language_native_name("en"), "English") == 0, "en");
    TEST_ASSERT(strcmp(evo_language_native_name("RUS"), "\xD0\xA0\xD1\x83\xD1\x81\xD1\x81\xD0\xBA\xD0\xB8\xD0\xB9") == 0, "rus, any case");
    TEST_ASSERT(strcmp(evo_language_native_name("fre"), "Fran\xC3\xA7" "ais") == 0, "639-2/B");
    TEST_ASSERT(strcmp(evo_language_native_name("fra"), "Fran\xC3\xA7" "ais") == 0, "639-2/T");
    TEST_ASSERT(strcmp(evo_language_native_name("pt-BR"), "Portugu\xC3\xAAs") == 0, "region dropped");
    TEST_ASSERT(strcmp(evo_language_native_name("es_419"), "Espa\xC3\xB1ol") == 0, "underscore region");
    TEST_ASSERT(evo_language_native_name("zz") == NULL, "unknown code");
    TEST_ASSERT(evo_language_native_name("english") == NULL, "a name is not a code");
    TEST_ASSERT(evo_language_native_name("englishman") == NULL, "too long");
    TEST_ASSERT(evo_language_native_name("") == NULL && evo_language_native_name(NULL) == NULL, "empty");
    TEST_PASS();
}

void test_cov_ui(void)
{
    focus_moves();
    focus_count_and_glide();
    grid_moves();
    nav_stack();
    layout_maths();
    theme_files();
    ui_drawing();
    lang_names();
}
