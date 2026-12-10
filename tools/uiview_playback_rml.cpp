#include <iostream>
#include <fstream>
#include <vector>
#include <cstdint>
#include <cstring>
#include <string>
#include <algorithm>
#include <thread>
#include <chrono>
#include <cmath>
#include "../projects/evoplayer/ui_rml/include/evo_rmlui_bridge.h"
#include "../projects/evoplayer/core/include/evo/audio/SpatialField.hpp"
#include "../projects/evoplayer/include/evo_features.h"
#include "../projects/evoplayer/include/evo_changelog.h"
/* #90: the provider host, driven for real - see render_provider_screens(). */
#include "../projects/evoplayer/ui_rml/include/evo_rmlui_provider.h"
#include "../projects/evoplayer/ui_rml/include/evo_rmlui_app.h"   /* mock_shot */
extern "C" {
#include "../projects/evoplayer/addons/include/evo_net.h"
#include "../projects/evoplayer/media/include/prospero_thumbnail.h"
}

/*
 * Host stubs for the #32 scrub preview.
 *
 * The real worker (media/src/prospero_thumbnail.c) is a decode thread over
 * FFmpeg and the direct-memory allocator - neither of which this harness
 * links, and neither of which a layout question needs. What a layout question
 * DOES need is a preview of the right size in the capsule, so the stub answers
 * with a synthetic frame instead of an empty box: colour bars with a crosshair,
 * obviously not a real still, and unmistakable if it ever leaks into a device
 * build.
 */
extern "C" {

char current_media_path[768] = "/mnt/usb0/media/Movies/uiview-fixture.mkv";

/* provider_iptv.c marks favourited channels (#92 / #93). The favourites store
 * is file persistence, which no fixture here needs, so nothing is a favourite.
 * Without this the harness stopped linking when those calls landed. */
int favorites_is_favorite(const char* path)
{
    (void)path;
    return 0;
}

int evo_plex_art_auth_header(const char *url, char *out, size_t cap)
{
    (void)url; (void)out; (void)cap;
    return 0;
}

void xtream_epg_load(const char *url, const char *label) { (void)url; (void)label; }
int xtream_epg_state(void) { return 0; }
int xtream_epg_lookup(const char *epg_id, char *now, size_t now_sz,
                      char *next, size_t next_sz, int *pct)
{
    (void)epg_id; (void)now; (void)now_sz; (void)next; (void)next_sz; (void)pct;
    return 0;
}
const char *xtream_epg_status(void) { return ""; }
static int plex_stub_init(void) { return 0; }
static void plex_stub_shutdown(void) {}
static int plex_stub_configured(void) { return 0; }
static const char* plex_get_source(void) { return ""; }
static int plex_set_source(const char*) { return 0; }
static evo_provider_t make_plex_stub() {
    evo_provider_t p{};
    p.id = "plex";
    p.name = "Plex";
    p.icon = "brand_plex.png";
    p.caps = EVO_PROVIDER_CAP_CONFIG;
    p.api_version = EVO_PROVIDER_API_VERSION;
    p.init = plex_stub_init;
    p.shutdown = plex_stub_shutdown;
    p.is_configured = plex_stub_configured;
    p.get_source = plex_get_source;
    p.set_source = plex_set_source;
    return p;
}
extern const evo_provider_t evo_provider_plex;
const evo_provider_t evo_provider_plex = make_plex_stub();

static double s_stub_thumb_time = -1.0;
static unsigned long long s_stub_thumb_serial = 0;

void prospero_thumbnail_request(const char* path, double target_seconds,
                                int scrub_active)
{
    (void)path;
    if (!scrub_active) return;
    /* Coalesce exactly as the real worker does, so the serial only moves when
     * the requested position does. */
    if (s_stub_thumb_time == target_seconds) return;
    s_stub_thumb_time = target_seconds;
    s_stub_thumb_serial++;
}

unsigned long long prospero_thumbnail_serial(void)
{
    return s_stub_thumb_serial;
}

unsigned long long prospero_thumbnail_snapshot(uint32_t* dst, int dst_words)
{
    const int words = PROSPERO_THUMB_W * PROSPERO_THUMB_H;
    if (!dst || dst_words < words || !s_stub_thumb_serial) return 0;

    static const uint32_t bars[8] = {
        0xffffffffu, 0xff00ffffu, 0xffffff00u, 0xff00ff00u,
        0xffff00ffu, 0xff0000ffu, 0xffff0000u, 0xff000000u,
    };
    for (int y = 0; y < PROSPERO_THUMB_H; y++) {
        for (int x = 0; x < PROSPERO_THUMB_W; x++) {
            uint32_t px = bars[(x * 8) / PROSPERO_THUMB_W];
            /* Crosshair, so a stretched or mis-cropped blit is obvious. */
            if (x == PROSPERO_THUMB_W / 2 || y == PROSPERO_THUMB_H / 2)
                px = 0xff202020u;
            dst[y * PROSPERO_THUMB_W + x] = px;
        }
    }
    return s_stub_thumb_serial;
}

int prospero_thumbnail_is_valid(void)   { return s_stub_thumb_serial != 0; }
int prospero_thumbnail_is_loading(void) { return 0; }
void prospero_thumbnail_close_context(void) {}
void prospero_thumbnail_blit(uint32_t*, int, int, int, int, int) {}

} /* extern "C" */
#include <cstdio>
#include <cstdlib>
#include <RmlUi/Core.h>
#include <RmlUi/Core/ElementText.h>

/*
 * Text that does not fit, in every RmlUi document on screen when a shot is
 * saved. An element that holds text directly and whose content is wider (or
 * taller) than its box is listed in output/uiview/rml_overflow.txt:
 *   CLIP   overflow hidden - the text is cut off
 *   SPILL  overflow visible - the text runs out of its box
 * Scroll containers (overflow auto/scroll) are meant to overflow and are skipped.
 */
static FILE* s_rml_overflow;

static void scan_overflow(const char* shot, Rml::Element* el) {
    if (!el || !el->IsVisible(true)) return;
    std::string text;
    for (int i = 0; i < el->GetNumChildren(); ++i) {
        if (auto* t = dynamic_cast<Rml::ElementText*>(el->GetChild(i))) {
            for (char c : t->GetText())
                if (c != ' ' && c != '\n' && c != '\t') { text += t->GetText(); break; }
        }
    }
    if (!text.empty()) {
        const float cw = el->GetClientWidth(), sw = el->GetScrollWidth();
        const float ch = el->GetClientHeight(), sh = el->GetScrollHeight();
        const auto& cv = el->GetComputedValues();
        const bool scroll_x = cv.overflow_x() == Rml::Style::Overflow::Auto || cv.overflow_x() == Rml::Style::Overflow::Scroll;
        const bool scroll_y = cv.overflow_y() == Rml::Style::Overflow::Auto || cv.overflow_y() == Rml::Style::Overflow::Scroll;
        const float over_x = (!scroll_x && cw > 0.0f) ? sw - cw : 0.0f;
        const float over_y = (!scroll_y && ch > 0.0f) ? sh - ch : 0.0f;
        if (over_x > 1.5f || over_y > 1.5f) {
            const bool hidden = over_x > 1.5f ? cv.overflow_x() == Rml::Style::Overflow::Hidden
                                              : cv.overflow_y() == Rml::Style::Overflow::Hidden;
            const Rml::Vector2f o = el->GetAbsoluteOffset(Rml::BoxArea::Border);
            if (text.size() > 60) text = text.substr(0, 57) + "...";
            for (char& c : text) if (c == '\n' || c == '\t') c = ' ';
            std::fprintf(s_rml_overflow, "%-34s %-5s %4.0f,%4.0f %4.0fx%-3.0f by %3.0fx%-3.0f <%s id=%s class=%s> \"%s\"\n",
                         shot, hidden ? "CLIP" : "SPILL", o.x, o.y, el->GetBox().GetSize(Rml::BoxArea::Border).x,
                         el->GetBox().GetSize(Rml::BoxArea::Border).y, std::max(0.0f, over_x), std::max(0.0f, over_y),
                         el->GetTagName().c_str(), el->GetId().c_str(), el->GetClassNames().c_str(), text.c_str());
        }
    }
    for (int i = 0; i < el->GetNumChildren(); ++i)
        scan_overflow(shot, el->GetChild(i));
}

static void scan_overflow_all(const char* filename) {
    if (!s_rml_overflow) {
        s_rml_overflow = std::fopen("output/uiview/rml_overflow.txt", "w");
        if (!s_rml_overflow) return;
    }
    std::string shot = filename;
    const size_t slash = shot.find_last_of('/');
    if (slash != std::string::npos) shot = shot.substr(slash + 1);
    for (int c = 0; c < Rml::GetNumContexts(); ++c) {
        Rml::Context* ctx = Rml::GetContext(c);
        for (int d = 0; ctx && d < ctx->GetNumDocuments(); ++d) {
            Rml::ElementDocument* doc = ctx->GetDocument(d);
            if (doc && doc->IsVisible()) scan_overflow(shot.c_str(), doc);
        }
    }
    std::fflush(s_rml_overflow);
}

static void save_bmp_24(const char* filename, const uint32_t* fb, int width, int height) {
    scan_overflow_all(filename);
    std::ofstream file(filename, std::ios::binary);
    if (!file) return;

    int row_padded = (width * 3 + 3) & (~3);
    int image_size = row_padded * height;
    int file_size = 54 + image_size;

    uint8_t header[54] = {
        'B', 'M',
        (uint8_t)(file_size), (uint8_t)(file_size >> 8), (uint8_t)(file_size >> 16), (uint8_t)(file_size >> 24),
        0, 0, 0, 0,
        54, 0, 0, 0,
        40, 0, 0, 0,
        (uint8_t)(width), (uint8_t)(width >> 8), (uint8_t)(width >> 16), (uint8_t)(width >> 24),
        (uint8_t)(height), (uint8_t)(height >> 8), (uint8_t)(height >> 16), (uint8_t)(height >> 24),
        1, 0,
        24, 0,
        0, 0, 0, 0,
        (uint8_t)(image_size), (uint8_t)(image_size >> 8), (uint8_t)(image_size >> 16), (uint8_t)(image_size >> 24),
        0x13, 0x0B, 0, 0,
        0x13, 0x0B, 0, 0,
        0, 0, 0, 0,
        0, 0, 0, 0
    };
    file.write((const char*)header, 54);

    std::vector<uint8_t> row_buf(row_padded, 0);
    for (int y = height - 1; y >= 0; y--) {
        const uint32_t* src_row = &fb[y * width];
        for (int x = 0; x < width; x++) {
            uint32_t pixel = src_row[x];
            uint8_t r = pixel & 0xFF;
            uint8_t g = (pixel >> 8) & 0xFF;
            uint8_t b = (pixel >> 16) & 0xFF;
            row_buf[x * 3 + 0] = b;
            row_buf[x * 3 + 1] = g;
            row_buf[x * 3 + 2] = r;
        }
        file.write((const char*)row_buf.data(), row_padded);
    }
}

/* ------------------------------------------------------------------
 * Launch / home screen
 *
 * The posters the console shows are decoded video frames, so there is no
 * file to point at here. These stand-ins are generated at the same
 * dimensions the player caches covers and the hero still at, and go through
 * the same raw-BGRA path, so what this renders is the real code path and
 * not an <img src> that only works on the host.
 * ------------------------------------------------------------------ */

static uint32_t evo_demo_bgra(int r, int g, int b) {
    return 0xFF000000u | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
}

static std::vector<uint32_t> make_demo_art(int w, int h, int seed) {
    std::vector<uint32_t> px((size_t)w * (size_t)h);

    /*
     * A deliberately hard-edged test pattern, not a soft wash.
     *
     * The point of these stand-ins is to show whether the card's rounded clip
     * is doing its job. A gradient cannot: it fades to near the card colour at
     * the edges, so a poster bleeding a pixel or two past the corner looks
     * identical to one clipped correctly. Saturated bars with a WHITE frame
     * hard against all four edges make any escape obvious - white outside the
     * curve is a bleed, full stop.
     */
    static const uint8_t bars[8][3] = {
        {255, 255, 255}, {255, 255,   0}, {  0, 255, 255}, {  0, 255,   0},
        {255,   0, 255}, {255,   0,   0}, {  0,   0, 255}, { 20,  20,  20},
    };
    const int shift = seed % 8;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            const int bar = ((x * 8) / (w > 0 ? w : 1) + shift) % 8;
            int r = bars[bar][0], g = bars[bar][1], b = bars[bar][2];

            /* Lower third: a black/white ramp, so the bottom edge - where a
             * bleed shows up first against the card - is high contrast too. */
            if (y > (h * 2) / 3) {
                const int v = (x * 255) / (w > 1 ? w - 1 : 1);
                r = g = b = v;
            }

            /*
             * No synthetic border here. An earlier version drew a white 2px
             * frame as a bleed detector, but a full-bleed poster legitimately
             * touches the card edge, so that frame rendered as a white rim
             * just inside the border and read as a clipping fault when the
             * clip was in fact correct. The saturated bars already run to the
             * edge, so anything escaping the corner shows up as colour outside
             * the curve - without inventing an artefact.
             */

            px[(size_t)y * w + x] = evo_demo_bgra(r, g, b);
        }
    }
    return px;
}

struct DemoRecent {
    const char* title;
    const char* detail;
    int progress;
};

/*
 * Fill in the home screen's parameters.
 *
 * row: 0 = hero, 1 = the recent shelf, 2 = the library shelf.
 * col: which tile in that shelf carries the cursor.
 *
 * File scope (and static artwork) so the regression pass at the bottom can
 * re-render the exact same home screen after every other screen has been
 * through the renderer - see render_regression_screens().
 */
static void launch_build(evo_rmlui_launch_params_t& p, int row, int col, bool with_recent) {
    /* Cover cache is 320x180; the hero still is 560 wide. */
    static std::vector<uint32_t> hero_art = make_demo_art(560, 315, 3);
    static std::vector<std::vector<uint32_t>> covers = [] {
        std::vector<std::vector<uint32_t>> c;
        for (int i = 0; i < 6; i++) c.push_back(make_demo_art(320, 180, 5 + i * 7));
        return c;
    }();

    static const DemoRecent recents[6] = {
        { "Blade Runner 2049",            "1H 42M LEFT",      412 },
        { "Dune Part Two",                "58M LEFT",         735 },
        { "The Grand Budapest Hotel",     "MKV - 4.2 GB",      -1 },
        { "Arrival",                      "22M LEFT",         880 },
        { "Interstellar 2160p HDR10",     "2H 04M LEFT",      160 },
        { "Dolby Atmos Demo Disc 2024",   "MKV - 12.8 GB",     -1 },
    };

    /* Mirrors libraryTiles() in LaunchScreen.cpp, Emby included or not - a
     * preview that still advertises a tile the player no longer shows is worse
     * than no preview. Guarded by the same switch. */
#if EVO_ENABLE_EMBY
#define EVO_UIVIEW_LIB_N 6
#else
#define EVO_UIVIEW_LIB_N 5
#endif
    static const char* lib_titles[EVO_UIVIEW_LIB_N] = {
        "BROWSE", "RECENT", "FAVORITES",
#if EVO_ENABLE_EMBY
        "EMBY",
#endif
        "SETTINGS", "ABOUT"
    };
    static const char* lib_details[EVO_UIVIEW_LIB_N] = {
        "Videos and folders on USB storage",
        "Pick up where you left off",
        "Media you saved for later",
#if EVO_ENABLE_EMBY
        "Emby and media server streaming",
#endif
        "Playback profiles and preferences",
        "Credits and project info"
    };
    static const char* lib_icons[EVO_UIVIEW_LIB_N] = {
        "projects/evoplayer/assets/icons/icon_browse_usb.png",
        "projects/evoplayer/assets/icons/icon_recent_files.png",
        "projects/evoplayer/assets/icons/icon_favorites.png",
#if EVO_ENABLE_EMBY
        "projects/evoplayer/assets/icons/icon_emby.png",
#endif
        "projects/evoplayer/assets/icons/icon_settings.png",
        "projects/evoplayer/assets/icons/icon_about_support.png"
    };

    {
        memset(&p, 0, sizeof(p));
        p.app_name = "EVO PLAYER";
        p.version = "v0.11.0";
        p.clock = "21:48";
        p.theme_name = "MIDNIGHT";

        if (with_recent) {
            p.hero_eyebrow = "CONTINUE WATCHING";
            p.hero_title = "Blade Runner 2049";
            p.hero_detail = "1H 42M LEFT  -  HEVC MAIN 10  -  HDR10  -  DTS-HD MA 5.1";
            p.hero_action = "RESUME";
            p.hero_progress = 412;
            p.hero_art = hero_art.data();
            p.hero_art_w = 560;
            p.hero_art_h = 315;
        } else {
            p.hero_eyebrow = "WELCOME";
            p.hero_title = "EVO PLAYER";
            p.hero_detail = "Play video and audio from USB storage";
            p.hero_action = "BROWSE USB";
            p.hero_progress = -1;
        }
        p.hero_focused = (row == 0) ? 1 : 0;

        if (with_recent) {
            p.recent_total = 9;
            p.recent_visible = 6;
            p.recent_cursor = (row == 1) ? col : -1;
            for (int i = 0; i < 6; i++) {
                p.recent[i].title = recents[i].title;
                p.recent[i].detail = recents[i].detail;
                p.recent[i].progress = recents[i].progress;
                p.recent[i].icon_path =
                    "projects/evoplayer/assets/icons/icon_recent_files.png";
                p.recent[i].art = covers[i].data();
                p.recent[i].art_w = 320;
                p.recent[i].art_h = 180;
                p.recent[i].is_focused = (row == 1 && i == col) ? 1 : 0;
            }
        }

        p.library_visible = EVO_UIVIEW_LIB_N;
        for (int i = 0; i < 6; i++) {
            p.library[i].title = lib_titles[i];
            p.library[i].detail = lib_details[i];
            p.library[i].icon_path = lib_icons[i];
            p.library[i].progress = -1;
            p.library[i].is_focused = (row == 2 && i == col) ? 1 : 0;
        }
    }
}

static void render_launch_screens(std::vector<uint32_t>& fb, int width, int height) {
    evo_rmlui_nav_params_t nav;
    memset(&nav, 0, sizeof(nav));
    nav.active_section = 0;   /* HOME */
    nav.cursor_index = 0;
    nav.visible = 1;

    struct Shot { const char* name; int row; int col; bool recent; int rail; };
    static const Shot shots[] = {
        { "rml_launch_hero",     0, 0, true,  0 },
        { "rml_launch_recent",   1, 2, true,  0 },
        { "rml_launch_library",  2, 4, true,  0 },
        { "rml_launch_empty",    2, 0, false, 0 },
        { "rml_launch_rail",     0, 0, true,  1 },
    };

    for (const Shot& s : shots) {
        std::fill(fb.begin(), fb.end(), 0xFF0E0906);

        nav.rail_focused = s.rail;
        nav.cursor_index = s.rail ? 1 : 0;
        evo_rmlui_update_nav(&nav);

        evo_rmlui_launch_params_t p;
        launch_build(p, s.row, s.col, s.recent);
        evo_rmlui_update_launch(&p);
        evo_rmlui_render_launch(fb.data(), width, height);

        std::string out = std::string("output/uiview/") + s.name + ".bmp";
        save_bmp_24(out.c_str(), fb.data(), width, height);
    }

    /* Hand the rail back the way the settings shots below expect to find it:
     * SETTINGS lit, collapsed. Nav state is sticky across renders, so leaving
     * it expanded here drew the overlay across every screen that follows. */
    nav.active_section = 5;
    nav.cursor_index = 5;
    nav.rail_focused = 0;
    evo_rmlui_update_nav(&nav);
}

