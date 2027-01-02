/*
 * evo_ui_bridge.cpp - the screen API in include/evo_ui_bridge.h, on the kit.
 *
 * core/ screens call evo_ui_update_<screen>() with their state, then
 * evo_ui_render_<screen>(); both go straight to the ps5-homebrew-ui screens
 * in evo_hui_app.cpp. The framebuffer arguments are unused: the kit draws
 * through sceAgc (hui_agc_batch.cpp), not into a CPU buffer.
 *
 * It also owns the frame gate the device loop (Application.cpp) runs on:
 *
 *   a = evo_ui_needs_frame();    // warm-up, a dirty mark, a kit screen live, a toast
 *   evo_ui_set_active(a);        // render calls draw only on an active frame
 *   ... screens render ...
 *   if (a && evo_ui_consume_drew()) { present(); evo_ui_end_frame(); }
 *
 * A kit screen that drew last frame keeps asking for frames (its springs and
 * entrances animate), so the dirty mark only matters for changes that arrive
 * outside a render: artwork landing (evo_provider_art.cpp), the keyboard
 * opening or closing, a theme or rail change.
 *
 * And the dev remote's UI snapshot (evo_ui_devstate.h), built from the kit's
 * focus readout plus the last toast, dialog and keyboard text pushed here.
 *
 * Without EVO_AGC_DEVICE (the host compile check) there is no kit: every
 * render draws nothing and the gate never asks for a frame.
 */
#include "evo_ui_bridge.h"
#include "evo_ui_devstate.h"
#if defined(EVO_AGC_DEVICE)
#include "evo_hui.h"
#include "evo_audio_out.h"
#include "evo_playback.h"
#endif

#include <chrono>
#include <cstdio>
#include <string>

namespace {

struct Gate {
    bool initialized = false;
    int warmup = 3;        /* the first frames after init always draw */
    bool dirty = false;
    bool active = false;
    bool drew = false;
};

Gate g;

/* What the snapshot reports beside the kit's focus. */
bool g_toast_visible = false;
std::string g_toast_text;
std::string g_dialog_text;
bool g_kb_visible = false;
std::string g_kb_text;

long long g_osd_chrome_ms = -1;
bool g_osd_stats = false;
bool g_osd_scrub = false;

/* The kit drew this frame's screen or overlay. */
void note_drew() { g.drew = true; }

#if defined(EVO_AGC_DEVICE)
/* Draw a kit screen only on an active frame; note it when it drew. */
template <typename F>
int kit_draw(F f)
{
    if (!g.active) return 0;
    if (!f()) return 0;
    note_drew();
    return 1;
}
#endif

std::string join(const char* a, const char* b)
{
    std::string s = a ? a : "";
    if (b && *b) {
        if (!s.empty()) s += " - ";
        s += b;
    }
    return s;
}

} // namespace

/* The frame gate, for kit screens not drawn through this file (the provider
 * host): is this frame being drawn, the kit drew it, something changed. */
extern "C" int evo_ui_gl_active(void) { return g.active ? 1 : 0; }
extern "C" void evo_ui_note_external_draw(void) { note_drew(); }
extern "C" void evo_ui_mark_frame_dirty(void) { g.dirty = true; }