/* ------------------------------------------------------------------
 * List, browser and changelog screens
 * ------------------------------------------------------------------ */

static void set_nav(int section, int rail_focused) {
    evo_rmlui_nav_params_t nav;
    memset(&nav, 0, sizeof(nav));
    nav.active_section = section;
    nav.cursor_index = rail_focused ? section : section;
    nav.rail_focused = rail_focused;
    nav.visible = 1;
    evo_rmlui_update_nav(&nav);
}

/* Full-screen OSD and modals draw over the player, where the rail is already
 * hidden. Match that so a sticky rail from a previous render does not bleed in. */
static void hide_nav() {
    evo_rmlui_nav_params_t nav;
    memset(&nav, 0, sizeof(nav));
    nav.visible = 0;
    evo_rmlui_update_nav(&nav);
}

static void render_list_screens(std::vector<uint32_t>& fb, int width, int height) {
    const char* ico_recent = "projects/evoplayer/assets/icons/icon_recent_files.png";
    const char* ico_fav    = "projects/evoplayer/assets/icons/icon_favorites.png";
    const char* ico_set    = "projects/evoplayer/assets/icons/icon_settings.png";
    const char* ico_folder = "projects/evoplayer/assets/icons/icon_folder.png";
    const char* ico_res    = "projects/evoplayer/assets/icons/icon_resume.png";

    auto hints3 = [](evo_rmlui_list_params_t& p, const char* a, const char* b, const char* c) {
        p.hints[0].glyph_path = "projects/evoplayer/assets/icons/btn_cross.png";
        p.hints[0].label = a;
        p.hints[1].glyph_path = "projects/evoplayer/assets/icons/btn_circle.png";
        p.hints[1].label = b;
        p.hints[2].glyph_path = "projects/evoplayer/assets/icons/btn_dpad.png";
        p.hints[2].label = c;
        p.hint_count = 3;
    };

    /* --- RECENT --- */
    {
        std::fill(fb.begin(), fb.end(), 0xFF0E0906);
        set_nav(2, 0);
        evo_rmlui_list_params_t p;
        memset(&p, 0, sizeof(p));
        p.title = "RECENT";
        p.subtitle = "PICK UP WHERE YOU LEFT OFF";
        p.section = 2;
        p.total_count = 12;
        p.cursor_index = 1;
        hints3(p, "PLAY", "BACK", "MOVE");

        static const char* t[9] = {
            "Blade Runner 2049", "Dune Part Two", "The Grand Budapest Hotel",
            "Arrival", "Interstellar 2160p HDR10", "Dolby Atmos Demo Disc 2024",
            "Sicario", "Whiplash", "The Social Network"
        };
        static const char* d[9] = {
            "1H 42M LEFT", "58M LEFT", "MKV - 4.2 GB", "22M LEFT",
            "2H 04M LEFT", "MKV - 12.8 GB", "41M LEFT", "13M LEFT", "1H 06M LEFT"
        };
        static const int pr[9] = { 412, 735, -1, 880, 160, -1, 560, 905, 330 };

        for (int i = 0; i < 7; i++) {
            p.rows[i].title = t[i];
            p.rows[i].detail = d[i];
            p.rows[i].icon_path = ico_recent;
            p.rows[i].progress = pr[i];
            p.rows[i].is_focused = (i == 1);
            p.row_count++;
        }
        evo_rmlui_update_list(&p);
        evo_rmlui_render_list(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_recent.bmp", fb.data(), width, height);
    }

    /* --- FAVORITES, empty --- */
    {
        std::fill(fb.begin(), fb.end(), 0xFF0E0906);
        set_nav(3, 0);
        evo_rmlui_list_params_t p;
        memset(&p, 0, sizeof(p));
        p.title = "FAVORITES";
        p.subtitle = "MEDIA YOU SAVED FOR LATER";
        p.section = 3;
        p.cursor_index = -1;
        p.is_empty = 1;
        p.empty_title = "NO FAVORITES YET";
        p.empty_hint = "PRESS TRIANGLE ON A FILE IN THE BROWSER";
        p.empty_icon = ico_fav;
        hints3(p, "PLAY", "BACK", "REMOVE");
        evo_rmlui_update_list(&p);
        evo_rmlui_render_list(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_favorites_empty.bmp", fb.data(), width, height);
    }

    /* --- FAVORITES, populated --- */
    {
        std::fill(fb.begin(), fb.end(), 0xFF0E0906);
        set_nav(3, 0);
        evo_rmlui_list_params_t p;
        memset(&p, 0, sizeof(p));
        p.title = "FAVORITES";
        p.subtitle = "MEDIA YOU SAVED FOR LATER";
        p.section = 3;
        p.total_count = 4;
        p.cursor_index = 0;
        hints3(p, "PLAY", "BACK", "REMOVE");
        static const char* t[4] = {
            "Blade Runner 2049", "Dolby Atmos Demo Disc 2024",
            "Planet Earth II - Islands", "Whiplash"
        };
        static const char* d[4] = { "2H 44M", "18M", "50M", "1H 46M" };
        for (int i = 0; i < 4; i++) {
            p.rows[i].title = t[i];
            p.rows[i].detail = d[i];
            p.rows[i].icon_path = ico_fav;
            p.rows[i].progress = -1;
            p.rows[i].is_focused = (i == 0);
            p.row_count++;
        }
        evo_rmlui_update_list(&p);
        evo_rmlui_render_list(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_favorites.bmp", fb.data(), width, height);
    }

    /* --- the live TV stream picker (Settings -> ASK WHICH LIVE STREAM): the URL
     *     as listed, the quality variants read from its HLS master, and the
     *     extension guess, marked as one. Same list document as every other
     *     picker; ProviderHostScreen::renderStreamPicker fills it. --- */
    {
        std::fill(fb.begin(), fb.end(), 0xFF0E0906);
        set_nav(2, 0);
        evo_rmlui_list_params_t p;
        memset(&p, 0, sizeof(p));
        p.title = "CHOOSE A STREAM";
        p.subtitle = "Asianet HD (720p)";
        p.section = 2;
        p.total_count = 6;
        p.cursor_index = 2;
        static const struct { const char* t; const char* d; const char* b; } r[6] = {
            { "HLS (Adaptive)", "As the playlist lists it - EVO picks the quality", "LISTED" },
            { "1080p",  "1920x1080  -  H264  -  AAC  -  4.5 Mbps", "HLS" },
            { "720p",   "1280x720  -  H264  -  AAC  -  2.8 Mbps",  "HLS" },
            { "360p",   "640x360  -  H264  -  AAC  -  0.8 Mbps",   "HLS" },
            { "Audio only", "AAC  -  0.1 Mbps", "HLS" },
            { "MPEG-TS Fallback", "The same address with a different extension - a guess", "GUESS" },
        };
        for (int i = 0; i < 6; i++) {
            p.rows[i].title = r[i].t;
            p.rows[i].detail = r[i].d;
            p.rows[i].icon_path = ico_fav;
            p.rows[i].badge = r[i].b;
            p.rows[i].progress = -1;
            p.rows[i].has_chevron = 1;
            p.rows[i].is_focused = (i == 2);
            p.row_count++;
        }
        p.hint_count = 2;
        p.hints[0].glyph_path = "../icons/btn_cross.png";
        p.hints[0].label = "PLAY";
        p.hints[1].glyph_path = "../icons/btn_circle.png";
        p.hints[1].label = "BACK";
        evo_rmlui_update_list(&p);
        evo_rmlui_render_list(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_stream_picker.bmp", fb.data(), width, height);
    }

    /* --- PROVIDER CHOOSER + OPTIONS menu: ProviderHostScreen::renderPicker
     *     with openPickerMenu() up on a signed-in Jellyfin. --- */
    {
        std::fill(fb.begin(), fb.end(), 0xFF0E0906);
        set_nav(2, 0);
        evo_rmlui_list_params_t p;
        memset(&p, 0, sizeof(p));
        p.title = "PROVIDERS";
        p.subtitle = "Choose where to watch from";
        p.section = 2;
        p.total_count = 3;
        p.cursor_index = 1;
        static const struct { const char* t; const char* d; const char* b; } r[3] = {
            { "Emby", "http://192.168.0.20:8096", "SERVER" },
            { "Jellyfin", "http://192.168.0.20:8097  ·  Signed in", "SERVER" },
            { "IPTV", "Ready", "LIVE" },
        };
        for (int i = 0; i < 3; i++) {
            p.rows[i].title = r[i].t;
            p.rows[i].detail = r[i].d;
            p.rows[i].icon_path = "../icons/icon_emby.png";
            p.rows[i].badge = r[i].b;
            p.rows[i].progress = -1;
            p.rows[i].has_chevron = 1;
            p.rows[i].is_focused = (i == 1);
            p.row_count++;
        }
        p.hint_count = 2;
        p.hints[0].glyph_path = "../icons/btn_cross.png";
        p.hints[0].label = "OPEN";
        p.hints[1].glyph_path = "../icons/icon_settings.png";
        p.hints[1].label = "OPTIONS";
        static const struct { const char* l; const char* d; const char* i; int x; } m[6] = {
            { "Open", "Browse this server's libraries", "../icons/icon_resume.png", 0 },
            { "Change server", "Address and port - now http://192.168.0.20:8097", "../icons/icon_keyboard.png", 0 },
            { "Find server on network", "Look for Jellyfin on your home network", "../icons/icon_activity.png", 0 },
            { "Sign in as another user", "Switch account on this server", "../icons/icon_type.png", 0 },
            { "Web version", "Open the server's own site in the browser", "../icons/icon_emby.png", 0 },
            { "Sign out", "Forget the saved session on this console", "../icons/icon_power.png", 1 },
        };
        p.menu_count = 6;
        p.menu_focus = 1;
        p.menu_eyebrow = "OPTIONS";
        p.menu_title = "Jellyfin";
        p.menu_sub = r[1].d;
        p.menu_icon = "../icons/icon_emby.png";
        for (int i = 0; i < 6; i++) {
            p.menu[i].label = m[i].l;
            p.menu[i].desc = m[i].d;
            p.menu[i].icon_path = m[i].i;
            p.menu[i].danger = m[i].x;
        }
        evo_rmlui_update_list(&p);
        evo_rmlui_render_list(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_provider_menu.bmp", fb.data(), width, height);
    }

    /* --- EMBY SETUP --- */
    {
        std::fill(fb.begin(), fb.end(), 0xFF0E0906);
        set_nav(4, 0);
        evo_rmlui_list_params_t p;
        memset(&p, 0, sizeof(p));
        p.title = "EMBY MEDIA SERVER";
        p.subtitle = "STREAMING ADDON CONFIGURATION";
        p.section = 4;
        p.total_count = 6;
        p.cursor_index = 4;
        hints3(p, "SELECT", "BACK", "MOVE");
        static const char* t[6] = {
            "SERVER HOST", "SERVER PORT", "ACCOUNT USERNAME",
            "ACCOUNT PASSWORD", "CONNECTION STATUS", "EXPLORE MEDIA LIBRARIES"
        };
        static const char* d[6] = {
            "192.168.0.24  (PRESS X TO EDIT)", "8096  (PRESS X TO EDIT)",
            "sain  (PRESS X TO EDIT)", "********  (PRESS X TO EDIT)",
            "CONNECTED (PRESS X TO DISCONNECT)",
            "BROWSE MOVIES, TV SHOWS & COLLECTIONS"
        };
        for (int i = 0; i < 6; i++) {
            p.rows[i].title = t[i];
            p.rows[i].detail = d[i];
            p.rows[i].icon_path = (i == 5) ? ico_folder : ico_set;
            p.rows[i].progress = -1;
            p.rows[i].has_chevron = 1;
            p.rows[i].is_focused = (i == 4);
            p.row_count++;
        }
        p.rows[4].badge = "ONLINE";
        evo_rmlui_update_list(&p);
        evo_rmlui_render_list(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_emby_setup.bmp", fb.data(), width, height);
    }

    /* --- EMBY BROWSE --- */
    {
        std::fill(fb.begin(), fb.end(), 0xFF0E0906);
        set_nav(4, 0);
        evo_rmlui_list_params_t p;
        memset(&p, 0, sizeof(p));
        p.title = "EMBY BROWSER";
        p.subtitle = "EMBY  -  ROOT LIBRARIES";
        p.section = 4;
        p.total_count = 7;
        p.cursor_index = 2;
        hints3(p, "OPEN", "BACK", "MOVE");
        static const char* t[7] = {
            "Movies", "TV Shows", "Documentaries", "Music Videos",
            "4K HDR Collection", "Kids", "Home Videos"
        };
        static const char* d[7] = {
            "482 ITEMS", "96 SERIES", "134 ITEMS", "58 ITEMS",
            "71 ITEMS", "203 ITEMS", "19 ITEMS"
        };
        for (int i = 0; i < 7; i++) {
            p.rows[i].title = t[i];
            p.rows[i].detail = d[i];
            p.rows[i].icon_path = ico_folder;
            p.rows[i].progress = -1;
            p.rows[i].has_chevron = 1;
            p.rows[i].is_focused = (i == 2);
            p.row_count++;
        }
        evo_rmlui_update_list(&p);
        evo_rmlui_render_list(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_emby_browse.bmp", fb.data(), width, height);
    }

    (void)ico_res;
}

static void render_browser_screen(std::vector<uint32_t>& fb, int width, int height) {
    std::vector<uint32_t> preview = make_demo_art(560, 315, 11);

    std::fill(fb.begin(), fb.end(), 0xFF0E0906);
    set_nav(1, 0);

    evo_rmlui_browser_params_t p;
    memset(&p, 0, sizeof(p));
    p.path = "/usb0/Movies";
    p.title = "USB DRIVE";
    p.at_root = 0;
    p.total_count = 37;
    p.cursor_index = 3;

    /* Folder filter chips. This folder holds video and audio, so it earns
     * "All / Videos / Music" and no Photos chip - a category with nothing in
     * the folder never gets one. */
    p.filter_count = 3;
    p.filter_labels[0] = "All";
    p.filter_labels[1] = "Videos";
    p.filter_labels[2] = "Music";
    p.filter_selected = 1;
    p.filter_focused = 0;

    struct Row { const char* n; const char* d; const char* icon; const char* badge; int prog; int fav; };
    static const Row rows[12] = {
        { "..",                          "PARENT FOLDER",        "projects/evoplayer/assets/icons/icon_folder.png",   "DIR",   -1, 0 },
        { "4K HDR",                      "12 ITEMS",             "projects/evoplayer/assets/icons/icon_folder.png",   "DIR",   -1, 0 },
        { "Documentaries",               "31 ITEMS",             "projects/evoplayer/assets/icons/icon_folder.png",   "DIR",   -1, 0 },
        { "Blade Runner 2049.mkv",       "MKV - 24.8 GB - 2H 44M", "projects/evoplayer/assets/icons/icon_resume.png", NULL,   412, 1 },
        { "Dune Part Two.mkv",           "MKV - 31.2 GB - 2H 46M", "projects/evoplayer/assets/icons/icon_resume.png", NULL,   735, 0 },
        { "Arrival.mp4",                 "MP4 - 8.1 GB - 1H 56M",  "projects/evoplayer/assets/icons/icon_resume.png", NULL,   880, 1 },
        { "Interstellar 2160p HDR10.mkv","MKV - 46.0 GB - 2H 49M", "projects/evoplayer/assets/icons/icon_resume.png", NULL,   160, 0 },
        { "Sicario.mkv",                 "MKV - 18.4 GB - 2H 01M", "projects/evoplayer/assets/icons/icon_resume.png", NULL,    -1, 0 },
        { "Whiplash.mkv",                "MKV - 11.7 GB - 1H 46M", "projects/evoplayer/assets/icons/icon_resume.png", NULL,   905, 0 },
        { "Atmos Demo.m4a",              "M4A - 92 MB - 4M 18S",   "projects/evoplayer/assets/icons/icon_subtitles.png", "AUDIO", -1, 0 },
        { "Soundtrack.flac",             "FLAC - 412 MB - 58M",    "projects/evoplayer/assets/icons/icon_subtitles.png", "AUDIO", -1, 0 },
        { "notes.txt",                   "TXT - 2 KB",             "projects/evoplayer/assets/icons/icon_about_support.png", NULL, -1, 0 },
    };

    for (int i = 0; i < 12; i++) {
        p.rows[i].name = rows[i].n;
        p.rows[i].detail = rows[i].d;
        p.rows[i].icon_path = rows[i].icon;
        p.rows[i].badge = rows[i].badge;
        p.rows[i].progress = rows[i].prog;
        p.rows[i].is_favorite = rows[i].fav;
        p.rows[i].is_focused = (i == 3);
        p.row_count++;
    }

    p.ins_name = "Blade Runner 2049.mkv";
    p.ins_kind = "VIDEO";
    p.ins_ext = "MKV";
    p.ins_preview_badge = "2H 44M";
    p.ins_preview = preview.data();
    p.ins_preview_w = 560;
    p.ins_preview_h = 315;

    struct KV { const char* k; const char* v; };
    static const KV props[7] = {
        { "SIZE",       "24.8 GB" },
        { "CONTAINER",  "MATROSKA" },
        { "DURATION",   "2H 44M" },
        { "RESOLUTION", "3840 x 2160" },
        { "VIDEO",      "HEVC MAIN 10" },
        { "AUDIO",      "DTS-HD MA 5.1" },
        { "SUBTITLES",  "3" },
    };
    for (int i = 0; i < 7; i++) {
        p.ins_props[i].key = props[i].k;
        p.ins_props[i].value = props[i].v;
        p.ins_prop_count++;
    }

    evo_rmlui_update_browser(&p);
    evo_rmlui_render_browser(fb.data(), width, height);
    save_bmp_24("output/uiview/rml_browser.bmp", fb.data(), width, height);

    /* The same folder with the cursor up on the chips, and with no chips at
     * all - the second is the layout that can break, because the header has to
     * close up cleanly when the row is absent. */
    p.filter_focused = 1;
    p.filter_selected = 2;
    evo_rmlui_update_browser(&p);
    evo_rmlui_render_browser(fb.data(), width, height);
    save_bmp_24("output/uiview/rml_browser_filter_focus.bmp", fb.data(), width, height);

    p.filter_focused = 0;
    p.filter_selected = 0;
    p.filter_count = 0;
    evo_rmlui_update_browser(&p);
    evo_rmlui_render_browser(fb.data(), width, height);
    save_bmp_24("output/uiview/rml_browser_no_filter.bmp", fb.data(), width, height);

    p.filter_count = 3;
    p.filter_selected = 1;
    evo_rmlui_update_browser(&p);
    evo_rmlui_render_browser(fb.data(), width, height);

    /* #16/#44: a long unbroken filename must ellipsise in the row AND the
     * inspector title, not overrun the panel. */
    {
        static const char* kLong =
            "Clarksons.Farm.S01E01.720p.AMZN.WEBRip.x264-GalaxyTV[rarbg].mkv";
        p.rows[3].name = kLong;
        p.ins_name = kLong;
        std::fill(fb.begin(), fb.end(), 0xFF0E0906);
        evo_rmlui_update_browser(&p);
        evo_rmlui_render_browser(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_browser_longname.bmp", fb.data(), width, height);
        p.rows[3].name = "Blade Runner 2049.mkv";
        p.ins_name = "Blade Runner 2049.mkv";
    }

    /* Triangle legend follows the favorite state: ADD vs REMOVE, both longer
     * than the default FAVORITE - the footer must still fit on one row. */
    {
        p.footer_triangle_label = "REMOVE FAVORITE";
        std::fill(fb.begin(), fb.end(), 0xFF0E0906);
        evo_rmlui_update_browser(&p);
        evo_rmlui_render_browser(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_browser_footer_remove.bmp", fb.data(), width, height);
        p.footer_triangle_label = "ADD FAVORITE";
        std::fill(fb.begin(), fb.end(), 0xFF0E0906);
        evo_rmlui_update_browser(&p);
        evo_rmlui_render_browser(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_browser_footer_add.bmp", fb.data(), width, height);
        p.footer_triangle_label = nullptr;
    }

    /* Empty folder, at the root — no BACK hint, no inspector content. */
    std::fill(fb.begin(), fb.end(), 0xFF0E0906);
    evo_rmlui_browser_params_t e;
    memset(&e, 0, sizeof(e));
    e.path = "/usb0";
    e.title = "USB DRIVE";
    e.at_root = 1;
    e.cursor_index = -1;
    e.is_empty = 1;
    e.empty_title = "NOTHING HERE";
    e.empty_hint = "CONNECT A USB DRIVE WITH MEDIA ON IT";
    e.ins_name = "";
    evo_rmlui_update_browser(&e);
    evo_rmlui_render_browser(fb.data(), width, height);
    save_bmp_24("output/uiview/rml_browser_empty.bmp", fb.data(), width, height);

    /* The source picker — the new top level above USB0/Internal Storage. */
    std::fill(fb.begin(), fb.end(), 0xFF0E0906);
    evo_rmlui_browser_params_t s;
    memset(&s, 0, sizeof(s));
    s.path = "SELECT A SOURCE";
    s.title = "SOURCES";
    s.at_root = 1;
    s.total_count = 2;
    s.cursor_index = 0;

    struct SrcRow { const char* n; const char* d; const char* badge; };
    static const SrcRow srows[2] = {
        { "USB DRIVE",        "SOURCE", "USB" },
        { "INTERNAL STORAGE", "SOURCE", "INTERNAL" },
    };
    for (int i = 0; i < 2; i++) {
        s.rows[i].name = srows[i].n;
        s.rows[i].detail = srows[i].d;
        s.rows[i].icon_path = "projects/evoplayer/assets/icons/icon_folder.png";
        s.rows[i].badge = srows[i].badge;
        s.rows[i].progress = -1;
        s.rows[i].is_focused = (i == 0);
        s.row_count++;
    }

    evo_rmlui_update_browser(&s);
    evo_rmlui_render_browser(fb.data(), width, height);
    save_bmp_24("output/uiview/rml_browser_sources.bmp", fb.data(), width, height);
}

/* ------------------------------------------------------------------
 * Playback OSD, paused
 *
 * Nav is left visible from render_browser_screen() just above, matching
 * how the real app reaches this screen (browse -> open a file -> pause).
 * RenderPlaybackOSD must hide the nav rail itself instead of inheriting
 * whatever the previous screen left it as - it forgot to once, and the
 * rail bled through onto the player only while paused, since the OSD draw
 * call is skipped entirely during steady playback.
 * ------------------------------------------------------------------ */
static void render_playback_screen(std::vector<uint32_t>& fb, int width, int height) {
    std::fill(fb.begin(), fb.end(), 0xFF06090E);

    evo_playback_osd_params_t p;
    memset(&p, 0, sizeof(p));
    p.title = "Blade Runner 2049";
    p.metadata = "1H 42M LEFT";
    p.res_badge = "4K UHD";
    p.hdr_badge = "HDR10";
    p.codec_badge = "HEVC 10-BIT";
    p.fps_badge = "24 FPS";
    p.audio_badge = "";
    p.decoder_badge = "Hardware";
    /* #103: 10-bit source -> upscaler bypassed, dimmed badge */
    p.upscale_badge = "UPSCALE OFF · 10-BIT";
    p.upscale_active = 0;
    p.position_sec = 1234.0;
    p.duration_sec = 9780.0;
    p.percentage = p.position_sec / p.duration_sec;
    p.paused = 1;
    p.scrub_active = 0;
    p.scrub_target = 0.0;
    p.audio_track = "DTS-HD MA 5.1";
    p.sub_track = "Ελληνικά";
    p.view_mode = 0;
    p.show_stats = 0;
    p.alpha = 255;
    /* #81: Unicode caption over the OSD - Cyrillic / Greek / accented Latin
     * should all render via the Noto/DejaVu fallback faces, not as '?'. */
    p.subtitle_text = "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82 - "
                      "\xCE\xBA\xCE\xB1\xCE\xBB\xCE\xB7\xCE\xBC\xCE\xAD\xCF\x81\xCE\xB1 - "
                      "\xC3\xA7" "a va?";
    p.subtitle_face = 2;
    p.subtitle_raised = 1;

    evo_rmlui_update_playback_params(&p);
    evo_rmlui_render_playback_osd(fb.data(), width, height);
    save_bmp_24("output/uiview/rml_playback_paused.bmp", fb.data(), width, height);

    /* Live TV: no timeline, seek, chapters, or SUBS when there are none. */
    {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_playback_osd_params_t pl = p;
        pl.title = "NDTV 24x7 (1080p)";
        pl.metadata = "LIVE";
        pl.is_live = 1;
        pl.paused = 0;
        pl.sub_track = "";
        pl.subtitle_text = "";
        pl.duration_sec = 0;
        evo_rmlui_update_playback_params(&pl);
        evo_rmlui_render_playback_osd(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_playback_live.bmp", fb.data(), width, height);
        evo_rmlui_update_playback_params(&p);
    }

    /* #81 / #63: diagnostic HUD with live-ish telemetry graphs. */
    std::fill(fb.begin(), fb.end(), 0xFF06090E);
    evo_playback_osd_params_t ps = p;
    ps.paused = 1;
    ps.show_stats = 1;
    ps.debug_overlay = 1;
    ps.fps = 60;
    ps.subtitle_text = nullptr;
    evo_rmlui_update_playback_params(&ps);
    {
        static float gpu[48], ram[48], cpu[48];
        for (int i = 0; i < 48; i++) {
            gpu[i] = 0.18f + 0.10f * std::sin(i * 0.4f);
            ram[i] = 0.30f + 0.004f * i;
            cpu[i] = 0.42f + 0.16f * std::sin(i * 0.9f + 1.0f);
        }
        evo_perf_hud_t h;
        memset(&h, 0, sizeof(h));
        h.line_video  = "VIDEO  hevc  3840x2160  23.976 fps  (Hardware sceVideodec2)";
        h.line_audio  = "AUDIO  truehd  eng  8ch  48000 Hz";
        h.line_subs   = "SUBS  ON  /  EMBEDDED";
        h.line_perf   = "RENDER 60 fps  /  DECODE 24 fps";
        h.line_queues = "QUEUES  video 12/48  audio 40/128  pcm 3";
        h.line_clocks = "CLOCKS  video 1234.50  audio 1234.48  delta 0.020";
        h.hist_len = 48;
        h.gpu_hist = gpu; h.ram_hist = ram; h.cpu_hist = cpu;
        h.gpu_pct = 22; h.gpu_peak_pct = 34;
        h.ram_mb = 41; h.ram_peak_mb = 44; h.ram_total_mb = 64;
        h.cpu_pct = 47; h.cpu_peak_pct = 63;
        evo_rmlui_update_perf_hud(&h);
    }
    evo_rmlui_render_playback_osd(fb.data(), width, height);
    save_bmp_24("output/uiview/rml_playback_stats_hud.bmp", fb.data(), width, height);

    /* #103: sub-4K SDR source with the AI upscaler running - active badge */
    {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_playback_osd_params_t u = p;
        u.title = "Big Buck Bunny";
        u.res_badge = "720P";
        u.hdr_badge = "";
        u.codec_badge = "H.264";
        u.fps_badge = "30 FPS";
        u.decoder_badge = "Software";
        u.upscale_badge = "AI UPSCALE · LARGE";
        u.upscale_active = 1;
        u.subtitle_text = nullptr;
        evo_rmlui_update_playback_params(&u);
        evo_rmlui_render_playback_osd(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_playback_upscale.bmp", fb.data(), width, height);
    }

    /* #81: NOW PLAYING music visualiser */
    {
        std::fill(fb.begin(), fb.end(), 0xFF000000);
        evo_playback_osd_params_t m;
        memset(&m, 0, sizeof(m));
        m.title = "Kavinsky - Nightcall";
        m.metadata = "FLAC 24-BIT / 96 KHZ";
        m.audio_track = "FLAC 2.0";
        m.sub_track = "None";
        m.position_sec = 74.0;
        m.duration_sec = 258.0;
        m.percentage = m.position_sec / m.duration_sec;
        m.paused = 0;
        m.view_mode = 0;
        m.alpha = 255;
        m.music_mode = 1;
        m.music_codec = "FLAC";
        evo_rmlui_update_playback_params(&m);
        evo_rmlui_render_playback_osd(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_music.bmp", fb.data(), width, height);
    }

    /* #81: caption-only mode - controls faded, one non-Latin line over video. */
    std::fill(fb.begin(), fb.end(), 0xFF10161F);
    evo_playback_osd_params_t q;
    memset(&q, 0, sizeof(q));
    q.title = "Blade Runner 2049";
    q.view_mode = 0;
    q.subtitle_text = "\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D \xD7\xA2\xD7\x95\xD7\x9C\xD7\x9D\n"
                      "\xC3\x89v\xC3\xA9nement \xC3\xA0 pr\xC3\xA9voir";
    q.subtitle_face = 3;
    q.chrome_hidden = 1;
    evo_rmlui_update_playback_params(&q);
    evo_rmlui_render_playback_osd(fb.data(), width, height);
    save_bmp_24("output/uiview/rml_playback_subtitle_only.bmp", fb.data(), width, height);

    /* #110: dual subtitles. The secondary line stacked above the primary with
     * the OSD up (both lifted clear of the controls), then alone at the top of
     * the screen in cyan, then caption-only at the large and small sizes. The
     * secondary is one size step smaller than the primary in every case. */
    {
        struct Dual {
            const char* file; int position, color, face, raised, chrome_hidden;
        };
        static const Dual cases[] = {
            { "rml_playback_dual_stacked",        0, 0, 2, 1, 0 },
            { "rml_playback_dual_top",            1, 1, 2, 1, 0 },
            { "rml_playback_dual_only_large",     0, 2, 3, 0, 1 },
            { "rml_playback_dual_only_small_top", 1, 0, 1, 0, 1 },
        };
        for (const Dual& d : cases) {
            std::fill(fb.begin(), fb.end(), 0xFF10161F);
            evo_playback_osd_params_t s = d.chrome_hidden ? q : p;
            s.paused = 0;
            s.subtitle_text = "\xC2\xBF" "Qu\xC3\xA9 est\xC3\xA1s haciendo aqu\xC3\xAD?\n"
                              "No deb\xC3\xAD" "as haber venido.";
            s.subtitle_text2 = "What are you doing here?\nYou should not have come.";
            s.subtitle_face = d.face;
            s.subtitle_raised = d.raised;
            s.subtitle2_position = d.position;
            s.subtitle2_color = d.color;
            s.chrome_hidden = d.chrome_hidden;
            evo_rmlui_update_playback_params(&s);
            evo_rmlui_render_playback_osd(fb.data(), width, height);
            save_bmp_24((std::string("output/uiview/") + d.file + ".bmp").c_str(),
                        fb.data(), width, height);
        }

        /* The secondary alone (the primary track has no line at this moment). */
        std::fill(fb.begin(), fb.end(), 0xFF10161F);
        evo_playback_osd_params_t s = q;
        s.subtitle_text = nullptr;
        s.subtitle_text2 = "Only the second track speaks here.";
        s.subtitle_face = 2;
        s.subtitle2_position = 0;
        s.subtitle2_color = 0;
        evo_rmlui_update_playback_params(&s);
        evo_rmlui_render_playback_osd(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_playback_dual_secondary_only.bmp",
                    fb.data(), width, height);
    }
}

static void render_changelog_screen(std::vector<uint32_t>& fb, int width, int height) {
    std::fill(fb.begin(), fb.end(), 0xFF0E0906);
    set_nav(6, 0);

    evo_rmlui_changelog_params_t p;
    memset(&p, 0, sizeof(p));
    p.title = "CHANGELOG";
    p.subtitle = "WHAT CHANGED IN EACH RELEASE";
    p.release_total = 5;
    p.cursor_index = 0;

    /*
     * The real changelog, not a mock of it.
     *
     * This fixture used to carry its own hand-written releases and items, so
     * the host preview showed something the console never displays - and it
     * could not catch the thing this screen is most likely to get wrong, which
     * is a release with more items than EVO_RMLUI_CL_ITEMS and a detail pane
     * that clips rather than scrolls. Drive it from evo_changelog.h so the
     * preview is the shipping content.
     */
    const int nrel = EVO_CHANGELOG_RELEASE_COUNT;
    p.release_total = nrel;
    for (int i = 0; i < nrel && i < EVO_RMLUI_CL_RELEASES; i++) {
        p.releases[i].version = EVO_CHANGELOG_RELEASES[i].version;
        p.releases[i].tagline = EVO_CHANGELOG_RELEASES[i].tagline;
        p.releases[i].date    = EVO_CHANGELOG_RELEASES[i].date;
        p.releases[i].is_focused = (i == 0);
        p.release_count++;
    }

    const evo_changelog_release& cur = EVO_CHANGELOG_RELEASES[0];
    p.detail_version = cur.version;
    p.detail_tagline = cur.tagline;
    p.item_total = cur.item_count;

    static const char* kKind[] = { "NEW", "FIXED", "IMPROVED", "REMOVED", "VERSION" };
    for (int i = 0; i < cur.item_count && i < EVO_RMLUI_CL_ITEMS; i++) {
        p.items[i].kind = kKind[(int)cur.items[i].kind];
        p.items[i].text = cur.items[i].text;
        p.item_count++;
    }

    evo_rmlui_update_changelog(&p);
    evo_rmlui_render_changelog(fb.data(), width, height);
    save_bmp_24("output/uiview/rml_changelog.bmp", fb.data(), width, height);
}

/* ------------------------------------------------------------------
 * Text reader
 * ------------------------------------------------------------------ */
static void render_reader_screen(std::vector<uint32_t>& fb, int width, int height) {
    std::fill(fb.begin(), fb.end(), 0xFF0E0906);
    set_nav(1, 0);

    evo_rmlui_reader_params_t p;
    memset(&p, 0, sizeof(p));
    p.title = "release-notes-0.7.1.txt";
    p.subtitle = "/usb0/Documents  -  TEXT  -  12 KB";
    p.badge = "TXT";
    p.face = 0;
    p.progress = 0.18;
    p.visible_frac = 0.42;
    p.footnote = "FIRST 2 MB OF 12 KB";

    static const char* lines[] = {
        "EVO PLAYER 0.7.1 - RELEASE NOTES",
        "",
        "This build brings the RmlUi retained-mode interface to the launch,",
        "browser and list screens. The immediate-mode renderer is still the",
        "fallback while each screen is signed off for parity.",
        "",
        "NEW",
        "  - Retained-mode launch screen with hero, recent shelf and library.",
        "  - USB browser rebuilt as a virtualised twelve-row list.",
        "  - Shared list document serving recent, favorites and both Emby views.",
        "",
        "FIXED",
        "  - Browser opened in the last played folder instead of the USB root.",
        "  - Navigation rail was unreachable from the home screen.",
        "  - Theme colours were byte-swapped before the first theme sync.",
        "",
        "A very long unbroken line follows to exercise the reader wrap path: ",
        "abcdefghijklmnopqrstuvwxyz0123456789-abcdefghijklmnopqrstuvwxyz0123456789",
    };
    int n = (int)(sizeof(lines) / sizeof(lines[0]));
    for (int i = 0; i < n; i++) p.lines[i] = lines[i];
    p.line_count = n;

    evo_rmlui_update_reader(&p);
    evo_rmlui_render_reader(fb.data(), width, height);
    save_bmp_24("output/uiview/rml_reader.bmp", fb.data(), width, height);
}

/* ------------------------------------------------------------------
 * Surround Sound Studio (#106). Speaker layout, gain matrix and telemetry
 * come from the same SpatialField the screen uses, so these shots show
 * what the console computes for that source position.
 * ------------------------------------------------------------------ */
static void surround_fill(evo_rmlui_surround_params_t& p, bool is51,
                          const evo::spatial::Vec3& src) {
    namespace sp = evo::spatial;
    const float ppm = sp::kDpPerMeter;
    p.is_51_layout = is51 ? 1 : 0;
    p.px_per_m = ppm;
    p.speaker_count = sp::kChannels;
    for (int ch = 0; ch < sp::kChannels; ch++) {
        const sp::Vec3 s = sp::speakerPosition(is51, ch);
        p.speakers[ch].name = sp::speakerName(is51, ch);
        p.speakers[ch].label = sp::speakerLabel(is51, ch);
        p.speakers[ch].hz = (ch == 3) ? 60.0 : 440.0;
        p.speakers[ch].dx = (int)lroundf(s.x * ppm);
        p.speakers[ch].dy = (int)lroundf(s.y * ppm);
        p.speakers[ch].ch = ch;
        p.speakers[ch].item_idx = EVO_RMLUI_SURROUND_ACTIONS + ch;
        p.speakers[ch].hidden = sp::present(is51, ch) ? 0 : 1;
    }
    p.nearest_channel = sp::panGains(src, is51, p.proximity);
    p.orb_x = src.x * ppm;
    p.orb_y = src.y * ppm;
    p.orb_z_m = src.z;
    p.azimuth_deg = sp::azimuthDeg(src);
    p.elevation_deg = sp::elevationDeg(src);
    p.distance_m = sp::rangeM(src);
    p.x_m = src.x;
    p.y_m = -src.y;
    p.source_dbfs = sp::kToneDbfs;
    p.order_count = sp::physicalOrder(is51, p.order);
    p.cal_total = p.order_count;
    p.cal_channel = -1;
    p.cal_noise_db = -120.0f;
}

static void render_surround_screen(std::vector<uint32_t>& fb, int width, int height) {
    namespace sp = evo::spatial;
    std::fill(fb.begin(), fb.end(), 0xFF160E0A);
    set_nav(5, 0);

    /* 1. rml_surround - 7.1, speaker cursor on CENTER, its test tone playing */
    evo_rmlui_surround_params_t p;
    memset(&p, 0, sizeof(p));
    sp::Vec3 src;
    const sp::Vec3 c = sp::speakerPosition(false, 2);
    src.x = c.x * 0.7f;
    src.y = c.y * 0.7f;
    surround_fill(p, false, src);
    p.view_mode = EVO_SURROUND_VIEW_STAGE;
    p.selected_item = EVO_RMLUI_SURROUND_ACTIONS + 2;
    p.active_channel = 2;
    p.surround_mode = 0;
    p.anim_time = 1.35f;
    evo_rmlui_update_surround(&p);
    evo_rmlui_render_surround(fb.data(), width, height);
    save_bmp_24("output/uiview/rml_surround.bmp", fb.data(), width, height);

    /* 2. rml_surround_orb - FREE ROAM, source front-right and 0.75 m up,
     *    a short trail behind it, MANUAL flight */
    memset(&p, 0, sizeof(p));
    src.x = 1.45f; src.y = -1.25f; src.z = 0.75f;
    surround_fill(p, false, src);
    p.view_mode = EVO_SURROUND_VIEW_ORB;
    p.orb_active = 1;
    p.surround_mode = 2;
    p.selected_item = 2;
    p.flight_mode = 0;
    p.active_channel = p.nearest_channel;
    p.anim_time = 2.1f;
    p.trail_count = 5;
    for (int i = 0; i < 5; i++) {
        p.trail_x[i] = (src.x - 0.16f * (i + 1)) * sp::kDpPerMeter;
        p.trail_y[i] = (src.y + 0.11f * (i + 1)) * sp::kDpPerMeter;
    }
    evo_rmlui_update_surround(&p);
    evo_rmlui_render_surround(fb.data(), width, height);
    save_bmp_24("output/uiview/rml_surround_orb.bmp", fb.data(), width, height);

    /* 3. rml_surround_calibration - a finished 7.1 run, one speaker unheard,
     *    the orb parked on the seat as the DualSense mic */
    memset(&p, 0, sizeof(p));
    src = sp::Vec3();
    surround_fill(p, false, src);
    p.view_mode = EVO_SURROUND_VIEW_CALIBRATION;
    p.selected_item = 1;
    p.active_channel = -1;
    p.anim_time = 0.8f;
    p.cal_phase = EVO_SURROUND_CAL_COMPLETE;
    p.cal_step = p.cal_total;
    p.cal_noise_db = -58.0f;
    p.cal_message = "CALIBRATION COMPLETE (DUALSENSE MIC @ SWEET SPOT)";
    static const float trim[8]  = { +0.5f, +0.5f, 0.0f, -1.0f, +1.5f, +1.5f, +1.0f, +1.0f };
    static const float path[8]  = { 0.60f, 0.60f, 0.30f, 0.80f, 0.20f, 0.20f, 0.00f, 0.00f };
    for (int ch = 0; ch < 8; ch++) {
        p.cal_measured[ch] = 1;
        p.cal_detected[ch] = (ch != 5);
        p.cal_trim_db[ch] = trim[ch];
        p.cal_path_m[ch] = path[ch];
        p.cal_delay_ms[ch] = (0.80f - path[ch]) / 343.0f * 1000.0f;
    }
    evo_rmlui_update_surround(&p);
    evo_rmlui_render_surround(fb.data(), width, height);
    save_bmp_24("output/uiview/rml_surround_calibration.bmp", fb.data(), width, height);

    /* Frame cost of the orb view while the source orbits: every frame
     * changes the orb position, the gain matrix and the ripples - the
     * console's steady state on this screen. Host CPU raster included, so
     * compare runs against each other, not against the console. */
    memset(&p, 0, sizeof(p));
    p.view_mode = EVO_SURROUND_VIEW_ORB;
    p.orb_active = 1;
    p.tone_follow = 1;
    p.field_playing = 1;
    p.flight_mode = 1;
    const int kFrames = 120;
    const auto t0 = std::chrono::steady_clock::now();
    for (int f = 0; f < kFrames; f++) {
        const double a = f * 0.55 / 120.0;
        sp::Vec3 s;
        s.x = (float)(2.2 * std::sin(a));
        s.y = (float)(-2.2 * std::cos(a));
        surround_fill(p, false, s);
        p.anim_time = f / 120.0f;
        evo_rmlui_update_surround(&p);
        evo_rmlui_render_surround(fb.data(), width, height);
    }
    const double ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();
    printf("[surround perf] orb orbit: %.2f ms/frame over %d frames\n", ms / kFrames, kFrames);
}

/* ------------------------------------------------------------------
 * Modal dialogs — resume / playback finished / exit confirm,
 * plus a three-action stress case (#16).
 * ------------------------------------------------------------------ */
static void render_dialog_screens(std::vector<uint32_t>& fb, int width, int height) {
    const char* ic_x = "projects/evoplayer/assets/icons/btn_cross.png";
    const char* ic_o = "projects/evoplayer/assets/icons/btn_circle.png";
    const char* ic_t = "projects/evoplayer/assets/icons/btn_triangle.png";

    auto shoot = [&](const char* name, const evo_rmlui_dialog_params_t& p) {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        hide_nav();
        evo_rmlui_update_dialog(&p);
        evo_rmlui_render_dialog(fb.data(), width, height);
        save_bmp_24((std::string("output/uiview/") + name + ".bmp").c_str(),
                    fb.data(), width, height);
    };

    {
        evo_rmlui_dialog_params_t p;
        memset(&p, 0, sizeof(p));
        p.eyebrow = "RESUME PLAYBACK";
        p.title = "Blade Runner 2049 (2017)";
        p.detail = "STOPPED AT 02:22:15 OF 09:56:00";
        p.progress_pct = 0.35;
        p.action_count = 2;
        p.actions[0] = { ic_x, "RESUME", 1 };
        p.actions[1] = { ic_o, "START OVER", 0 };
        shoot("rml_dialog_resume", p);
    }
    {
        evo_rmlui_dialog_params_t p;
        memset(&p, 0, sizeof(p));
        p.eyebrow = "PLAYBACK FINISHED";
        p.title = "The Grand Budapest Hotel";
        p.detail = "WHAT WOULD YOU LIKE TO DO NEXT?";
        p.progress_pct = -1.0;
        p.action_count = 3;
        p.actions[0] = { ic_x, "PLAY AGAIN", 1 };
        p.actions[1] = { ic_t, "NEXT EPISODE", 0 };
        p.actions[2] = { ic_o, "BACK TO BROWSER", 0 };
        shoot("rml_dialog_finished", p);
    }
    {
        evo_rmlui_dialog_params_t p;
        memset(&p, 0, sizeof(p));
        p.eyebrow = "STOP PLAYBACK";
        p.title = "Stop watching?";
        p.detail = "YOUR POSITION WILL BE SAVED FOR NEXT TIME.";
        p.progress_pct = -1.0;
        p.action_count = 2;
        p.actions[0] = { ic_x, "STOP", 1 };
        p.actions[1] = { ic_o, "KEEP WATCHING", 0 };
        shoot("rml_dialog_exit", p);
    }
    {
        /* #16 stress: three long action labels must wrap, not overflow. */
        evo_rmlui_dialog_params_t p;
        memset(&p, 0, sizeof(p));
        p.eyebrow = "RESUME PLAYBACK";
        p.title = "A Very Long Feature Title That Also Needs To Be Clamped 2024";
        p.detail = "STOPPED AT 02:22:15 OF 09:56:00  -  CHAPTER 14 OF 32";
        p.progress_pct = 0.42;
        p.action_count = 3;
        p.actions[0] = { ic_x, "RESUME AT 02:22:15", 1 };
        p.actions[1] = { ic_o, "START FROM THE BEGINNING", 0 };
        p.actions[2] = { ic_t, "PLAY THE NEXT EPISODE INSTEAD", 0 };
        shoot("rml_dialog_stress", p);
    }
}

/* ------------------------------------------------------------------
 * Media Info — technical specs deck, over video. Includes a #16
 * long-string stress pass.
 * ------------------------------------------------------------------ */
/* ------------------------------------------------------------------
 * Toast notifications (#75) — one composite per kind, at rest (alpha 255,
 * slide 0), over a plain background. RenderToast() only draws the card
 * itself (transparent body), so unlike the dialog/modal shots this is a
 * genuine "on top of whatever's already there" composite, same as the real
 * draw_prospero_toast() call site in main.c.
 * ------------------------------------------------------------------ */
static void render_toast_screens(std::vector<uint32_t>& fb, int width, int height) {
    hide_nav();

    auto shoot = [&](const char* name, const char* title, const char* message, int kind) {
        std::fill(fb.begin(), fb.end(), 0xFF0E1420);

        evo_rmlui_toast_params_t p;
        memset(&p, 0, sizeof(p));
        p.title = title;
        p.message = message;
        p.kind = kind;
        p.visible = 1;
        p.alpha = 255;
        p.slide = 0;

        evo_rmlui_update_toast(&p);
        evo_rmlui_render_toast(fb.data(), width, height);
        save_bmp_24((std::string("output/uiview/") + name + ".bmp").c_str(),
                    fb.data(), width, height);
    };

    shoot("rml_toast_info",  "SUBTITLES", "English (SRT)", 0);
    shoot("rml_toast_tech",  "DECODER", "sceVideodec2 native, 3840x2160", 1);
    shoot("rml_toast_error", "SEEK", "Unable to submit seek", 2);
    shoot("rml_toast_ok",    "SCREENSHOT", "Saved to /mnt/usb0/evo_shots", 3);

    /* #16-style stress: a long title/message must ellipsise, not overflow
     * the fixed-width card. */
    shoot("rml_toast_stress", "A VERY LONG TOAST TITLE THAT MUST ELLIPSISE",
          "And an equally long message that also has to stay inside the card", 0);

    {
        /* Title-only: #toast-text centres it vertically via flexbox instead
         * of the old CPU renderer's measured-baseline math. */
        std::fill(fb.begin(), fb.end(), 0xFF0E1420);
        evo_rmlui_toast_params_t p;
        memset(&p, 0, sizeof(p));
        p.title = "BOOKMARK SAVED";
        p.message = "";
        p.kind = 0;
        p.visible = 1;
        p.alpha = 255;
        p.slide = 0;
        evo_rmlui_update_toast(&p);
        evo_rmlui_render_toast(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_toast_title_only.bmp", fb.data(), width, height);
    }

    {
        /* Mid slide-in, over the launch hero rather than a flat fill - the
         * real integration point (composited over whatever screen is
         * already drawn into the same framebuffer). */
        evo_rmlui_launch_params_t lp;
        memset(&lp, 0, sizeof(lp));
        lp.app_name = "EVO PLAYER";
        lp.version = "v0.11.0";
        lp.clock = "21:48";
        lp.theme_name = "MIDNIGHT";
        lp.hero_eyebrow = "WELCOME";
        lp.hero_title = "EVO PLAYER";
        lp.hero_detail = "Play video and audio from USB storage";
        lp.hero_action = "BROWSE USB";
        lp.hero_progress = -1;
        lp.hero_focused = 1;
        evo_rmlui_update_launch(&lp);
        evo_rmlui_render_launch(fb.data(), width, height);

        evo_rmlui_toast_params_t p;
        memset(&p, 0, sizeof(p));
        p.title = "FAVORITES";
        p.message = "Added to your list";
        p.kind = 3;
        p.visible = 1;
        p.alpha = 180;
        p.slide = 45;
        evo_rmlui_update_toast(&p);
        evo_rmlui_render_toast(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_toast_over_launch.bmp", fb.data(), width, height);
    }
}

/* The dev menu FPS pill (own context, composited over any non-player screen
 * when Settings -> System -> Debug Overlay is on). */
static void render_debug_overlay_screen(std::vector<uint32_t>& fb, int width, int height) {
    std::fill(fb.begin(), fb.end(), 0xFF06090E);
    hide_nav();
    evo_rmlui_launch_params_t lp;
    memset(&lp, 0, sizeof(lp));
    lp.app_name = "EVO PLAYER";
    lp.version = "v0.11.0";
    lp.clock = "21:48";
    lp.theme_name = "MIDNIGHT";
    lp.hero_eyebrow = "WELCOME";
    lp.hero_title = "EVO PLAYER";
    lp.hero_detail = "Play video and audio from USB storage";
    lp.hero_action = "BROWSE USB";
    lp.hero_progress = -1;
    lp.hero_focused = 1;
    evo_rmlui_update_launch(&lp);
    evo_rmlui_render_launch(fb.data(), width, height);

    evo_rmlui_update_debug_overlay(58, 1);
    evo_rmlui_render_debug_overlay(fb.data(), width, height);
    save_bmp_24("output/uiview/rml_debug_overlay.bmp", fb.data(), width, height);
}

static void render_mediainfo_screen(std::vector<uint32_t>& fb, int width, int height) {
    {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        hide_nav();
        evo_rmlui_mediainfo_params_t p;
        memset(&p, 0, sizeof(p));
        p.title = "Blade Runner 2049.mkv";
        p.path = "/usb0/Movies/Blade Runner 2049.mkv";
        p.res_badge = "4K UHD";
        p.hdr_badge = "HDR10";
        p.codec_badge = "HEVC";
        p.fps_badge = "24 FPS";
        p.container = "Matroska";
        p.file_size = "24.8 GB";
        p.duration = "02:44:31";
        p.video_codec = "HEVC (H.265 Main 10)";
        p.resolution = "3840 x 2160";
        p.color_hdr = "HDR10  -  BT.2020  -  10-bit";
        p.audio_codec = "DTS-HD MA 5.1";
        p.channels = "5.1 (6 channels)";
        p.sample_rate = "48 kHz";
        p.subtitles = "3 tracks  -  English, French, Spanish";
        p.output = "Direct  -  3840 x 2160";
        p.renderer = "FFmpeg software decode";
        p.decoder = "Software (FFmpeg)";
        p.upscaler = "Off (source >= output)";
        evo_rmlui_update_mediainfo(&p);
        evo_rmlui_render_mediainfo(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_mediainfo.bmp", fb.data(), width, height);
    }
    {
        /* #16 stress: a long filename + path + long codec strings. */
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        hide_nav();
        evo_rmlui_mediainfo_params_t p;
        memset(&p, 0, sizeof(p));
        p.title = "The.Lord.of.the.Rings.The.Return.of.the.King.2003.Extended.2160p.mkv";
        p.path = "/usb0/Movies/Peter Jackson/The Lord of the Rings Extended Editions/Return of the King.mkv";
        p.res_badge = "4K UHD";
        p.hdr_badge = "DOLBY VISION";
        p.codec_badge = "HEVC";
        p.fps_badge = "23.976 FPS";
        p.container = "Matroska (WebM-compatible)";
        p.file_size = "63.2 GB";
        p.duration = "04:23:07";
        p.video_codec = "HEVC (H.265 Main 10, Level 5.1, High tier)";
        p.resolution = "3840 x 2160 (progressive)";
        p.color_hdr = "Dolby Vision Profile 8.1  -  BT.2020 nc  -  12-bit";
        p.audio_codec = "TrueHD 7.1 with Dolby Atmos (48 kHz, 24-bit)";
        p.channels = "7.1 (8 channels) + objects";
        p.sample_rate = "48 kHz";
        p.subtitles = "7 tracks  -  English SDH, French, German, Spanish, Italian";
        p.output = "Direct  -  3840 x 2160";
        p.renderer = "FFmpeg software decode (slice-threaded, 12 threads)";
        p.decoder = "Hardware (sceVideodec2)";
        p.upscaler = "AI (shader)";
        evo_rmlui_update_mediainfo(&p);
        evo_rmlui_render_mediainfo(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_mediainfo_stress.bmp", fb.data(), width, height);
    }
}

/* ------------------------------------------------------------------
 * Subtitle track picker, over video.
 * ------------------------------------------------------------------ */
static void render_subtitles_screen(std::vector<uint32_t>& fb, int width, int height) {
    std::fill(fb.begin(), fb.end(), 0xFF06090E);
    hide_nav();

    evo_rmlui_subtitles_params_t p;
    memset(&p, 0, sizeof(p));
    p.eyebrow = "SUBTITLES";
    p.title = "SELECT A SUBTITLE TRACK";
    p.size_str = "MEDIUM";
    p.preview_text = "The quick brown fox jumps over the lazy dog";
    p.preview_face = 1;

    struct Tr { const char* label; const char* detail; int cur; };
    static const Tr tr[6] = {
        { "OFF",                     "NO SUBTITLES",                 0 },
        { "English",                 "SRT  -  EMBEDDED  -  1,204 CUES", 1 },
        { "English (SDH)",           "PGS  -  EMBEDDED  -  1,410 CUES", 0 },
        { "French",                  "SRT  -  EXTERNAL  -  1,198 CUES", 0 },
        { "Spanish (Latin America)", "SRT  -  EXTERNAL  -  1,201 CUES", 0 },
        { "Director's commentary track transcript (English)", "ASS  -  EXTERNAL", 0 },
    };
    for (int i = 0; i < 6; i++) {
        p.tracks[i].label = tr[i].label;
        p.tracks[i].detail = tr[i].detail;
        p.tracks[i].is_current = tr[i].cur;
        p.tracks[i].is_focused = (i == 1);
        p.track_count++;
    }

    evo_rmlui_update_subtitles(&p);
    evo_rmlui_render_subtitles(fb.data(), width, height);
    save_bmp_24("output/uiview/rml_subtitles.bmp", fb.data(), width, height);

    /* #102 AUTO-SYNC row, in the order a run goes through: disabled (no
     * track selected), idle, analysing, done (framerate fix + offset). */
    struct SyncState {
        const char* file; const char* sync; const char* detail;
        int ext_current; int disabled;
    };
    static const SyncState st[4] = {
        { "rml_subtitles_autosync_disabled",  "SYNC: 0 ms",     "SELECT A TRACK",      0, 1 },
        { "rml_subtitles_autosync_idle",      "SYNC: 0 ms",     "MATCH TO AUDIO",      1, 0 },
        { "rml_subtitles_autosync_analysing", "SYNC: 0 ms",     "ANALYSING... 42%", 1, 0 },
        { "rml_subtitles_autosync_done",      "SYNC: +1800 ms  25->23.976 fps",
                                              "25->23.976 fps", 1, 0 },
    };
    for (const SyncState& s : st) {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_subtitles_params_t q;
        memset(&q, 0, sizeof(q));
        q.eyebrow = "SUBTITLE CONFIGURATION";
        q.title = "SUBTITLE TRACKS";
        q.size_str = "MEDIUM";
        q.sync_str = s.sync;
        q.preview_text = "The quick brown fox jumps over the lazy dog";
        q.preview_face = 1;
        q.track_count = 4;
        q.tracks[0] = { "SUBTITLES OFF", "Disable subtitles", !s.ext_current, 0, 0, 0 };
        q.tracks[1] = { "AUTO-SYNC",     s.detail,             0, 1, 1, s.disabled };
        q.tracks[2] = { "EXTERNAL SRT",  "1204 CUES",          s.ext_current, 0, 0, 0 };
        q.tracks[3] = { "eng - English", "Embedded Stream",    0, 0, 0, 0 };
        evo_rmlui_update_subtitles(&q);
        evo_rmlui_render_subtitles(fb.data(), width, height);
        save_bmp_24((std::string("output/uiview/") + s.file + ".bmp").c_str(),
                    fb.data(), width, height);
    }

    /* #110: a primary and a secondary track chosen. Each row says which line
     * of dialogue it is, and the secondary's own sync pill sits beside the
     * primary's. Focus is on the row that would become the secondary. */
    {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_subtitles_params_t q;
        memset(&q, 0, sizeof(q));
        q.eyebrow = "SUBTITLE CONFIGURATION";
        q.title = "SUBTITLE TRACKS";
        q.size_str = "MEDIUM";
        q.sync_str = "SYNC: 0 ms";
        q.sync2_str = "2ND: +300 ms";
        q.preview_text = "The quick brown fox jumps over the lazy dog";
        q.preview_face = 1;
        q.track_count = 6;
        q.tracks[0] = { "SUBTITLES OFF", "Disable subtitles", 0, 0, 0, 0, "" };
        q.tracks[1] = { "AUTO-SYNC",     "MATCH TO AUDIO",    0, 0, 1, 0, "" };
        q.tracks[2] = { "EXTERNAL SRT",  "1204 CUES",         0, 0, 0, 0, "" };
        q.tracks[3] = { "jpn - Japanese", "Embedded Stream",  1, 0, 0, 0, "PRIMARY" };
        q.tracks[4] = { "eng - English",  "Embedded Stream",  0, 1, 0, 0, "SECONDARY" };
        q.tracks[5] = { "spa - Spanish",  "Embedded Stream",  0, 0, 0, 0, "" };
        evo_rmlui_update_subtitles(&q);
        evo_rmlui_render_subtitles(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_subtitles_dual.bmp", fb.data(), width, height);
    }
}

/* ------------------------------------------------------------------
 * #16 stress: long strings on the screens the issue calls out.
 * ------------------------------------------------------------------ */
/* =========================================================================
 * #90: the provider host screen.
 *
 * This fixture is the whole reason provider-UI iteration can stay off
 * hardware, and it is deliberately NOT a mock. It drives the real thing:
 *
 *   - the real evo_provider_iptv vtable, reading a real iptv.conf
 *   - the real evo_net HTTP client, against a real HTTP server
 *     (tools/uiview_playback_rml.sh starts one on 127.0.0.1)
 *   - the real M3U parser, so the rows are parsed from a real playlist
 *   - the real bundle fetch, hash verification and cache write
 *   - the real Rml data model, the real provider document and the
 *     provider's own RCSS
 *
 * The only host substitutions are the two the dev image forces, both
 * documented where they are made: NO_OPENSSL (no https) and
 * EVO_PROVIDER_ART_NO_DECODE (no host FFmpeg, so posters render as the
 * no-artwork branch).
 *
 * Two shots: the provider's own bundle, and the embedded fallback skin with
 * a visible failure reason - because "a corrupt bundle falls back with a
 * message, never a blank screen" is a #90 acceptance criterion and a
 * criterion nobody can see is a criterion nobody checks.
 * ========================================================================= */
static void pump_provider(std::vector<uint32_t>& fb, int width, int height,
                          int frames) {
    for (int i = 0; i < frames; ++i) {
        evo_net_poll();
        evo_rmlui_provider_tick();
        std::fill(fb.begin(), fb.end(), 0xFF000000);
        evo_rmlui_provider_render(fb.data(), width, height);
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
}

/*
 * One provider shot, composited the way the console composites it.
 *
 * The navigation rail is a document in EVO's MAIN context, so it does not come
 * with the provider's own - ProviderHostScreen::render draws the provider and
 * then lays the rail over it. The preview has to do the same, or every
 * provider bundle is judged against a frame the console never shows: the 152dp
 * gutter EVO's screens leave for the rail reads as a stray left margin, and
 * "is this consistent with the rest of the app" cannot be answered from the
 * picture at all.
 */
static void provider_shot(std::vector<uint32_t>& fb, int width, int height,
                          const char* name) {
    evo_rmlui_provider_render(fb.data(), width, height);
    evo_rmlui_render_nav_overlay(fb.data(), width, height);
    std::string out = std::string("output/uiview/") + name + ".bmp";
    save_bmp_24(out.c_str(), fb.data(), width, height);
    std::cerr << "uiview: ok -> " << name << std::endl;
}

/*
 * A design mockup (tools/mockups/*.rml) laid over the live provider frame, in
 * its own Rml context so nothing in EVO's documents is touched. Preview only:
 * lets a proposed layout be judged with the real fonts, icons and the real
 * screen underneath before any of it is built.
 */
static void mock_shot(std::vector<uint32_t>& fb, int width, int height,
                      const char* doc_path, const char* name) {
    std::fill(fb.begin(), fb.end(), 0xFF000000);
    evo_rmlui_provider_render(fb.data(), width, height);
    evo_rmlui_render_nav_overlay(fb.data(), width, height);

    Rml::Context* ctx = Rml::CreateContext(std::string("mock_") + name,
                                           Rml::Vector2i(width, height));
    if (!ctx) { std::cerr << "uiview: mock context failed" << std::endl; return; }
    ctx->SetDensityIndependentPixelRatio(EvoRmlApp::Instance().DpRatio());
    Rml::ElementDocument* doc = ctx->LoadDocument(doc_path);
    if (!doc) {
        std::cerr << "uiview: could not load " << doc_path << std::endl;
        Rml::RemoveContext(ctx->GetName());
        return;
    }
    doc->Show();
    EvoRenderBridge* r = EvoRmlApp::Instance().RenderBridge();
    r->SetFramebuffer(fb.data());
    r->SetDimensions(width, height);
    ctx->Update();
    ctx->Update();
    r->FrameBegin();
    ctx->Render();
    r->FrameEnd();
    Rml::RemoveContext(ctx->GetName());

    std::string out = std::string("output/uiview/") + name + ".bmp";
    save_bmp_24(out.c_str(), fb.data(), width, height);
    std::cerr << "uiview: ok -> " << name << std::endl;
}

static void render_provider_screens(std::vector<uint32_t>& fb, int width, int height) {
    const char* root = std::getenv("EVO_DATA_DIR_OVERRIDE");
    if (!root || !*root) {
        std::cerr << "uiview: EVO_DATA_DIR_OVERRIDE unset - skipping provider "
                     "screens (run through tools/uiview_playback_rml.sh)"
                  << std::endl;
        return;
    }

    if (evo_provider_mgr_init() <= 0) {
        std::cerr << "uiview: no providers registered" << std::endl;
        return;
    }
    /* iptv.conf was staged by the shell script; is_configured() is true, but
     * the persisted enable flag defaults from it only on first load. */
    evo_provider_mgr_rebind();
    evo_provider_set_enabled("iptv", 1);

    /* Section 2 is the rail slot ProviderHostScreen occupies - it reports
     * ScreenId::EmbyBrowse, which ScreenManager::getSectionForScreen maps
     * there. Set before the first shot so provider_shot() has a rail to
     * composite. */
    set_nav(2, 0);

    /* --- IPTV unconfigured (Setup screen: URL & USB cards) -------------- */
    char conf_real[768];
    char conf_temp[768];
    std::snprintf(conf_real, sizeof conf_real, "%s/iptv.conf", root);
    std::snprintf(conf_temp, sizeof conf_temp, "%s/iptv.conf.tmp", root);
    std::rename(conf_real, conf_temp);
    evo_provider_mgr_rebind();
    evo_provider_set_enabled("iptv", 1);

    if (evo_rmlui_provider_open("iptv", width, height)) {
        pump_provider(fb, width, height, 10);
        provider_shot(fb, width, height, "rml_provider_iptv_setup");

        /* Press right to move focus to the USB card */
        evo_rmlui_provider_key(3 /* KeyRight */);
        pump_provider(fb, width, height, 2);
        provider_shot(fb, width, height, "rml_provider_iptv_setup_usb");

        evo_rmlui_provider_close();
    }
    std::rename(conf_temp, conf_real);
    evo_provider_mgr_rebind();
    evo_provider_set_enabled("iptv", 1);

    /* --- the provider's own bundle ------------------------------------- */
    if (evo_rmlui_provider_open("iptv", width, height)) {
        /* Enough frames for: the manifest GET, each asset GET, the cache
         * write, the reopen onto the real document, and the playlist GET. */
        pump_provider(fb, width, height, 90);
        /* And a few more, so the initial focus has definitely been seeded
         * before the first shot - it is taken on the render after the rows
         * arrive, and racing it produces a ring-less baseline. */
        pump_provider(fb, width, height, 4);
        provider_shot(fb, width, height, "rml_provider_iptv");

        /*
         * Two presses to the right. This is RmlUi's own spatial navigation
         * moving its own focus through the provider's own grid - the fixture
         * does not know how many cards there are per line and could not say
         * which one ends up focused.
         */
        evo_rmlui_provider_key(3 /* KeyRight */);
        pump_provider(fb, width, height, 2);
        evo_rmlui_provider_key(3 /* KeyRight */);
        pump_provider(fb, width, height, 2);
        provider_shot(fb, width, height, "rml_provider_iptv_focus");

        /*
         * Activate the focused group. Exercises the whole chain: the bundle's
         * data-event-click, the host's activate() callback, the folder push,
         * a second list_catalog against the parsed playlist, and the channel
         * treatment the bundle draws for a non-folder row.
         */
        evo_rmlui_provider_key(4 /* KeyAccept */);
        pump_provider(fb, width, height, 20);
        provider_shot(fb, width, height, "rml_provider_iptv_channels");

        /* A notice over a populated level: it must sit ABOVE the cards, never
         * behind them (the browser view is absolutely positioned). */
        evo_rmlui_provider_set_status("Could not reach the server - showing the last channel list", 1);
        pump_provider(fb, width, height, 3);
        provider_shot(fb, width, height, "rml_provider_iptv_notice");
        evo_rmlui_provider_set_status("", 0);
        pump_provider(fb, width, height, 2);

        /* The USB playlist list puts its hint in the same notice strip. */
        EvoRmlProviderHost::Instance().ShowUsbPlaylists(
            { "/mnt/usb0/Canais.m3u", "/mnt/usb0/iptv.m3u", "/mnt/usb0/news.m3u",
              "/mnt/usb0/sports.m3u", "/mnt/usb0/music.m3u", "/mnt/usb0/movies.m3u" });
        pump_provider(fb, width, height, 4);
        provider_shot(fb, width, height, "rml_provider_iptv_usb_list");

        /* Live TV options redesign - mockups over this channel frame. */
        mock_shot(fb, width, height, "tools/mockups/iptv_options.rml",   "mock_iptv_options");
        mock_shot(fb, width, height, "tools/mockups/iptv_guide.rml",     "mock_iptv_guide");
        mock_shot(fb, width, height, "tools/mockups/iptv_guide_box.rml", "mock_iptv_guide_box");

        /*
         * Walk Left off the left edge. The document must CONSUME each press
         * that moves focus and DECLINE the one that cannot, because
         * ProviderHostScreen reads that refusal as "give the navigation rail
         * focus" - the rail lives in EVO's main context and no provider
         * document can reach it. A build that consumes every Left strands the
         * user in the grid with no way back to the rail by d-pad, which is not
         * visible in any screenshot.
         */
        /* Two to the right first, so the walk back has to CONSUME presses
         * before it declines one - otherwise focus starts on the leftmost card
         * and a build that declines every Left would pass just as happily. */
        evo_rmlui_provider_key(3 /* KeyRight */);
        pump_provider(fb, width, height, 1);
        evo_rmlui_provider_key(3 /* KeyRight */);
        pump_provider(fb, width, height, 1);

        int left_presses = 0;
        bool declined = false;
        for (; left_presses < 8; ++left_presses) {
            if (evo_rmlui_provider_key(2 /* KeyLeft */) == 0) { declined = true; break; }
            pump_provider(fb, width, height, 1);
        }
        std::cerr << "uiview: provider Left declined after " << left_presses
                  << " press(es): " << (declined ? "yes (rail reachable)"
                                                 : "NO - rail unreachable")
                  << std::endl;

        evo_rmlui_provider_close();
    } else {
        std::cerr << "uiview: provider host would not open for 'iptv'" << std::endl;
    }

    /* --- the row window, past the point where it starts sliding -------- */
    /*
     * 120 groups against a 48-row cap, walked with the d-pad until the window
     * has had to slide several times.
     *
     * The shot is worth little on its own - one more grid of folder cards. The
     * value is in the "row window slide" lines the run prints and in the fact
     * that it gets there at all: the slide moves RmlUi's focus itself to
     * compensate for the rows shifting underneath it, and if that arithmetic is
     * wrong the focus either sticks at the window edge (no further slides are
     * logged) or runs away (the logged focus index jumps). Both are visible in
     * the output of a host run, and neither is visible in a screenshot.
     */
    {
        char big_conf[1024];
        std::snprintf(big_conf, sizeof big_conf,
                      "playlist=http://127.0.0.1:%s/media/iptv_big.m3u\n",
                      std::getenv("EVO_UIVIEW_PROVIDER_PORT")
                          ? std::getenv("EVO_UIVIEW_PROVIDER_PORT") : "18099");
        FILE* f = std::fopen(conf_real, "w");
        if (f) { std::fputs(big_conf, f); std::fclose(f); }
        evo_bundle_clear("iptv");
        evo_provider_mgr_rebind();
        evo_provider_set_enabled("iptv", 1);

        if (evo_rmlui_provider_open("iptv", width, height)) {
            pump_provider(fb, width, height, 60);
            /* Well past EVO_PROVIDER_ROW_WINDOW_MAX (48) so the window has to
             * grow to the cap and then slide repeatedly. */
            for (int i = 0; i < 80; ++i) {
                evo_rmlui_provider_key(1 /* KeyDown */);
                pump_provider(fb, width, height, 1);
            }
            provider_shot(fb, width, height, "rml_provider_iptv_scroll");

            /*
             * Into a group, so the level below is CHANNEL rows - the only rows
             * that carry art. Folder rows have no poster by design, so the
             * artwork path is not reachable from the level above no matter how
             * far it is scrolled.
             */
            evo_rmlui_provider_key(4 /* KeyAccept */);
            pump_provider(fb, width, height, 40);

            evo_rmlui_provider_close();
        } else {
            std::cerr << "uiview: provider host would not open for the big playlist"
                      << std::endl;
        }
    }

    /* --- the embedded fallback skin, with a reason on it ---------------- */
    {
        /* Point the provider at a bundle URL that is not there. The cache was
         * just populated, so it is cleared first - otherwise the cached copy
         * would (correctly) render and there would be nothing to see. */
        evo_bundle_clear("iptv");
        char conf[768];
        std::snprintf(conf, sizeof conf, "%s/iptv.conf", root);
        FILE* f = std::fopen(conf, "r");
        std::string keep;
        if (f) {
            char line[1024];
            while (std::fgets(line, sizeof line, f)) {
                if (std::strncmp(line, "bundle=", 7) == 0) continue;
                keep += line;
            }
            std::fclose(f);
        }
        f = std::fopen(conf, "w");
        if (f) {
            std::fputs(keep.c_str(), f);
            std::fputs("bundle=http://127.0.0.1:1/nothing/here\n", f);
            std::fclose(f);
        }
        evo_provider_mgr_rebind();

        if (evo_rmlui_provider_open("iptv", width, height)) {
            pump_provider(fb, width, height, 60);
            provider_shot(fb, width, height, "rml_provider_fallback");
            evo_rmlui_provider_close();
        }
    }

    evo_provider_art_clear();
    evo_provider_mgr_shutdown();

    /* Nav state is sticky across renders; hand it back hidden so it does not
     * bleed into the modal shots that follow. */
    hide_nav();
}

/*
 * EVO_UIVIEW_IPTV_SWEEP=<playlist.m3u>: open EVERY root row of a real playlist
 * and drive the same D-pad script inside each, printing where focus lands
 * after every press. Navigation bugs that only some groups hit (size, page
 * count, a partial last page) show up as a line that stops moving, jumps, or
 * loses focus - none of which a screenshot shows.
 */
static std::string sweep_focus() {
    const char* id = evo_rmlui_provider_get_focused_id();
    const char* t = evo_rmlui_provider_get_focused_title();
    std::string s = (id && *id) ? id : "-";
    if (t && *t) { s += "|"; s += std::string(t).substr(0, 18); }
    return s;
}

static int sweep_iptv(std::vector<uint32_t>& fb, int width, int height, const char* playlist) {
    const char* root = std::getenv("EVO_DATA_DIR_OVERRIDE");
    if (!root || !*root) { std::cerr << "sweep: EVO_DATA_DIR_OVERRIDE unset\n"; return 1; }
    char conf[768];
    std::snprintf(conf, sizeof conf, "%s/iptv.conf", root);
    if (FILE* f = std::fopen(conf, "w")) { std::fprintf(f, "playlist=%s\n", playlist); std::fclose(f); }
    if (evo_provider_mgr_init() <= 0) { std::cerr << "sweep: no providers\n"; return 1; }
    evo_provider_mgr_rebind();
    evo_provider_set_enabled("iptv", 1);

    auto key = [&](int k) { int r = evo_rmlui_provider_key(k); pump_provider(fb, width, height, 2); return r; };
    const char* names[] = {"U", "D", "L", "R", "X", "O", "S", "L1", "R1"};

    /* EVO_UIVIEW_IPTV_SWEEP_ROWS=0,3,8: only those root rows (a full sweep of
     * a big playlist is ~1 min per group on the CPU rasteriser). */
    std::vector<int> only;
    if (const char* rows = std::getenv("EVO_UIVIEW_IPTV_SWEEP_ROWS"))
        for (const char* q = rows; *q; ) { only.push_back(std::atoi(q)); while (*q && *q != ',') ++q; if (*q) ++q; }
    for (int target = 0; target < 64; ++target) {
        if (!only.empty() && std::find(only.begin(), only.end(), target) == only.end()) continue;
        if (!evo_rmlui_provider_open("iptv", width, height)) { std::cerr << "sweep: open failed\n"; return 1; }
        pump_provider(fb, width, height, 30);
        /* Reach root row `target`: Down moves a row of 4 (and flips pages at
         * the bottom row), Right moves a column. */
        for (int i = 0; i < target / 4; ++i) key(1);
        for (int i = 0; i < target % 4; ++i) key(3);
        std::string at = sweep_focus();
        if (at == "-" || evo_rmlui_provider_get_focused_is_folder() == 0) {
            std::cout << "root[" << target << "] end of root (" << at << ")\n";
            evo_rmlui_provider_close();
            break;
        }
        key(4);
        pump_provider(fb, width, height, 20);
        std::cout << "root[" << target << "] " << at << " -> " << sweep_focus() << "\n  ";
        static const int script[] = {3,3,3,3, 1,1,1, 2,2,2, 0,0,0, 8,8,7,7, 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1, 0,0,0,0,0,0, 5};
        for (int k : script) {
            int consumed = key(k);
            std::cout << names[k] << (consumed ? "" : "!") << ">" << sweep_focus() << " ";
        }
        std::cout << "\n";
        evo_rmlui_provider_close();
    }
    evo_provider_mgr_shutdown();
    return 0;
}

static void render_stress_screens(std::vector<uint32_t>& fb, int width, int height) {
    /* Player OSD: 55-char title + 76-char metadata must ellipsise, never
     * collide with the badge rack. */
    {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_playback_osd_params_t p;
        memset(&p, 0, sizeof(p));
        p.title = "The Lord of the Rings: The Return of the King (Extended Edition) - Special Extended DVD Edition, Disc One";
        p.metadata = "4H 23M LEFT  -  HEVC MAIN 10  -  DOLBY VISION P8  -  TRUEHD 7.1 ATMOS  -  48KHZ 24-BIT  -  BT.2020";
        p.res_badge = "4K UHD";
        p.hdr_badge = "DOLBY VISION";
        p.codec_badge = "HEVC 10-BIT";
        p.fps_badge = "23.976 FPS";
        p.audio_badge = "";
        p.position_sec = 1234.0;
        p.duration_sec = 15787.0;
        p.percentage = p.position_sec / p.duration_sec;
        p.paused = 0;
        p.scrub_active = 1;
        p.scrub_target = 0.62;
        p.audio_track = "TrueHD 7.1 Atmos";
        p.sub_track = "English (SDH)";
        p.view_mode = 0;
        p.show_stats = 1;
        p.alpha = 255;
        evo_rmlui_update_playback_params(&p);
        /* Render a couple of seconds of frames so the title marquee has laid
         * out (one-frame lag) and scrolled past its start dwell; grab a frame
         * mid-scroll and one near the far end. */
        for (int f = 0; f < 200; f++) {
            evo_rmlui_render_playback_osd(fb.data(), width, height);
            if (f == 110)
                save_bmp_24("output/uiview/rml_playback_stress.bmp",
                            fb.data(), width, height);
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
        save_bmp_24("output/uiview/rml_playback_stress_end.bmp",
                    fb.data(), width, height);
    }

    /*
     * Scrub -> commit, the transition itself.
     *
     * Reported on hardware 2026-09-18: after a seek the picture is right but
     * the bar restarts from the left. The C state cannot explain it - the time
     * text and the bar both derive from getPositionSeconds() - so this renders
     * the two frames either side of the commit with an identical position and
     * compares the fill. Same position, same percentage, only scrub_active
     * differs; the bar must not move.
     */
    {
        const double dur = 15787.0, at = 8000.0;
        evo_playback_osd_params_t p;
        memset(&p, 0, sizeof(p));
        p.title = "Scrub commit";
        p.metadata = "";
        p.duration_sec = dur;
        p.position_sec = at;
        p.percentage = at / dur;
        p.alpha = 255;
        p.audio_track = "";
        p.sub_track = "";

        p.scrub_active = 1;
        p.scrub_target = at;
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_update_playback_params(&p);
        for (int f = 0; f < 3; f++) evo_rmlui_render_playback_osd(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_playback_commit_before.bmp", fb.data(), width, height);

        p.scrub_active = 0;
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_update_playback_params(&p);
        evo_rmlui_render_playback_osd(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_playback_commit_after1.bmp", fb.data(), width, height);
        for (int f = 0; f < 3; f++) evo_rmlui_render_playback_osd(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_playback_commit_after4.bmp", fb.data(), width, height);
    }

    /* Browser inspector: long filename + long codec value. */
    {
        std::vector<uint32_t> preview = make_demo_art(560, 315, 17);
        std::fill(fb.begin(), fb.end(), 0xFF0E0906);
        set_nav(1, 0);
        evo_rmlui_browser_params_t p;
        memset(&p, 0, sizeof(p));
        p.path = "/usb0/Movies/Peter Jackson/The Lord of the Rings Extended Editions";
        p.title = "USB DRIVE";
        p.total_count = 3;
        p.cursor_index = 0;
        p.rows[0].name = "The.Lord.of.the.Rings.The.Return.of.the.King.2003.Extended.2160p.DV.mkv";
        p.rows[0].detail = "MKV - 63.2 GB - 4H 23M - HEVC - TrueHD 7.1 Atmos";
        p.rows[0].icon_path = "projects/evoplayer/assets/icons/icon_resume.png";
        p.rows[0].progress = 240;
        p.rows[0].is_focused = 1;
        p.row_count = 1;
        p.ins_name = "The.Lord.of.the.Rings.The.Return.of.the.King.2003.Extended.2160p.DV.mkv";
        p.ins_kind = "VIDEO";
        p.ins_ext = "MKV";
        p.ins_preview_badge = "4H 23M";
        p.ins_preview = preview.data();
        p.ins_preview_w = 560;
        p.ins_preview_h = 315;
        struct KV { const char* k; const char* v; };
        static const KV props[7] = {
            { "SIZE",       "63.2 GB" },
            { "CONTAINER",  "MATROSKA (WEBM-COMPATIBLE)" },
            { "DURATION",   "04:23:07" },
            { "RESOLUTION", "3840 x 2160 progressive" },
            { "VIDEO",      "HEVC (H.265 Main 10, Level 5.1)" },
            { "AUDIO",      "TrueHD 7.1 + Dolby Atmos objects" },
            { "SUBTITLES",  "7 (English SDH, French, German...)" },
        };
        for (int i = 0; i < 7; i++) {
            p.ins_props[i].key = props[i].k;
            p.ins_props[i].value = props[i].v;
            p.ins_prop_count++;
        }
        evo_rmlui_update_browser(&p);
        evo_rmlui_render_browser(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_browser_stress.bmp", fb.data(), width, height);
    }

    /* Settings row: long title + long value badge. */
    {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        set_nav(5, 0);
        evo_rmlui_settings_params_t s;
        memset(&s, 0, sizeof(s));
        s.title = "PLAYBACK & VIDEO";
        s.subtitle = "SETTINGS  -  PROFILES, ASPECT RATIO & RESUME";
        s.counter = "1 OF 4";
        s.rail_active_idx = 5;
        s.row_count = 3;
        s.rows[0].title = "PLAYBACK PROFILE FOR HIGH BITRATE 4K HDR CONTENT";
        s.rows[0].detail = "TUNES THE DECODER, CONVERTER AND PRESENT PATH TOGETHER";
        s.rows[0].icon_path = "projects/evoplayer/assets/icons/icon_settings.png";
        s.rows[0].badge = "Cinephile - HDR passthrough, 24fps judder-free, max threads";
        s.rows[0].has_chevron = 1;
        s.rows[0].is_focused = 1;
        s.rows[1].title = "DEFAULT ASPECT RATIO";
        s.rows[1].detail = "FIT, FILL OR STRETCH";
        s.rows[1].icon_path = "projects/evoplayer/assets/icons/icon_aspect.png";
        s.rows[1].badge = "FIT TO SCREEN (PRESERVE ASPECT RATIO)";
        s.rows[1].has_chevron = 1;
        s.rows[2].title = "RESUME PLAYBACK";
        s.rows[2].detail = "REMEMBER PLAYBACK POSITION PER FILE ACROSS APP RESTARTS AND CONSOLE REBOOTS";
        s.rows[2].icon_path = "projects/evoplayer/assets/icons/icon_resume.png";
        s.rows[2].kind = EVO_RMLUI_ROW_TOGGLE;
        s.rows[2].toggle_on = 1;
        s.rows[2].has_chevron = 1;
        evo_rmlui_update_settings(&s);
        evo_rmlui_render_settings(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_settings_stress.bmp", fb.data(), width, height);
    }

    /* Changelog detail tagline: long. */
    {
        std::fill(fb.begin(), fb.end(), 0xFF0E0906);
        set_nav(6, 0);
        evo_rmlui_changelog_params_t p;
        memset(&p, 0, sizeof(p));
        p.title = "CHANGELOG";
        p.subtitle = "WHAT CHANGED IN EACH RELEASE";
        p.release_total = 1;
        p.cursor_index = 0;
        p.releases[0].version = "0.8.0";
        p.releases[0].tagline = "RMLUI PARITY SIGN-OFF, TEXT CLAMPING, AND THE LEGACY IMMEDIATE-MODE RENDERER RETIRED";
        p.releases[0].date = "SEPTEMBER 2026";
        p.releases[0].is_focused = 1;
        p.release_count = 1;
        p.detail_version = "0.8.0";
        p.detail_tagline = "RMLUI PARITY SIGN-OFF, TEXT CLAMPING, AND THE LEGACY IMMEDIATE-MODE RENDERER RETIRED";
        p.item_total = 2;
        p.items[0].kind = "IMPROVED";
        p.items[0].text = "EVERY DYNAMIC STRING NOW ELLIPSISES OR MARQUEES INSTEAD OF COLLIDING WITH ADJACENT WIDGETS";
        p.items[1].kind = "REMOVED";
        p.items[1].text = "ui/src/evo_screens.c AND ui/src/evo_chrome.c - THE LEGACY SDF SCREEN RENDERER";
        p.item_count = 2;
        evo_rmlui_update_changelog(&p);
        evo_rmlui_render_changelog(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_changelog_stress.bmp", fb.data(), width, height);
    }

    /* Launch hero: long title. */
    {
        std::fill(fb.begin(), fb.end(), 0xFF0E0906);
        set_nav(0, 0);
        evo_rmlui_launch_params_t p;
        memset(&p, 0, sizeof(p));
        p.app_name = "EVO PLAYER";
        p.version = "v0.11.0";
        p.clock = "21:48";
        p.theme_name = "MIDNIGHT";
        p.hero_eyebrow = "CONTINUE WATCHING";
        p.hero_title = "The Lord of the Rings: The Return of the King (Extended Edition)";
        p.hero_detail = "4H 23M LEFT  -  HEVC MAIN 10  -  DOLBY VISION  -  TRUEHD 7.1 ATMOS  -  48 KHZ 24-BIT";
        p.hero_action = "RESUME";
        p.hero_progress = 240;
        p.hero_focused = 1;
        p.library_visible = EVO_UIVIEW_LIB_N;
        static const char* lt[6] = { "BROWSE", "RECENT", "FAVORITES", "EMBY", "SETTINGS", "ABOUT" };
        for (int i = 0; i < 6; i++) {
            p.library[i].title = lt[i];
            p.library[i].detail = "";
            p.library[i].icon_path = "projects/evoplayer/assets/icons/icon_settings.png";
            p.library[i].progress = -1;
        }
        evo_rmlui_update_launch(&p);
        evo_rmlui_render_launch(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_launch_stress.bmp", fb.data(), width, height);
    }
}

/* ------------------------------------------------------------------
 * Regression pass — screens whose bug only shows up in SEQUENCE.
 *
 * Everything above renders each screen roughly once, which is exactly why two
 * state-leak bugs survived the harness:
 *
 *   rml_launch_recent_first /  The same home screen either side of a detour
 *   rml_launch_recent_return   through the image viewer and the player. The
 *                              clip mask that rounds a poster to its card only
 *                              wrote the pixels the geometry covered, so the
 *                              corners kept whatever an earlier screen's mask
 *                              had left there and the posters came back square.
 *                              The two must be pixel-identical:
 *                                tools/shot.py diff rml_launch_recent_first.bmp \
 *                                                   rml_launch_recent_return.bmp
 *
 *   rml_playback_after_image   Playback OSD entered straight from the image
 *                              viewer. image.rml was in no other screen's hide
 *                              list, so it stayed visible underneath and painted
 *                              the whole frame through the OSD's transparent
 *                              background - on the console, the last photo you
 *                              opened instead of the film. The film here is the
 *                              green fill; any of the photo's magenta/orange
 *                              gradient showing through is the bug.
 * ------------------------------------------------------------------ */
static void render_regression_screens(std::vector<uint32_t>& fb, int width, int height) {
    /* --- home screen, before and after a detour through other screens --- */
    auto draw_home = [&](const char* out) {
        evo_rmlui_nav_params_t nav;
        memset(&nav, 0, sizeof(nav));
        nav.active_section = 0;   /* HOME */
        nav.cursor_index = 0;
        nav.visible = 1;
        nav.rail_focused = 0;
        evo_rmlui_update_nav(&nav);

        std::fill(fb.begin(), fb.end(), 0xFF0E0906);
        evo_rmlui_launch_params_t p;
        launch_build(p, 1, 2, true);          /* same shot as rml_launch_recent */
        evo_rmlui_update_launch(&p);
        evo_rmlui_render_launch(fb.data(), width, height);
        save_bmp_24(out, fb.data(), width, height);
    };

    /* The pair is rendered here rather than diffed against rml_launch_recent
     * from the top of the run, because the theme fixtures in between change the
     * palette - the whole screen would differ for a reason that is not a bug. */
    draw_home("output/uiview/rml_launch_recent_first.bmp");

    /* The resume dialog is the mask writer that matters here: its panel is
     * rounded + overflow:hidden and it lands right on top of the shelves, which
     * is why "play something, come back" was the repro. */
    {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_dialog_params_t d;
        memset(&d, 0, sizeof(d));
        d.eyebrow = "RESUME PLAYBACK";
        d.title = "Blade Runner 2049 (2017)";
        d.detail = "STOPPED AT 02:22:15 OF 09:56:00";
        d.progress_pct = 0.35;
        d.action_count = 2;
        d.actions[0] = { "projects/evoplayer/assets/icons/btn_cross.png", "RESUME", 1 };
        d.actions[1] = { "projects/evoplayer/assets/icons/btn_circle.png", "START OVER", 0 };
        evo_rmlui_update_dialog(&d);
        evo_rmlui_render_dialog(fb.data(), width, height);
    }

    /* --- image viewer, back out, play a video --- */
    {
        static std::vector<uint32_t> img(640 * 400);
        for (int y = 0; y < 400; y++)
            for (int x = 0; x < 640; x++)
                img[y * 640 + x] = 0xFF000000u | 0x00FF00FFu;   /* flat magenta */
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_image_params_t ip;
        memset(&ip, 0, sizeof(ip));
        ip.title = "sunset-over-the-bay.jpg";
        ip.pixels = img.data();
        ip.w = 640; ip.h = 400; ip.loaded = 1;
        evo_rmlui_update_image(&ip);
        evo_rmlui_render_image(fb.data(), width, height);

        /* Now the player. The scratch the OSD rasterises into starts transparent
         * over the video quad; here a flat green stands in for the film. */
        std::fill(fb.begin(), fb.end(), 0xFF1E7A32);
        evo_playback_osd_params_t p;
        memset(&p, 0, sizeof(p));
        p.title = "Blade Runner 2049";
        p.metadata = "1H 42M LEFT";
        p.position_sec = 1234.0;
        p.duration_sec = 9780.0;
        p.percentage = p.position_sec / p.duration_sec;
        p.paused = 1;
        p.alpha = 255;
        evo_rmlui_update_playback_params(&p);
        evo_rmlui_render_playback_osd(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_playback_after_image.bmp", fb.data(), width, height);
    }

    /* Home again, after the image viewer + the player have both drawn clip
     * masks over it. Must be byte-identical to rml_launch_recent_first. */
    draw_home("output/uiview/rml_launch_recent_return.bmp");
}

int main(int argc, char** argv) {
    /*
     * Render size is overridable so the host can reproduce the console's scale.
     * The PS5 renders at 3840x2160, i.e. a dp ratio of 2.0, while this harness
     * defaulted to 1080p at ratio 1.0 - so any layout that depends on scale
     * looked correct here and wrong on hardware, with no way to see it without
     * a console round trip.
     *
     *   EVO_UIVIEW_SIZE=3840x2160 ./tools/uiview_playback_rml.sh
     */
    int width = 1920;
    int height = 1080;
    if (const char* sz = std::getenv("EVO_UIVIEW_SIZE")) {
        int w = 0, h = 0;
        if (std::sscanf(sz, "%dx%d", &w, &h) == 2 && w >= 640 && h >= 360) {
            width = w;
            height = h;
            std::cerr << "uiview: render size " << width << "x" << height << std::endl;
        } else {
            std::cerr << "uiview: bad EVO_UIVIEW_SIZE '" << sz << "', using 1920x1080" << std::endl;
        }
    }
    std::vector<uint32_t> fb(width * height, 0xFF06090E);

    if (!evo_rmlui_init(width, height)) {
        std::cerr << "Failed to initialize RmlUi playback engine!" << std::endl;
        return 1;
    }

    if (const char* pl = std::getenv("EVO_UIVIEW_IPTV_SWEEP")) {
        int rc = sweep_iptv(fb, width, height, pl);
        evo_rmlui_shutdown();
        return rc;
    }

    /* EVO_UIVIEW_ONLY=playback,toast renders only those groups (a full run is ~90
     * pictures and takes minutes). Unset = everything. Groups: launch list browser
     * playback changelog reader surround dialog toast debug mediainfo subtitles
     * stress provider misc (the keyboard, image viewer and the rest below). */
    const char* only_env = std::getenv("EVO_UIVIEW_ONLY");
    auto want = [&](const char* group) {
        if (!only_env) return true;
        const size_t n = std::strlen(group);
        for (const char* p = only_env; *p;) {
            const char* e = std::strchr(p, ',');
            const size_t len = e ? (size_t)(e - p) : std::strlen(p);
            if (len == n && std::strncmp(p, group, n) == 0) return true;
            if (!e) break;
            p = e + 1;
        }
        return false;
    };

    if (want("launch"))     render_launch_screens(fb, width, height);
    if (want("list"))       render_list_screens(fb, width, height);
    if (want("browser"))    render_browser_screen(fb, width, height);
    if (want("playback"))   render_playback_screen(fb, width, height);
    if (want("changelog"))  render_changelog_screen(fb, width, height);
    if (want("reader"))     render_reader_screen(fb, width, height);
    if (want("surround"))   render_surround_screen(fb, width, height);
    if (want("dialog"))     render_dialog_screens(fb, width, height);
    if (want("toast"))      render_toast_screens(fb, width, height);
    if (want("debug"))      render_debug_overlay_screen(fb, width, height);
    if (want("mediainfo"))  render_mediainfo_screen(fb, width, height);
    if (want("subtitles"))  render_subtitles_screen(fb, width, height);
    if (want("stress"))     render_stress_screens(fb, width, height);
    if (want("provider"))   render_provider_screens(fb, width, height);
    if (!want("misc")) {
        evo_rmlui_shutdown();
        return 0;
    }

    /* #81: virtual keyboard modal over a screen */
    {
        std::fill(fb.begin(), fb.end(), 0xFF0A0E16);
        evo_keyboard_params_t k;
        memset(&k, 0, sizeof(k));
        k.visible = 1;
        k.title = "SEARCH IN DIRECTORY";
        k.text = "blade runner";
        k.mode_label = "LOWERCASE";
        static const char* rows[4] = { "1234567890", "qwertyuiop", "asdfghjkl.", "zxcvbnm_-:" };
        static const char* acts[6] = { "123 / ABC", "SPACE", "BACKSPACE", "CLEAR", "CANCEL", "DONE" };
        for (int i = 0; i < 4; i++) k.rows[i] = rows[i];
        for (int i = 0; i < 6; i++) k.action_labels[i] = acts[i];
        k.len = 12; k.max_len = 48;
        k.focus_row = 2; k.focus_col = 3;   /* 'f' */
        k.show_caret = 1;
        evo_rmlui_update_keyboard(&k);
        evo_rmlui_render_keyboard(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_keyboard.bmp", fb.data(), width, height);

        k.focus_row = 4; k.focus_col = 5;   /* DONE */
        evo_rmlui_update_keyboard(&k);
        std::fill(fb.begin(), fb.end(), 0xFF0A0E16);
        evo_rmlui_render_keyboard(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_keyboard_done.bmp", fb.data(), width, height);

        k.visible = 0;
        evo_rmlui_update_keyboard(&k);
    }

    /* #81: image viewer */
    {
        static std::vector<uint32_t> img(640 * 400);
        for (int y = 0; y < 400; y++)
            for (int x = 0; x < 640; x++)
                img[y * 640 + x] = 0xFF000000u | (uint32_t)(x * 255 / 640)
                                 | ((uint32_t)(y * 255 / 400) << 8)
                                 | ((uint32_t)(160) << 16);
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_image_params_t ip;
        memset(&ip, 0, sizeof(ip));
        ip.title = "sunset-over-the-bay.jpg";
        ip.pixels = img.data();
        ip.w = 640; ip.h = 400; ip.loaded = 1;
        evo_rmlui_update_image(&ip);
        evo_rmlui_render_image(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_image_viewer.bmp", fb.data(), width, height);

        memset(&ip, 0, sizeof(ip));
        ip.title = "broken-file.bmp";
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_update_image(&ip);
        evo_rmlui_render_image(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_image_error.bmp", fb.data(), width, height);
    }

    set_nav(5, 0);

    /* Settings rows (#118): one helper so each fixture below reads like the
     * section list in SettingsScreen.cpp's kSections/makeDef(). */
    auto settings_row = [](evo_rmlui_settings_row_t& r, const char* title, const char* detail,
                           const char* icon, int kind, const char* badge, int on) {
        r.title = title;
        r.detail = detail;
        r.icon_path = icon;
        r.kind = kind;
        r.badge = badge;
        r.toggle_on = on;
        r.has_chevron = (kind == EVO_RMLUI_ROW_VALUE || kind == EVO_RMLUI_ROW_ACTION) ? 1 : 0;
    };

    // 1. Settings Main Hub - sidebar owns the cursor, the detail pane previews section 0
    {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_settings_params_t set;
        memset(&set, 0, sizeof(set));
        set.title = "VIDEO & DISPLAY";
        set.subtitle = "DECODER, UPSCALING, 120 HZ & HDR";
        set.counter = "7 SETTINGS";
        set.rail_active_idx = 5;
        set.section_active = 0;
        set.sidebar_focused = 1;
        set.rail_focused = 0;
        set.row_count = 7;
        settings_row(set.rows[0], "DEFAULT ASPECT RATIO", "HOW VIDEO FILLS THE SCREEN", "projects/evoplayer/assets/icons/icon_aspect.png", EVO_RMLUI_ROW_VALUE, "FIT", 0);
        settings_row(set.rows[1], "RESUME PLAYBACK", "REMEMBER PLAYBACK POSITION", "projects/evoplayer/assets/icons/icon_resume.png", EVO_RMLUI_ROW_TOGGLE, "", 1);
        settings_row(set.rows[2], "VIDEO DECODER", "WHICH BACKEND DECODES VIDEO", "projects/evoplayer/assets/icons/icon_cpu.png", EVO_RMLUI_ROW_VALUE, "AUTO", 0);
        settings_row(set.rows[3], "UPSCALING", "SHARPEN VIDEO SMALLER THAN THE SCREEN", "projects/evoplayer/assets/icons/icon_sparkles.png", EVO_RMLUI_ROW_VALUE, "SHARP", 0);
        settings_row(set.rows[4], "AI NETWORK", "ONLY USED WHEN UPSCALING IS SET TO AI", "projects/evoplayer/assets/icons/icon_brain.png", EVO_RMLUI_ROW_VALUE, "AUTO", 0);
        set.rows[4].is_disabled = 1;
        settings_row(set.rows[5], "120 HZ OUTPUT", "5:5 PULLDOWN FOR 24 FPS & 120 FPS UI", "projects/evoplayer/assets/icons/icon_gauge.png", EVO_RMLUI_ROW_VALUE, "OFF", 0);
        settings_row(set.rows[6], "HDR OUTPUT", "HDR10 TO THE TV WHILE HDR VIDEO PLAYS", "projects/evoplayer/assets/icons/icon_sun.png", EVO_RMLUI_ROW_VALUE, "AUTO", 0);

        evo_rmlui_update_settings(&set);
        evo_rmlui_render_settings(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_settings_main.bmp", fb.data(), width, height);
    }

    // 2. Video & Display
    {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_settings_params_t set;
        memset(&set, 0, sizeof(set));
        set.title = "VIDEO & DISPLAY";
        set.subtitle = "DECODER, UPSCALING, 120 HZ & HDR";
        set.counter = "7 SETTINGS";
        set.rail_active_idx = 5;
        set.section_active = 0;
        set.sidebar_focused = 0;
        set.rail_focused = 0;
        set.row_count = 7;
        settings_row(set.rows[0], "DEFAULT ASPECT RATIO", "HOW VIDEO FILLS THE SCREEN", "projects/evoplayer/assets/icons/icon_aspect.png", EVO_RMLUI_ROW_VALUE, "FIT", 0);
        settings_row(set.rows[1], "RESUME PLAYBACK", "REMEMBER PLAYBACK POSITION", "projects/evoplayer/assets/icons/icon_resume.png", EVO_RMLUI_ROW_TOGGLE, "", 1);
        settings_row(set.rows[2], "VIDEO DECODER", "WHICH BACKEND DECODES VIDEO", "projects/evoplayer/assets/icons/icon_cpu.png", EVO_RMLUI_ROW_VALUE, "AUTO", 0);
        settings_row(set.rows[3], "UPSCALING", "SHARPEN VIDEO SMALLER THAN THE SCREEN", "projects/evoplayer/assets/icons/icon_sparkles.png", EVO_RMLUI_ROW_VALUE, "SHARP", 0);
        settings_row(set.rows[4], "AI NETWORK", "ONLY USED WHEN UPSCALING IS SET TO AI", "projects/evoplayer/assets/icons/icon_brain.png", EVO_RMLUI_ROW_VALUE, "AUTO", 0);
        set.rows[4].is_disabled = 1;
        settings_row(set.rows[5], "120 HZ OUTPUT", "5:5 PULLDOWN FOR 24 FPS & 120 FPS UI", "projects/evoplayer/assets/icons/icon_gauge.png", EVO_RMLUI_ROW_VALUE, "OFF", 0);
        settings_row(set.rows[6], "HDR OUTPUT", "HDR10 TO THE TV WHILE HDR VIDEO PLAYS", "projects/evoplayer/assets/icons/icon_sun.png", EVO_RMLUI_ROW_VALUE, "AUTO", 0);
        set.rows[0].is_focused = 1;

        evo_rmlui_update_settings(&set);
        evo_rmlui_render_settings(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_settings_playback.bmp", fb.data(), width, height);
    }

    // 2b. Audio (#118)
    {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_settings_params_t set;
        memset(&set, 0, sizeof(set));
        set.title = "AUDIO";
        set.subtitle = "OUTPUT CHANNELS, SPEAKERS & SOUNDS";
        set.counter = "3 SETTINGS";
        set.rail_active_idx = 5;
        set.section_active = 1;
        set.sidebar_focused = 0;
        set.rail_focused = 0;
        set.row_count = 3;
        settings_row(set.rows[0], "OUTPUT CHANNELS", "STEREO DOWNMIXES 5.1 & 7.1 TO 2.0", "projects/evoplayer/assets/icons/icon_volume.png", EVO_RMLUI_ROW_VALUE, "AUTO", 0);
        settings_row(set.rows[1], "SURROUND SOUND TEST", "5.1 & 7.1 SPEAKER CHANNEL VERIFICATION", "projects/evoplayer/assets/icons/icon_speaker.png", EVO_RMLUI_ROW_ACTION, "OPEN", 0);
        settings_row(set.rows[2], "NAVIGATION SOUNDS", "AUDIO FEEDBACK ON D-PAD & BUTTONS", "projects/evoplayer/assets/icons/icon_listener.png", EVO_RMLUI_ROW_TOGGLE, "", 1);
        set.rows[0].is_focused = 1;

        evo_rmlui_update_settings(&set);
        evo_rmlui_render_settings(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_settings_audio.bmp", fb.data(), width, height);
    }

    // 2c. Audio with OUTPUT CHANNELS expanded
    {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_settings_params_t set;
        memset(&set, 0, sizeof(set));
        set.title = "AUDIO";
        set.subtitle = "OUTPUT CHANNELS, SPEAKERS & SOUNDS";
        set.counter = "3 SETTINGS";
        set.rail_active_idx = 5;
        set.section_active = 1;
        set.sidebar_focused = 0;
        set.rail_focused = 0;
        set.row_count = 5;
        settings_row(set.rows[0], "OUTPUT CHANNELS", "STEREO DOWNMIXES 5.1 & 7.1 TO 2.0", "projects/evoplayer/assets/icons/icon_volume.png", EVO_RMLUI_ROW_VALUE, "AUTO", 0);
        settings_row(set.rows[1], "AUTO", "", "", EVO_RMLUI_ROW_OPTION, "", 1);
        settings_row(set.rows[2], "STEREO (2.0)", "", "", EVO_RMLUI_ROW_OPTION, "", 0);
        settings_row(set.rows[3], "SURROUND SOUND TEST", "5.1 & 7.1 SPEAKER CHANNEL VERIFICATION", "projects/evoplayer/assets/icons/icon_speaker.png", EVO_RMLUI_ROW_ACTION, "OPEN", 0);
        settings_row(set.rows[4], "NAVIGATION SOUNDS", "AUDIO FEEDBACK ON D-PAD & BUTTONS", "projects/evoplayer/assets/icons/icon_listener.png", EVO_RMLUI_ROW_TOGGLE, "", 1);
        set.rows[0].is_focused = 1;

        evo_rmlui_update_settings(&set);
        evo_rmlui_render_settings(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_settings_audio_expanded.bmp", fb.data(), width, height);
    }

    // 3. Subtitles
    {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_settings_params_t set;
        memset(&set, 0, sizeof(set));
        set.title = "SUBTITLES";
        set.subtitle = "PREFERENCES & APPEARANCE";
        set.counter = "4 SETTINGS";
        set.rail_active_idx = 5;
        set.section_active = 2;
        set.sidebar_focused = 0;
        set.rail_focused = 0;
        set.row_count = 4;
        settings_row(set.rows[0], "AUTO SUBTITLES", "AUTOMATICALLY LOAD SUBTITLES ON PLAYBACK", "projects/evoplayer/assets/icons/icon_subtitles.png", EVO_RMLUI_ROW_TOGGLE, "", 1);
        settings_row(set.rows[1], "DEFAULT FONT STYLE", "ON-SCREEN TEXT TYPEFACE", "projects/evoplayer/assets/icons/icon_type.png", EVO_RMLUI_ROW_VALUE, "STANDARD", 0);
        settings_row(set.rows[2], "SECONDARY SUBTITLE POSITION", "WHERE THE SECOND LINE OF DIALOGUE GOES", "projects/evoplayer/assets/icons/icon_subtitles.png", EVO_RMLUI_ROW_VALUE, "STACKED ABOVE", 0);
        settings_row(set.rows[3], "SECONDARY SUBTITLE COLOUR", "KEEPS THE TWO LINES APART", "projects/evoplayer/assets/icons/icon_palette.png", EVO_RMLUI_ROW_VALUE, "YELLOW", 0);
        set.rows[0].is_focused = 1;

        evo_rmlui_update_settings(&set);
        evo_rmlui_render_settings(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_settings_subtitles.bmp", fb.data(), width, height);
    }

    // 4. Interface & Storage
    {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_settings_params_t set;
        memset(&set, 0, sizeof(set));
        set.title = "INTERFACE & STORAGE";
        set.subtitle = "THEMES, CONTROLS & BROWSING";
        set.counter = "5 SETTINGS";
        set.rail_active_idx = 5;
        set.section_active = 3;
        set.sidebar_focused = 0;
        set.rail_focused = 0;
        set.row_count = 5;
        settings_row(set.rows[0], "THEME", "COLOR PALETTE & ACCENTS", "projects/evoplayer/assets/icons/icon_palette.png", EVO_RMLUI_ROW_VALUE, "MIDNIGHT OBSIDIAN", 0);
        settings_row(set.rows[1], "CONTROLLER LIGHTBAR", "DUALSENSE LIGHT FOLLOWS THE THEME ACCENT", "projects/evoplayer/assets/icons/icon_gamepad.png", EVO_RMLUI_ROW_TOGGLE, "", 1);
        settings_row(set.rows[2], "FOLDERS FIRST", "USB FILE BROWSER SORTING", "projects/evoplayer/assets/icons/icon_folder.png", EVO_RMLUI_ROW_TOGGLE, "", 1);
        settings_row(set.rows[3], "KEYBOARD INPUT", "TEXT ENTRY METHOD", "projects/evoplayer/assets/icons/icon_keyboard.png", EVO_RMLUI_ROW_VALUE, "VIRTUAL KEYBOARD", 0);
        settings_row(set.rows[4], "ASK WHICH LIVE STREAM", "PICK THE FORMAT AND QUALITY WHEN YOU OPEN A CHANNEL", "projects/evoplayer/assets/icons/icon_tv.png", EVO_RMLUI_ROW_TOGGLE, "", 1);
        set.rows[0].is_focused = 1;

        evo_rmlui_update_settings(&set);
        evo_rmlui_render_settings(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_settings_interface.bmp", fb.data(), width, height);
    }

    // Interface with the THEME row expanded - every choice visible at once
    {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_settings_params_t set;
        memset(&set, 0, sizeof(set));
        set.title = "INTERFACE & STORAGE";
        set.subtitle = "THEMES, CONTROLS & BROWSING";
        set.counter = "5 SETTINGS";
        set.rail_active_idx = 5;
        set.section_active = 3;
        set.sidebar_focused = 0;
        set.rail_focused = 0;
        set.row_count = 12;
        settings_row(set.rows[0], "THEME", "COLOR PALETTE & ACCENTS", "projects/evoplayer/assets/icons/icon_palette.png", EVO_RMLUI_ROW_VALUE, "MIDNIGHT OBSIDIAN", 0);
        settings_row(set.rows[1], "MIDNIGHT OBSIDIAN", "", "", EVO_RMLUI_ROW_OPTION, "", 1);
        settings_row(set.rows[2], "SAPPHIRE BLUE", "", "", EVO_RMLUI_ROW_OPTION, "", 0);
        settings_row(set.rows[3], "AURORA", "", "", EVO_RMLUI_ROW_OPTION, "", 0);
        settings_row(set.rows[4], "CARBON", "", "", EVO_RMLUI_ROW_OPTION, "", 0);
        settings_row(set.rows[5], "EMBER", "", "", EVO_RMLUI_ROW_OPTION, "", 0);
        settings_row(set.rows[6], "MONO SLATE", "", "", EVO_RMLUI_ROW_OPTION, "", 0);
        settings_row(set.rows[7], "DEEP VIOLET", "", "", EVO_RMLUI_ROW_OPTION, "", 0);
        settings_row(set.rows[8], "CONTROLLER LIGHTBAR", "DUALSENSE LIGHT FOLLOWS THE THEME ACCENT", "projects/evoplayer/assets/icons/icon_gamepad.png", EVO_RMLUI_ROW_TOGGLE, "", 1);
        settings_row(set.rows[9], "FOLDERS FIRST", "USB FILE BROWSER SORTING", "projects/evoplayer/assets/icons/icon_folder.png", EVO_RMLUI_ROW_TOGGLE, "", 1);
        settings_row(set.rows[10], "KEYBOARD INPUT", "TEXT ENTRY METHOD", "projects/evoplayer/assets/icons/icon_keyboard.png", EVO_RMLUI_ROW_VALUE, "VIRTUAL KEYBOARD", 0);
        settings_row(set.rows[11], "ASK WHICH LIVE STREAM", "PICK THE FORMAT AND QUALITY WHEN YOU OPEN A CHANNEL", "projects/evoplayer/assets/icons/icon_tv.png", EVO_RMLUI_ROW_TOGGLE, "", 1);
        set.rows[0].is_focused = 1;

        evo_rmlui_update_settings(&set);
        evo_rmlui_render_settings(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_settings_theme_expanded.bmp", fb.data(), width, height);
    }

    // 5. System & Diagnostics
    {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_settings_params_t set;
        memset(&set, 0, sizeof(set));
        set.title = "SYSTEM & DIAGNOSTICS";
        set.subtitle = "DIAGNOSTICS & SYSTEM MANAGEMENT";
        set.counter = "5 SETTINGS";
        set.rail_active_idx = 5;
        set.section_active = 4;
        set.sidebar_focused = 0;
        set.rail_focused = 0;
        set.row_count = 5;
        settings_row(set.rows[0], "REPORT A PROBLEM", "SEND EVO'S LOG FROM YOUR PHONE, OR SAVE IT TO USB", "projects/evoplayer/assets/icons/icon_report.png", EVO_RMLUI_ROW_ACTION, "SAVE", 0);
        settings_row(set.rows[1], "DEBUG OVERLAY", "ON-SCREEN HARDWARE PERFORMANCE METRICS", "projects/evoplayer/assets/icons/icon_activity.png", EVO_RMLUI_ROW_TOGGLE, "", 0);
        settings_row(set.rows[2], "DEVELOPER TOOLS", "SYSTEM DIAGNOSTICS & PERFORMANCE STATS", "projects/evoplayer/assets/icons/icon_developer_tools.png", EVO_RMLUI_ROW_ACTION, "OPEN", 0);
        settings_row(set.rows[3], "CONSOLE", "DETECTED HARDWARE MODEL", "projects/evoplayer/assets/icons/icon_tv.png", EVO_RMLUI_ROW_ACTION, "NOT DETECTED", 0);
        settings_row(set.rows[4], "QUIT EVO", "RELEASE EVERYTHING, THEN CLOSE FROM THE SWITCHER", "projects/evoplayer/assets/icons/icon_power.png", EVO_RMLUI_ROW_ACTION, "QUIT", 0);
        set.rows[0].is_focused = 1;

        evo_rmlui_update_settings(&set);
        evo_rmlui_render_settings(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_settings_system.bmp", fb.data(), width, height);
    }

    // 5b. Experimental (#105) - MOTION SMOOTHING expanded, which is the whole
    // point of the section: three choices visible with the warning above them.
    {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_settings_params_t set;
        memset(&set, 0, sizeof(set));
        set.title = "EXPERIMENTAL";
        set.subtitle = "UNFINISHED WORK - EXPECT ARTEFACTS";
        set.counter = "1 SETTING";
        set.rail_active_idx = 5;
        set.section_active = 5;
        set.sidebar_focused = 0;
        set.rail_focused = 0;
        set.row_count = 4;
        settings_row(set.rows[0], "MOTION SMOOTHING",
                     "24 -> 60 FPS ON THE GPU - SOFT EDGES AND HALOES AROUND FAST MOTION",
                     "projects/evoplayer/assets/icons/icon_activity.png",
                     EVO_RMLUI_ROW_VALUE, "OFF", 0);
        settings_row(set.rows[1], "OFF", "", "", EVO_RMLUI_ROW_OPTION, "", 1);
        settings_row(set.rows[2], "LOW", "", "", EVO_RMLUI_ROW_OPTION, "", 0);
        settings_row(set.rows[3], "HIGH", "", "", EVO_RMLUI_ROW_OPTION, "", 0);
        set.rows[0].is_focused = 1;

        evo_rmlui_update_settings(&set);
        evo_rmlui_render_settings(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_settings_experimental.bmp", fb.data(), width, height);
    }

    // 6. Playback Profile Picker
    {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_settings_params_t set;
        memset(&set, 0, sizeof(set));
        set.title = "PLAYBACK PROFILE";
        set.subtitle = "HOW AGGRESSIVELY THE DECODER IS TUNED";
        set.counter = "2 OF 4";
        set.rail_active_idx = 5;
        set.section_active = 0;
        set.sidebar_focused = 0;
        set.rail_focused = 0;
        set.row_count = 4;

        set.rows[0].title = "BALANCED";
        set.rows[0].detail = "EVEN TRADE BETWEEN SMOOTHNESS AND FORMAT COVERAGE";
        set.rows[0].icon_path = "projects/evoplayer/assets/icons/icon_settings.png";
        set.rows[0].badge = "";
        set.rows[0].has_chevron = 0;
        set.rows[0].is_focused = 0;

        set.rows[1].title = "PERFORMANCE";
        set.rows[1].detail = "FEWEST DROPPED FRAMES - BEST FOR HIGH BITRATE VIDEO";
        set.rows[1].icon_path = "projects/evoplayer/assets/icons/icon_settings.png";
        set.rows[1].badge = "ACTIVE";
        set.rows[1].has_chevron = 0;
        set.rows[1].is_focused = 1;

        set.rows[2].title = "COMPATIBILITY";
        set.rows[2].detail = "WIDEST FORMAT SUPPORT - TRY THIS WHEN A FILE WILL NOT PLAY";
        set.rows[2].icon_path = "projects/evoplayer/assets/icons/icon_settings.png";
        set.rows[2].badge = "";
        set.rows[2].has_chevron = 0;
        set.rows[2].is_focused = 0;

        set.rows[3].title = "DEBUG";
        set.rows[3].detail = "VERBOSE DIAGNOSTICS AND ON-SCREEN COUNTERS";
        set.rows[3].icon_path = "projects/evoplayer/assets/icons/icon_settings.png";
        set.rows[3].badge = "";
        set.rows[3].has_chevron = 0;
        set.rows[3].is_focused = 0;

        evo_rmlui_update_settings(&set);
        evo_rmlui_render_settings(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_settings_profile.bmp", fb.data(), width, height);
    }

    // 7. Developer Tools Screen
    {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_settings_params_t set;
        memset(&set, 0, sizeof(set));
        set.title = "DEVELOPER TOOLS";
        set.subtitle = "DIAGNOSTICS & SYSTEM REPORTS";
        set.counter = "1 OF 4";
        set.rail_active_idx = 5;
        set.section_active = 4;
        set.sidebar_focused = 0;
        set.rail_focused = 0;
        set.row_count = 4;

        set.rows[0].title = "REPORT A PROBLEM";
        set.rows[0].detail = "WRITES A CODEC REPORT TO USB0";
        set.rows[0].icon_path = "projects/evoplayer/assets/icons/icon_developer_tools.png";
        set.rows[0].badge = "RUN";
        set.rows[0].has_chevron = 1;
        set.rows[0].is_focused = 1;

        set.rows[1].title = "DEBUG OVERLAY";
        set.rows[1].detail = "ON-SCREEN REALTIME PERFORMANCE STATS";
        set.rows[1].icon_path = "projects/evoplayer/assets/icons/icon_settings.png";
        set.rows[1].kind = EVO_RMLUI_ROW_TOGGLE;
        set.rows[1].toggle_on = 0;
        set.rows[1].has_chevron = 0;
        set.rows[1].is_focused = 0;

        set.rows[2].title = "NAVIGATION SOUNDS";
        set.rows[2].detail = "PLAY AUDIO CLICKS ON CONTROLLER INPUT";
        set.rows[2].icon_path = "projects/evoplayer/assets/icons/icon_subtitles.png";
        set.rows[2].kind = EVO_RMLUI_ROW_TOGGLE;
        set.rows[2].toggle_on = 1;
        set.rows[2].has_chevron = 0;
        set.rows[2].is_focused = 0;

        set.rows[3].title = "LIGHTBAR ACCENTS";
        set.rows[3].detail = "SYNC DUALSENSE LIGHTBAR WITH THEME";
        set.rows[3].icon_path = "projects/evoplayer/assets/icons/icon_palette.png";
        set.rows[3].badge = "THEME";
        set.rows[3].has_chevron = 0;
        set.rows[3].is_focused = 0;

        evo_rmlui_update_settings(&set);
        evo_rmlui_render_settings(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_settings_devtools.bmp", fb.data(), width, height);
    }

    // 8. About & Support Screen
    {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_settings_params_t set;
        memset(&set, 0, sizeof(set));
        set.title = "ABOUT & SUPPORT";
        set.subtitle = "CREDITS, ENGINE & PROJECT INFO";
        set.counter = "1 OF 6";
        set.rail_active_idx = 6;
        set.section_active = 4;
        set.sidebar_focused = 0;
        set.rail_focused = 0;
        set.row_count = 6;

        set.rows[0].title = "VERSION";
        set.rows[0].detail = "v0.7.0 HOMEBREW EDITION";
        set.rows[0].icon_path = "projects/evoplayer/assets/icons/icon_about_support.png";
        set.rows[0].badge = "v0.7.0";
        set.rows[0].has_chevron = 0;
        set.rows[0].is_focused = 1;

        set.rows[1].title = "EVO PLAYER PRO";
        set.rows[1].detail = "CINEMATIC MEDIA PLAYER FOR PS5 HOMEBREW";
        set.rows[1].icon_path = "projects/evoplayer/assets/icons/icon_resume.png";
        set.rows[1].badge = "";
        set.rows[1].has_chevron = 0;
        set.rows[1].is_focused = 0;

        set.rows[2].title = "BUILT ON";
        set.rows[2].detail = "FFMPEG, RMLUI & PS5 PAYLOAD SDK";
        set.rows[2].icon_path = "projects/evoplayer/assets/icons/icon_developer_tools.png";
        set.rows[2].badge = "";
        set.rows[2].has_chevron = 0;
        set.rows[2].is_focused = 0;

        set.rows[3].title = "THEMES";
        set.rows[3].detail = "8 AVAILABLE - DROP .THEME FILES ON USB0";
        set.rows[3].icon_path = "projects/evoplayer/assets/icons/icon_palette.png";
        set.rows[3].badge = "";
        set.rows[3].has_chevron = 0;
        set.rows[3].is_focused = 0;

        set.rows[4].title = "SCREENSHOTS";
        set.rows[4].detail = "PRESS L3 OR R3 IN ANY MENU";
        set.rows[4].icon_path = "projects/evoplayer/assets/icons/icon_aspect.png";
        set.rows[4].badge = "";
        set.rows[4].has_chevron = 0;
        set.rows[4].is_focused = 0;

        set.rows[5].title = "CHANGELOG";
        set.rows[5].detail = "WHAT CHANGED IN EACH RELEASE";
        set.rows[5].icon_path = "projects/evoplayer/assets/icons/icon_recent_files.png";
        set.rows[5].badge = "VIEW";
        set.rows[5].has_chevron = 1;
        set.rows[5].is_focused = 0;

        evo_rmlui_update_settings(&set);
        evo_rmlui_render_settings(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_settings_about.bmp", fb.data(), width, height);
    }

    // 9. Color Themes Selection Screen
    {
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_settings_params_t set;
        memset(&set, 0, sizeof(set));
        set.title = "COLOR THEMES";
        set.subtitle = "INTERFACE PALETTES & DUALSENSE LIGHTBAR SYNC";
        set.counter = "1 OF 4";
        set.rail_active_idx = 5;
        set.section_active = 3;
        set.sidebar_focused = 0;
        set.rail_focused = 0;
        set.row_count = 4;

        set.rows[0].title = "MIDNIGHT";
        set.rows[0].detail = "OBSIDIAN BACKDROP WITH SAPPHIRE BLUE ACCENTS";
        set.rows[0].icon_path = "projects/evoplayer/assets/icons/icon_palette.png";
        set.rows[0].badge = "ACTIVE";
        set.rows[0].has_chevron = 0;
        set.rows[0].is_focused = 1;

        set.rows[1].title = "CARBON";
        set.rows[1].detail = "MONOCHROME SLATE WITH PURE WHITE & ORANGE ACCENTS";
        set.rows[1].icon_path = "projects/evoplayer/assets/icons/icon_palette.png";
        set.rows[1].badge = "";
        set.rows[1].has_chevron = 0;
        set.rows[1].is_focused = 0;

        set.rows[2].title = "EMBER";
        set.rows[2].detail = "WARM CINEMA AMBER WITH GOLD ACCENTS";
        set.rows[2].icon_path = "projects/evoplayer/assets/icons/icon_palette.png";
        set.rows[2].badge = "";
        set.rows[2].has_chevron = 0;
        set.rows[2].is_focused = 0;

        set.rows[3].title = "AURORA";
        set.rows[3].detail = "DEEP EMERALD TEAL WITH MINT AURORA GLOW";
        set.rows[3].icon_path = "projects/evoplayer/assets/icons/icon_palette.png";
        set.rows[3].badge = "";
        set.rows[3].has_chevron = 0;
        set.rows[3].is_focused = 0;

        evo_rmlui_update_settings(&set);
        evo_rmlui_render_settings(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_settings_theme.bmp", fb.data(), width, height);
    }

    // 10. Centralized Theming Showcase (Carbon, Ember, Aurora)
    {
        // Carbon Theme
        evo_rmlui_theme_t carbon_th;
        memset(&carbon_th, 0, sizeof(carbon_th));
        carbon_th.name = "CARBON";
        carbon_th.accent = 0xFFF2F2F5;     // Pure Silver/White
        carbon_th.border_sel = 0xFFF2F2F5;
        carbon_th.surface = 0xEB1E1E24;
        carbon_th.surface_sel = 0xF52E2E38;
        carbon_th.border = 0xAA3A3A48;
        evo_rmlui_set_theme(&carbon_th);

        evo_rmlui_settings_params_t set_c;
        memset(&set_c, 0, sizeof(set_c));
        set_c.title = "SETTINGS (CARBON THEME)";
        set_c.subtitle = "MONOCHROME SLATE PALETTE";
        set_c.counter = "1 OF 4";
        set_c.rail_active_idx = 5;
        set_c.row_count = 4;
        set_c.rows[0].title = "PLAYBACK & VIDEO";
        set_c.rows[0].detail = "PROFILE, ASPECT RATIO & RESUME";
        set_c.rows[0].icon_path = "projects/evoplayer/assets/icons/icon_resume.png";
        set_c.rows[0].has_chevron = 1;
        set_c.rows[0].is_focused = 1;
        set_c.rows[1].title = "SUBTITLES";
        set_c.rows[1].detail = "AUTO-DETECT & DEFAULT SIZING";
        set_c.rows[1].icon_path = "projects/evoplayer/assets/icons/icon_subtitles.png";
        set_c.rows[1].has_chevron = 1;
        set_c.rows[2].title = "INTERFACE & CONTROLS";
        set_c.rows[2].detail = "THEMES, SOUNDS, LIGHTBAR & SORTING";
        set_c.rows[2].icon_path = "projects/evoplayer/assets/icons/icon_palette.png";
        set_c.rows[2].has_chevron = 1;
        set_c.rows[3].title = "SYSTEM & DIAGNOSTICS";
        set_c.rows[3].detail = "DEVELOPER TOOLS & MEDIA TILE";
        set_c.rows[3].icon_path = "projects/evoplayer/assets/icons/icon_developer_tools.png";
        set_c.rows[3].has_chevron = 1;

        std::fill(fb.begin(), fb.end(), 0xFF0E0E12);
        evo_rmlui_update_settings(&set_c);
        evo_rmlui_render_settings(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_theme_carbon.bmp", fb.data(), width, height);

        // Ember Theme
        evo_rmlui_theme_t ember_th;
        memset(&ember_th, 0, sizeof(ember_th));
        ember_th.name = "EMBER";
        ember_th.accent = 0xFF28A5FF;     // Amber Gold (#ffa528 in BGR/RGBA) -> R=0xff, G=0xa5, B=0x28
        ember_th.accent = 0x0028A5FF;
        ember_th.accent = (0x28 << 16) | (0xa5 << 8) | 0xff; // R=0xff, G=0xa5, B=0x28 -> 0x0028a5ff
        ember_th.border_sel = ember_th.accent;
        ember_th.surface = 0xEB121824;
        ember_th.surface_sel = 0xF51A263D;
        ember_th.border = 0xAA2D3D55;
        evo_rmlui_set_theme(&ember_th);

        set_c.title = "SETTINGS (EMBER THEME)";
        set_c.subtitle = "WARM CINEMA AMBER PALETTE";
        std::fill(fb.begin(), fb.end(), 0xFF080C14);
        evo_rmlui_update_settings(&set_c);
        evo_rmlui_render_settings(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_theme_ember.bmp", fb.data(), width, height);

        // Aurora Theme
        evo_rmlui_theme_t aurora_th;
        memset(&aurora_th, 0, sizeof(aurora_th));
        aurora_th.name = "AURORA";
        aurora_th.accent = (0xc0 << 16) | (0xf5 << 8) | 0x3d; // R=0x3d, G=0xf5, B=0xc0
        aurora_th.border_sel = aurora_th.accent;
        aurora_th.surface = 0xEB22240E;
        aurora_th.surface_sel = 0xF5373B16;
        aurora_th.border = 0xAA454A20;
        evo_rmlui_set_theme(&aurora_th);

        set_c.title = "SETTINGS (AURORA THEME)";
        set_c.subtitle = "MINT & EMERALD TEAL PALETTE";
        std::fill(fb.begin(), fb.end(), 0xFF0B1410);
        evo_rmlui_update_settings(&set_c);
        evo_rmlui_render_settings(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_theme_aurora.bmp", fb.data(), width, height);

        // Reset to Midnight Theme
        evo_rmlui_theme_t midnight_th;
        memset(&midnight_th, 0, sizeof(midnight_th));
        midnight_th.name = "MIDNIGHT";
        midnight_th.accent = (0xf8 << 16) | (0xbd << 8) | 0x38; // Electric blue #38bdf8
        midnight_th.border_sel = midnight_th.accent;
        midnight_th.surface = 0xEB1E1B12;
        midnight_th.surface_sel = 0xF5362014;
        midnight_th.border = 0xAA3B2A18;
        evo_rmlui_set_theme(&midnight_th);
    }

    // -------------------------------------------------------------
    // About & Support Screen (#74)
    // -------------------------------------------------------------
    {
        evo_rmlui_nav_params_t nav;
        memset(&nav, 0, sizeof(nav));
        nav.active_section = 6;
        nav.rail_focused = 0;
        nav.cursor_index = 6;
        nav.visible = 1;
        evo_rmlui_update_nav(&nav);

        evo_rmlui_about_params_t ab;
        memset(&ab, 0, sizeof(ab));
        ab.app_name = "EVO PLAYER PRO";
        ab.version = "v0.11.0";
        ab.build_tag = "PS5 HOMEBREW";
        ab.tagline = "CINEMATIC MEDIA PLAYER FOR PLAYSTATION 5 HOMEBREW";
        ab.themes_info = "4 AVAILABLE - DROP .THEME FILES ON USB0";
        ab.action_focused = 1;

        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_update_about(&ab);
        evo_rmlui_render_about(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_about_support.bmp", fb.data(), width, height);

        /* Same screen with the rail expanded and the cursor on QUIT EVO, the
         * entry after the last section, pinned to the foot of the rail. */
        nav.rail_focused = 1;
        nav.cursor_index = EVO_ENABLE_EMBY ? 5 : 4;
        evo_rmlui_update_nav(&nav);
        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_render_about(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_nav_quit_focused.bmp", fb.data(), width, height);
        nav.rail_focused = 0;
        evo_rmlui_update_nav(&nav);
    }

    // -------------------------------------------------------------
    // Safe-to-close: the frame EVO parks on after QUIT EVO
    // -------------------------------------------------------------
    {
        /* A complete theme: the harness's midnight_th above sets only the
         * accent and surfaces, which leaves every text colour black. These
         * are EvoThemeColors' MIDNIGHT defaults, the palette on hardware. */
        evo_rmlui_theme_t full;
        memset(&full, 0, sizeof(full));
        full.name = "MIDNIGHT";
        full.bg_top = 0xFF160D08;
        full.bg_bottom = 0xFF0A0503;
        full.surface = 0xF02C1A10;
        full.surface_sel = 0xFA3A2216;
        full.border = 0x33B47D5A;
        full.border_sel = 0xFF00CDFF;
        full.accent = 0xFF00CDFF;
        full.accent_soft = 0x3200CDFF;
        full.accent_alt = 0xFFFFCD00;
        full.text_primary = 0xFFFFF4EE;
        full.text_secondary = 0xFFD0B6A3;
        full.text_muted = 0xFF8C715E;
        evo_rmlui_set_theme(&full);

        std::fill(fb.begin(), fb.end(), 0xFF06090E);
        evo_rmlui_render_closed(fb.data(), width, height);
        save_bmp_24("output/uiview/rml_safe_to_close.bmp", fb.data(), width, height);
    }

    render_regression_screens(fb, width, height);

    std::cout << "Rendered all settings screens successfully" << std::endl;
    return 0;
}