extern "C" {

bool evo_ui_init(int screen_width, int screen_height) {
    (void)screen_width;
    (void)screen_height;
    if (!g.initialized) {
        g.initialized = true;
        g.warmup = 3;
        g.dirty = true;
    }
    return true;
}

void evo_ui_shutdown(void) {
#if defined(EVO_AGC_DEVICE)
    evo_hui_shutdown();
#endif
    g.initialized = false;
}

bool evo_ui_is_initialized(void) { return g.initialized; }

int evo_ui_needs_frame(void) {
    /* Called once per frame by the device loop. */
    if (g.warmup > 0) { g.warmup--; return 1; }
    if (g.dirty) return 1;
    if (g_toast_visible) return 1;
#if defined(EVO_AGC_DEVICE)
    if (evo_hui_wants_frame()) return 1;
#endif
    return 0;
}

int evo_ui_consume_drew(void) {
    const bool d = g.drew;
    g.drew = false;
    return d ? 1 : 0;
}

void evo_ui_set_active(int active) { g.active = active != 0; }

void evo_ui_end_frame(void) {
#if defined(EVO_AGC_DEVICE)
    evo_hui_end_frame();
#endif
    g.dirty = false;
}

/* ---- screens ------------------------------------------------------------ */

#if defined(EVO_AGC_DEVICE)
#define EVO_UI_SCREEN(name, ptype)                                           \
    void evo_ui_update_##name(const ptype* p) {                             \
        if (p) evo_hui_update_##name(p);                                     \
    }                                                                        \
    void evo_ui_render_##name(uint32_t* fb, int w, int h) {                 \
        (void)fb;                                                            \
        kit_draw([&] { return evo_hui_render_##name(w, h); });               \
    }
#else
#define EVO_UI_SCREEN(name, ptype)                                           \
    void evo_ui_update_##name(const ptype* p) { (void)p; }                  \
    void evo_ui_render_##name(uint32_t* fb, int w, int h) {                 \
        (void)fb; (void)w; (void)h;                                          \
    }
#endif

EVO_UI_SCREEN(changelog, evo_ui_changelog_params_t)
EVO_UI_SCREEN(reader, evo_ui_reader_params_t)
EVO_UI_SCREEN(image, evo_ui_image_params_t)
EVO_UI_SCREEN(surround, evo_ui_surround_params_t)
EVO_UI_SCREEN(browser, evo_ui_browser_params_t)
EVO_UI_SCREEN(list, evo_ui_list_params_t)
EVO_UI_SCREEN(launch, evo_ui_launch_params_t)
EVO_UI_SCREEN(settings, evo_ui_settings_params_t)
EVO_UI_SCREEN(about, evo_ui_about_params_t)
EVO_UI_SCREEN(subtitles, evo_ui_subtitles_params_t)
EVO_UI_SCREEN(mediainfo, evo_ui_mediainfo_params_t)

#undef EVO_UI_SCREEN

void evo_ui_render_closed(uint32_t* fb, int w, int h) {
    (void)fb;
#if defined(EVO_AGC_DEVICE)
    kit_draw([&] { return evo_hui_render_closed(w, h); });
#else
    (void)w; (void)h;
#endif
}

/* ---- player OSD --------------------------------------------------------- */

void evo_ui_update_playback_params(const evo_playback_osd_params_t* p) {
    if (!p) return;
#if defined(EVO_AGC_DEVICE)
    evo_hui_update_playback(p);
#endif
    evo_ui_dev_note_osd(!p->chrome_hidden && p->alpha > 0,
                        p->show_stats, p->scrub_active);   /* #115 */
}

void evo_ui_update_perf_hud(const evo_perf_hud_t* p) {
#if defined(EVO_AGC_DEVICE)
    if (p) evo_hui_update_perf_hud(p);
#else
    (void)p;
#endif
}

void evo_ui_render_playback_osd(uint32_t* fb, int w, int h) {
    (void)fb;
#if defined(EVO_AGC_DEVICE)
    kit_draw([&] { return evo_hui_render_playback_osd(w, h); });
#else
    (void)w; (void)h;
#endif
}

/* ---- overlays: dialog, toast, keyboard ------------------------------------ */

void evo_ui_update_dialog(const evo_ui_dialog_params_t* p) {
    if (!p) return;
#if defined(EVO_AGC_DEVICE)
    evo_hui_update_dialog(p);
#endif
    g_dialog_text = join(p->title, p->detail);
}

void evo_ui_render_dialog(uint32_t* fb, int w, int h) {
    (void)fb;
#if defined(EVO_AGC_DEVICE)
    kit_draw([&] { return evo_hui_render_dialog(w, h); });
#else
    (void)w; (void)h;
#endif
}

void evo_ui_update_toast(const evo_ui_toast_params_t* p) {
    if (!p) return;
#if defined(EVO_AGC_DEVICE)
    evo_hui_update_toast(p);
#endif
    g_toast_visible = p->visible != 0;
    g_toast_text = g_toast_visible ? join(p->title, p->message) : std::string();
}

void evo_ui_render_toast(uint32_t* fb, int w, int h) {
    (void)fb;
#if defined(EVO_AGC_DEVICE)
    kit_draw([&] { return evo_hui_render_toast(w, h); });
#else
    (void)w; (void)h;
#endif
}

void evo_ui_update_keyboard(const evo_keyboard_params_t* p) {
    if (!p) return;
#if defined(EVO_AGC_DEVICE)
    evo_hui_update_keyboard(p);
#endif
    const bool vis = p->visible != 0;
    /* Opening or closing changes the whole frame (the screen under it redraws
     * clean); keystrokes come with pad input, which already draws a frame. */
    if (vis != g_kb_visible) g.dirty = true;
    g_kb_visible = vis;
    g_kb_text = vis ? join(p->title, p->text) : std::string();
}

void evo_ui_render_keyboard(uint32_t* fb, int w, int h) {
    (void)fb;
#if defined(EVO_AGC_DEVICE)
    kit_draw([&] { return evo_hui_render_keyboard(w, h); });
#else
    (void)w; (void)h;
#endif
}

/* ---- web ------------------------------------------------------------------ */

int evo_ui_render_webframe(int w, int h) {
#if defined(EVO_AGC_DEVICE)
    return kit_draw([&] { return evo_hui_render_webframe(w, h); });
#else
    (void)w; (void)h;
    return 0;
#endif
}

void evo_ui_render_webpage(uint32_t* fb, int w, int h) {
    (void)fb;
#if defined(EVO_AGC_DEVICE)
    kit_draw([&] { return evo_hui_render_webpage(w, h); });
#else
    (void)w; (void)h;
#endif
}

/* ---- theme and rail ----------------------------------------------------- */

void evo_ui_set_theme(const evo_ui_theme_t* t) {
    if (!t) return;
#if defined(EVO_AGC_DEVICE)
    evo_hui_set_theme(t);
#endif
    g.dirty = true;
}

void evo_ui_update_nav(const evo_ui_nav_params_t* p) {
    if (!p) return;
#if defined(EVO_AGC_DEVICE)
    evo_hui_update_nav(p);
#endif
}

} // extern "C"

/* ---- dev remote snapshot (#115) ------------------------------------------ */

namespace {

long long now_ms()
{
    return (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

/* evo::ScreenId (core/include/evo/Common.hpp) - names for the JSON. */
const char* screen_name(int id)
{
    switch (id) {
    case 0:  return "MainMenu";
    case 1:  return "UsbBrowser";
    case 2:  return "Player";
    case 3:  return "ResumePrompt";
    case 10: return "Settings";
    case 11: return "ProfileSelect";
    case 12: return "RecentFiles";
    case 13: return "Favorites";
    case 14: return "AboutSupport";
    case 15: return "DeveloperTools";
    case 16: return "MediaInfo";
    case 17: return "PlaybackFinished";
    case 18: return "SubtitlePicker";
    case 19: return "Changelog";
    case 20: return "ExitConfirm";
    case 21: return "TextReader";
    case 22: return "EmbySetup";
    case 23: return "EmbyBrowse";
    case 24: return "SettingsPlayback";
    case 25: return "SettingsSubtitles";
    case 26: return "SettingsInterface";
    case 27: return "SettingsSystem";
    case 34: return "SettingsExperimental";
    case 39: return "SettingsPlugins";
    case 28: return "SurroundTest";
    case 29: return "ThemeSelect";
    case 30: return "ImageViewer";
    case 31: return "AudioTrackPicker";
    case 32: return "SafeToClose";
    case 33: return "SettingsAudio";
    case 35: return "ChapterPicker";
    case 36: return "SubtitleFile";
    case 40: return "PlayerMenu";
    case 41: return "PluginMarket";
    case 42: return "PluginOptions";
    default: return "?";
    }
}

void json_str(std::string& o, const std::string& s)
{
    o += '"';
    for (unsigned char c : s) {
        switch (c) {
        case '"':  o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n";  break;
        case '\t': o += "\\t";  break;
        default:
            if (c < 0x20) {
                char b[8];
                std::snprintf(b, sizeof b, "\\u%04x", c);
                o += b;
            } else {
                o += (char)c;
            }
        }
    }
    o += '"';
}

std::string g_json;

} // namespace

extern "C" void evo_ui_dev_note_osd(int chrome_visible, int show_stats, int scrub_active)
{
    if (chrome_visible)
        g_osd_chrome_ms = now_ms();
    g_osd_stats = show_stats != 0;
    g_osd_scrub = scrub_active != 0;
}

extern "C" const char* evo_ui_dev_ui_json(int screen_id, int paused)
{
    const char* kit_doc = nullptr;
    const char* kit_modal = nullptr;
    const char* kit_focus = nullptr;
#if defined(EVO_AGC_DEVICE)
    kit_focus = evo_hui_dev_focus_json(&kit_doc, &kit_modal);
#endif

    std::string& o = g_json;
    o.clear();
    char b[160];
    std::snprintf(b, sizeof b, "{\"screen\":{\"id\":%d,\"name\":", screen_id);
    o += b;
    json_str(o, screen_name(screen_id));

    /* Kept for readers of the old shape: the screen's kit name, then any
     * modal over it. `also_highlighted` has nothing to report on the kit. */
    o += "},\"docs\":[";
    bool first = true;
    if (kit_doc) { json_str(o, kit_doc); first = false; }
    if (kit_modal) {
        if (!first) o += ',';
        json_str(o, std::string("hui_") + kit_modal);
    }
    o += "],\"focused\":";
    o += kit_focus ? kit_focus : "null";
    o += ",\"also_highlighted\":[]";

    o += ",\"modal\":";
    const char* modal = kit_modal;
    if (!modal && g_kb_visible) modal = "keyboard";
    if (modal) {
        o += "{\"kind\":"; json_str(o, modal);
        o += ",\"text\":";
        json_str(o, std::string(modal) == "keyboard" ? g_kb_text : g_dialog_text);
        o += '}';
    } else {
        o += "null";
    }
    o += ",\"toast\":";
    if (g_toast_visible) json_str(o, g_toast_text);
    else                 o += "null";

    o += ",\"native_player\":";
    if (screen_id == 2) {
        const bool osd = g_osd_chrome_ms >= 0 && now_ms() - g_osd_chrome_ms < 500;
#if defined(EVO_AGC_DEVICE)
        const double av_ms = (evo_pb_video_clock_s() - audio_clock_seconds) * 1000.0;
        const int delay_ms = evo_av_get_audio_delay_ms();
#else
        const double av_ms = 0.0;
        const int delay_ms = 0;
#endif
        std::snprintf(b, sizeof b, "{\"osd_visible\":%s,\"paused\":%s,\"av_delta_ms\":%.0f,\"audio_delay_ms\":%d,\"active_overlay\":",
                      osd ? "true" : "false", paused ? "true" : "false", av_ms, delay_ms);
        o += b;
        if (osd && g_osd_scrub)      o += "\"scrub\"";
        else if (osd && g_osd_stats) o += "\"stats\"";
        else                         o += "null";
        o += '}';
    } else {
        o += "null";
    }
    o += '}';
    return o.c_str();
}
