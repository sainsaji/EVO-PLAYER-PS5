/*
 * evo_hui_app.cpp - runs EVO's ps5-homebrew-ui screens on the console.
 *
 * Owns the AGC batch, the fonts and the screen objects. Started lazily on the
 * first kit render, which is always inside an AGC frame on the main thread, so
 * the runtime and ui_sdf.pipe are known to be up. If anything fails the kit
 * stays off for the session and Application shows the kit-free error screen
 * (ui/src/evo_fail_screen.c).
 */
#include "evo_plugin.h"   /* #399 theme plugin assets */
#include "evo_ui_bridge.h"
#include "evo_hui.h"

#include "evo_hui_browser.hpp"
#include "evo_hui_complex.hpp"
#include "evo_hui_extra.hpp"
#include "evo_hui_misc.hpp"
#include "evo_hui_modals.hpp"
#include "evo_hui_osd.hpp"
#include "evo_hui_screens.hpp"
#include "../../browser/evo_browser_hooks.hpp"
#include "evo_hui_settings.hpp"
#include "evo_hui_surround.hpp"
#include "evo_hui_provider.hpp"
#include "hui_agc_batch.hpp"

#include "evo_agc_runtime.h"
#include "evo_boot_log.h"
#include "evo_browser_engine.h"
#include "evo_assets.h"

#include "gfx/font.hpp"
#include "ui/fonts.hpp"

#include <time.h>
#include <unistd.h>

#include <cstdio>
#include <memory>
#include <string>

namespace
{

using evo::kit::Context;

class BundleTextures final : public evo::kit::TextureHost
{
  public:
    explicit BundleTextures(evo::hui_agc::AgcBatch &batch) : batch_(batch) {}
    std::uint32_t create_texture(int w, int h, const std::uint8_t *rgba) override
    {
        return batch_.create_texture(w, h, rgba);
    }
    void release_texture(std::uint32_t handle) override
    {
        batch_.release_texture(handle);
    }
    bool read_asset(const std::string &path, std::string *bytes) override
    {
        /* An absolute path is a file on the console: a plugin's icon.png
         * (#397), under 1 MB. */
        if (!path.empty() && path[0] == '/')
        {
            FILE *f = std::fopen(path.c_str(), "rb");
            if (!f)
                return false;
            bytes->resize(1024 * 1024 + 1);
            const size_t n = std::fread(&(*bytes)[0], 1, bytes->size(), f);
            std::fclose(f);
            if (n == 0 || n > 1024 * 1024)
                return false;
            bytes->resize(n);
            return true;
        }
        /* Screen params name icons as "../icons/x.png"; asset keys are
         * relative to assets/. */
        std::string key = path;
        while (key.compare(0, 3, "../") == 0)
            key.erase(0, 3);
        /* #399: the active theme plugin may ship its own copy */
        char *mine = nullptr;
        size_t mine_len = 0;
        if (evo_plugin_theme_asset(key.c_str(), &mine, &mine_len)) {
            bytes->assign(mine, mine_len);
            std::free(mine);
            return true;
        }
        const EvoAssetFile *f = evo_assets_find(key);
        if (!f)
            return false;
        bytes->assign(reinterpret_cast<const char *>(f->data), f->size);
        return true;
    }

  private:
    evo::hui_agc::AgcBatch &batch_;
};

double now_seconds()
{
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

enum class Screen
{
    none,
    home,
    list,
    browser,
    settings,
    osd,
    subtitles,
    mediainfo,
    about,
    changelog,
    closed,
    reader,
    image,
    surround,
    provider,
    webpage,
    dialog, /* overlays from here on */
    toast,
    keyboard,
    webframe, /* #237 spike S2b: a browser engine frame, full screen */
    count,
};

/*
 * The browser engine's page, drawn from the host's shared buffers (#237).
 * Two textures alternate so the CPU never writes the one the GPU drew last
 * frame. The one about to be written was last brought up to date two frames
 * ago, so it gets this frame's changed rectangles and the previous frame's.
 */
struct WebFrame
{
    static long long mono_us()
    {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<long long>(ts.tv_sec) * 1000000LL + ts.tv_nsec / 1000L;
    }

    /* #237 diagnostic: the page is opaque, so a transparent pixel along its
     * right or bottom edge means the frame has missing content there (a black
     * "L"). Logs the first few such frames with the buffer, sizes and rects. */
    int edge_logged = 0, diag_logged = 0;
    long long edge_frames = 0;
    void edge_check(const evo_browser_frame_t &f)
    {
        if (f.width < 64 || f.height < 64 || f.stride < f.width * 4)
            return;
        const unsigned char *px = static_cast<const unsigned char *>(f.pixels);
        int right = 0, bottom = 0;
        const int offs[3] = {1, 8, 24};
        for (int k = 0; k < 3; ++k)
            for (int i = 0; i < 64; ++i)
            {
                const int y = 4 + (f.height - 8) * i / 63;
                const int x = 4 + (f.width - 8) * i / 63;
                if (px[static_cast<size_t>(y) * f.stride + static_cast<size_t>(f.width - offs[k]) * 4 + 3] != 255)
                    ++right;
                if (px[static_cast<size_t>(f.height - offs[k]) * f.stride + static_cast<size_t>(x) * 4 + 3] != 255)
                    ++bottom;
            }
        ++edge_frames;
        if ((right || bottom) && edge_logged < 40)
        {
            ++edge_logged;
            evo_boot_log("webedge: frame %lld seq %u buf %d: transparent samples right %d bottom %d of 192; page %dx%d stride %d, tex %dx%d, %d rects (first %d,%d %dx%d)",
                         edge_frames, static_cast<unsigned>(f.seq), f.buf, right, bottom, f.width, f.height, f.stride, tex_w, tex_h, f.nrects,
                         f.nrects ? f.rects[0][0] : 0, f.nrects ? f.rects[0][1] : 0, f.nrects ? f.rects[0][2] : 0, f.nrects ? f.rects[0][3] : 0);
        }
    }

    /* A ring of textures, not two: update_texture is a CPU memcpy into memory
     * the GPU samples, and up to three frames are in flight, so with two the
     * CPU could overwrite a texture an earlier frame is still drawing (random
     * flicker on a page that updates every frame). The texture written now was
     * last drawn kTex - 1 frames ago. Each texture keeps the box of what changed
     * since it was last written (pend). */
    static constexpr int kTex = 4;
    std::uint32_t tex[kTex] = {};
    int cur = 0;
    int pend[kTex][4] = {};     /* x0, y0, x1, y1 of what the texture misses */
    bool has_pend[kTex] = {};
    int tex_w = 0, tex_h = 0;   /* what the textures were made for */
    int page_w = 0, page_h = 0; /* the page inside them (the last frame's size) */

    void update(evo::hui_agc::AgcBatch &batch)
    {
        evo_browser_frame_t f;
        if (!evo_browser_frame_acquire(&f))
            return;
        /* #237 diagnostic: /data/evoplayer/web_freeze keeps the engine running (GPU as busy as
         * ever) but draws the last texture, to tell GPU sharing from EVO's own frame handling.
         * The first frame after a size change still goes through, so a texture exists. */
        static int s_freeze = 0;
        static unsigned s_freeze_tick = 0;
        if ((s_freeze_tick++ % 30) == 0)
        {
            int a = 0, b = 0;
            if (FILE *fa = fopen("/data/evoplayer/web_freeze", "r")) { a = 1; fclose(fa); }
            if (FILE *fb = fopen("/mnt/usb0/web_freeze", "r")) { b = 1; fclose(fb); }
            const int now = (a || b) ? 1 : 0;
            if (now != s_freeze)
                evo_boot_log("webdiag: freeze switch %d", now);
            s_freeze = now;
        }
        if (s_freeze && tex[0] && f.width == tex_w && f.height == tex_h)
        {
            evo_browser_frame_release(f.buf);
            return;
        }
        const long long t0 = mono_us();
        long long bytes = 0;
        /* The textures are exactly the page's size (not the buffer's 3840 x
         * 2160 rows: at 1x that wasted over half of each texture and the ring
         * overflowed the 64 MB texture pool, so textures failed and the page
         * froze). create_texture reads tight rows, so each is made from the
         * buffer's first bytes and then filled properly with the buffer's
         * stride. Any size change makes them again. */
        const int row_w = f.stride / 4;
        if (f.stride % 4 != 0 || row_w < f.width)
        {
            /* not a layout we can sample */
        }
        else if (!tex[0] || f.width != tex_w || f.height != tex_h)
        {
            for (std::uint32_t &t : tex)
            {
                if (t)
                    batch.release_texture(t);
                t = 0;
            }
            bool made = true;
            for (int i = 0; i < kTex; ++i)
            {
                has_pend[i] = false;
                tex[i] = batch.create_texture(f.width, f.height, f.pixels);
                if (!tex[i] || !batch.update_texture(tex[i], 0, 0, f.width, f.height, f.pixels, f.stride))
                    made = false;
            }
            if (made)
            {
                tex_w = f.width;
                tex_h = f.height;
                cur = 0;
                bytes = static_cast<long long>(kTex) * 4 * f.width * f.height;
            }
            else
            {
                if (diag_logged < 60)
                {
                    ++diag_logged;
                    evo_boot_log("webdiag: page textures %dx%d x%d could not be made, retrying next frame", f.width, f.height, kTex);
                }
                for (std::uint32_t &t : tex)
                {
                    if (t)
                        batch.release_texture(t);
                    t = 0;
                }
                tex_w = tex_h = 0;
            }
        }
        else
        {
            /* This frame's changes, as one box added to what every texture
             * misses; then the texture written next is brought up to date from
             * the buffer (which holds the whole current page). */
            for (int i = 0; i < f.nrects; ++i)
            {
                const int *r = f.rects[i];
                if (r[2] <= 0 || r[3] <= 0)
                    continue;
                for (int t = 0; t < kTex; ++t)
                {
                    int *p = pend[t];
                    if (!has_pend[t])
                    {
                        p[0] = r[0];
                        p[1] = r[1];
                        p[2] = r[0] + r[2];
                        p[3] = r[1] + r[3];
                        has_pend[t] = true;
                    }
                    else
                    {
                        p[0] = r[0] < p[0] ? r[0] : p[0];
                        p[1] = r[1] < p[1] ? r[1] : p[1];
                        p[2] = r[0] + r[2] > p[2] ? r[0] + r[2] : p[2];
                        p[3] = r[1] + r[3] > p[3] ? r[1] + r[3] : p[3];
                    }
                }
            }
            const int next = (cur + 1) % kTex;
            if (has_pend[next])
            {
                const int *p = pend[next];
                if (batch.update_texture(tex[next], p[0], p[1], p[2] - p[0], p[3] - p[1], f.pixels, f.stride))
                {
                    bytes = 4LL * (p[2] - p[0]) * (p[3] - p[1]);
                    has_pend[next] = false;
                    cur = next;
                }
                else if (diag_logged < 60)
                {
                    ++diag_logged;
                    evo_boot_log("webdiag: texture copy failed, frame seq %u, box %d,%d-%d,%d, page %dx%d tex %dx%d", static_cast<unsigned>(f.seq),
                                 p[0], p[1], p[2], p[3], f.width, f.height, tex_w, tex_h);
                }
            }
        }
        if ((f.width != page_w || f.height != page_h) && diag_logged < 60)
        {
            ++diag_logged;
            evo_boot_log("webdiag: page size %dx%d -> %dx%d (texture %dx%d, stride %d)", page_w, page_h, f.width, f.height, tex_w, tex_h, f.stride);
        }
        page_w = f.width;
        page_h = f.height;
        edge_check(f);
        evo_browser_frame_release(f.buf);
        evo_browser_frame_note_copy(mono_us() - t0, bytes);
    }
};

const char *doc_name(Screen s)
{
    switch (s)
    {
    case Screen::home:
        return "hui_home";
    case Screen::list:
        return "hui_list";
    case Screen::browser:
        return "hui_browser";
    case Screen::settings:
        return "hui_settings";
    case Screen::osd:
        return "hui_osd";
    case Screen::subtitles:
        return "hui_subtitles";
    case Screen::mediainfo:
        return "hui_mediainfo";
    case Screen::about:
        return "hui_about";
    case Screen::changelog:
        return "hui_changelog";
    case Screen::closed:
        return "hui_closed";
    case Screen::reader:
        return "hui_reader";
    case Screen::image:
        return "hui_image";
    case Screen::surround:
        return "hui_surround";
    case Screen::provider:
        return "hui_provider";
    case Screen::webpage:
        return "hui_webpage";
    default:
        return "hui";
    }
}

struct Kit
{
    enum State
    {
        untried,
        up,
        failed,
    } state = untried;

    evo::hui_agc::AgcBatch batch;
    WebFrame web;
    std::unique_ptr<BundleTextures> host;
    std::unique_ptr<evo::kit::TextureCache> textures;
    hui::gfx::Font font_regular, font_semibold, font_display, font_mono;
    /* Draws what the four faces lack: accents, Greek, Cyrillic, Hebrew, Arabic, symbols. */
    hui::gfx::Font font_fallback;
    hui::ui::FontRef fallback_ref;
    /* Thai, Indic and CJK: shaped at run time, drawn from a growing atlas. */
    evo::kit::ComplexText complex;
    std::uint32_t complex_texture = 0;
    hui::ui::Fonts fonts;
    evo::kit::Palette palette;

    evo::kit::NavRail rail;
    evo::kit::HomeScreen home;
    evo::kit::ListScreen list;
    evo::kit::BrowserScreen browser;
    evo::kit::SettingsScreen settings;
    evo::kit::OsdScreen osd;
    evo::kit::SubtitlePicker subtitles;
    evo::kit::MediaInfoCard mediainfo;
    evo::kit::AboutScreen about;
    evo::kit::ChangelogScreen changelog;
    evo::kit::ClosedScreen closed;
    evo::kit::DialogOverlay dialog;
    evo::kit::ToastOverlay toast;
    evo::kit::ReaderScreen reader;
    evo::kit::ImageViewer image;
    evo::kit::SurroundScreen surround;
    evo::kit::ProviderGridScreen provider;
    evo::kit::KeyboardOverlay keyboard;
    bool keyboard_visible = false;
    /* Frame bookkeeping: one dt per presented frame, however many kit draws
     * it has (a screen, then a dialog over it). */
    unsigned frame_serial = 0;
    unsigned stepped_serial = ~0u;
    float frame_dt = 0.0f;
    /* Frame each overlay last drew in; far in the past to begin with. */
    unsigned overlay_serial[static_cast<int>(Screen::count)] = {};
    bool dialog_up = false;

    Screen current = Screen::none;
    Screen drawn_last_frame = Screen::none;
    int idle_frames = 0;
    double last_time = 0.0;
    float clock = 0.0f;

    bool load_font(const char *path, hui::gfx::Font *font, hui::ui::FontRef *ref)
    {
        /* #399: a theme plugin's font, when the active theme ships one (read at
         * start: fonts change at the next launch). The bytes stay alive with
         * the font. */
        std::string key = path;
        const size_t fonts = key.find("fonts/");
        if (fonts != std::string::npos) key.erase(0, fonts);
        char *mine = nullptr;
        size_t mine_len = 0;
        if (evo_plugin_theme_asset(key.c_str(), &mine, &mine_len)) {
            if (font->load(std::string_view(mine, mine_len))) {
                evo_boot_log("hui: font %s from the theme", key.c_str());
                ref->font = font;
                ref->texture = batch.create_font_texture(*font);
                if (ref->texture)
                    return true;
            }
            evo_boot_log("hui: theme font %s unreadable, using EVO's", key.c_str());
            std::free(mine);
        }
        const EvoAssetFile *f = evo_assets_find(path);
        if (!f || !font->load(std::string_view(reinterpret_cast<const char *>(f->data), f->size)))
        {
            evo_boot_log("hui: font %s missing or unreadable", path);
            snprintf(fail_reason, sizeof fail_reason, "The interface font %s is missing or unreadable.", path);
            return false;
        }
        ref->font = font;
        ref->texture = batch.create_font_texture(*font);
        if (!ref->texture)
        {
            evo_boot_log("hui: font %s upload failed", path);
            snprintf(fail_reason, sizeof fail_reason, "The interface font %s could not be sent to the GPU.", path);
            return false;
        }
        return true;
    }

    char fail_reason[256] = "The interface has not been started.";

    bool start()
    {
        if (state != untried)
            return state == up;
        state = failed;
        for (unsigned &s : overlay_serial)
            s = 0x80000000u;
        /* fopen, not access(): access() fails for every file under /mnt/usb0 on
         * the console (see CoverArtService.cpp), so the switch never fired. */
        if (FILE *sw = fopen("/mnt/usb0/evo_no_hui", "rb"))
        {
            fclose(sw);
            evo_boot_log("hui: /mnt/usb0/evo_no_hui present, kit screens off");
            snprintf(fail_reason, sizeof fail_reason,
                     "Turned off on purpose: /mnt/usb0/evo_no_hui is present. Delete it to get the interface back.");
            return false;
        }
        if (!evo_agc_runtime_is_active())
        {
            snprintf(fail_reason, sizeof fail_reason, "The GPU runtime is not running.");
            return false;
        }
        if (!batch.init())
        {
            snprintf(fail_reason, sizeof fail_reason,
                     "The interface's GPU pipeline did not start (its shader may be missing from the package).");
            return false;
        }
        if (!load_font("hui/fonts/inter-regular.huifont", &font_regular, &fonts.regular) ||
            !load_font("hui/fonts/inter-semibold.huifont", &font_semibold, &fonts.semibold) ||
            !load_font("hui/fonts/montserrat-medium.huifont", &font_display, &fonts.display) ||
            !load_font("hui/fonts/dejavu-sans-mono.huifont", &font_mono, &fonts.mono))
        {
            batch.release();
            return false;
        }
        /* Optional: without it text falls back to '?' as before. */
        if (load_font("hui/fonts/noto-fallback.huifont", &font_fallback, &fallback_ref))
        {
            for (hui::gfx::Font *f : {&font_regular, &font_semibold, &font_display, &font_mono})
                f->set_fallback(&font_fallback, fallback_ref.texture);
        }
        complex_texture = batch.create_font_atlas(evo::kit::ComplexText::kAtlas,
                                                  evo::kit::ComplexText::kAtlas, complex.atlas());
        if (complex_texture)
        {
            complex.set_texture(complex_texture);
            for (hui::gfx::Font *f : {&font_regular, &font_semibold, &font_display, &font_mono})
                f->set_complex(&complex);
        }
        else
        {
            evo_boot_log("hui: complex glyph atlas upload failed");
        }
        fonts.pixel = fonts.mono;
        fonts.hand = fonts.regular;
        host = std::make_unique<BundleTextures>(batch);
        textures = std::make_unique<evo::kit::TextureCache>(*host);
        last_time = now_seconds();
        state = up;
        fail_reason[0] = 0;
        evo_boot_log("hui: kit screens up");
        return true;
    }

    /* Uploads glyphs the layout just added, draws, then lets a full glyph
     * atlas start over. */
    void draw_batch(const hui::gfx::DrawList &list, int width, int height)
    {
        if (complex_texture && complex.take_dirty())
            batch.update_font_atlas(complex_texture, evo::kit::ComplexText::kAtlas,
                                    evo::kit::ComplexText::kAtlas, complex.atlas());
        batch.draw(list, hui::gfx::fit_viewport(width, height), width, height);
        complex.end_frame();
    }

    /* Advances the clock once per frame, however many kit draws it has. */
    float step()
    {
        if (stepped_serial == frame_serial)
            return frame_dt;
        stepped_serial = frame_serial;
        const double t = now_seconds();
        float dt = static_cast<float>(t - last_time);
        last_time = t;
        if (dt < 0.0f)
            dt = 0.0f;
        if (dt > 0.1f)
            dt = 0.1f; /* a stall must not throw springs across the screen */
        clock += dt;
        frame_dt = dt;
        return dt;
    }

    /* Records `screen` into the current AGC frame. */
    template <typename DrawFn>
    int render(Screen screen, int width, int height, DrawFn &&draw_screen, bool with_rail = true)
    {
        if (!start())
            return 0;
        if (current != screen)
        {
            current = screen;
            if (screen == Screen::home)
                home.enter();
            else if (screen == Screen::list)
                list.enter();
            else if (screen == Screen::browser)
                browser.enter();
            else if (screen == Screen::settings)
                settings.enter();
            else if (screen == Screen::osd)
                osd.enter();
            else if (screen == Screen::subtitles)
                subtitles.enter();
            else if (screen == Screen::mediainfo)
                mediainfo.enter();
            else if (screen == Screen::about)
                about.enter();
            else if (screen == Screen::changelog)
                changelog.enter();
            else if (screen == Screen::closed)
                closed.enter();
            else if (screen == Screen::reader)
                reader.enter();
            else if (screen == Screen::image)
                image.enter();
            else if (screen == Screen::surround)
                surround.enter();
            else if (screen == Screen::provider)
                provider.enter();
        }
        const float dt = step();
        rail.update(dt);
        drawn_last_frame = screen;
        idle_frames = 0;

        evo_agc_runtime_frame_begin();
        Context ctx{fonts, *textures, palette, clock};
        hui::gfx::DrawList &list = scratch;
        list.clear();
        draw_screen(dt, list, ctx);
        if (with_rail)
            rail.draw(list, ctx);
        draw_batch(list, width, height);
        return 1;
    }

    /* An overlay over this frame's screen: leaves `current` alone, and runs
     * the overlay's entrance when it was not up on the previous frame. */
    template <typename DrawFn>
    int render_overlay(Screen overlay, int width, int height, DrawFn &&draw_overlay)
    {
        if (!start())
            return 0;
        const int slot = static_cast<int>(overlay);
        /* Not drawn this frame or the one before: it has just appeared. */
        const bool fresh = overlay_serial[slot] != frame_serial && overlay_serial[slot] + 1 != frame_serial;
        if (fresh)
        {
            if (overlay == Screen::dialog)
                dialog.enter();
            else if (overlay == Screen::toast)
                toast.enter();
            else if (overlay == Screen::keyboard)
                keyboard.enter();
        }
        overlay_serial[slot] = frame_serial;
        const float dt = step();
        if (overlay == Screen::dialog)
            dialog_up = true;

        evo_agc_runtime_frame_begin();
        Context ctx{fonts, *textures, palette, clock};
        hui::gfx::DrawList &list = overlay_scratch;
        list.clear();
        draw_overlay(dt, list, ctx);
        draw_batch(list, width, height);
        return 1;
    }

    hui::gfx::DrawList scratch;
    hui::gfx::DrawList overlay_scratch;
};

Kit &kit()
{
    /* Never destroyed: shutdown is explicit (evo_hui_shutdown). */
    static Kit *k = new Kit();
    return *k;
}

} // namespace

extern "C" {

int evo_hui_start(void)
{
    return kit().start() ? 1 : 0;
}

const char *evo_hui_fail_reason(void)
{
    return kit().fail_reason;
}

void evo_hui_shutdown(void)
{
    Kit &k = kit();
    if (k.state != Kit::up)
        return;
    k.textures.reset();
    k.host.reset();
    k.batch.release();
    k.state = Kit::failed;
}

int evo_hui_wants_frame(void)
{
    Kit &k = kit();
    return (k.state == Kit::up && k.drawn_last_frame != Screen::none) ? 1 : 0;
}

void evo_hui_end_frame(void)
{
    Kit &k = kit();
    if (k.state != Kit::up)
        return;
    k.batch.end_frame();
    ++k.frame_serial;
    k.textures->tick();
    /* A frame in which no kit screen drew: nothing of the kit is on screen. */
    if (++k.idle_frames > 1)
    {
        k.drawn_last_frame = Screen::none;
        k.current = Screen::none;
    }
}

void evo_hui_theme_assets_changed(void)
{
    Kit &k = kit();
    if (k.state == Kit::up && k.textures)
        k.textures->clear();
}

void evo_hui_set_theme(const evo_ui_theme_t *theme)
{
    if (theme)
        kit().palette = evo::kit::Palette::from(*theme);
}

void evo_hui_update_nav(const evo_ui_nav_params_t *params)
{
    if (params)
        kit().rail.set(*params);
}

const char *evo_hui_dev_focus_json(const char **screen_doc, const char **modal)
{
    Kit &k = kit();
    if (modal)
        *modal = nullptr;
    if (k.state != Kit::up || k.drawn_last_frame == Screen::none)
        return nullptr;
    const char *doc = doc_name(k.drawn_last_frame);
    if (screen_doc)
        *screen_doc = doc;

    evo::kit::FocusInfo f;
    const bool dialog_shown = k.overlay_serial[static_cast<int>(Screen::dialog)] + 1 >= k.frame_serial;
    const bool kb_shown = k.overlay_serial[static_cast<int>(Screen::keyboard)] + 1 >= k.frame_serial;
    bool has = kb_shown && k.keyboard.focus(&f);
    if (has)
    {
        doc = "hui_keyboard";
        if (modal)
            *modal = "keyboard";
    }
    if (!has && dialog_shown && k.dialog.focus(&f))
    {
        has = true;
        doc = "hui_dialog";
        if (modal)
            *modal = "dialog";
    }
    if (!has)
        has = k.rail.focus(&f);
    if (!has && k.drawn_last_frame == Screen::home)
        has = k.home.focus(&f);
    else if (!has && k.drawn_last_frame == Screen::list)
        has = k.list.focus(&f);
    else if (!has && k.drawn_last_frame == Screen::browser)
        has = k.browser.focus(&f);
    else if (!has && k.drawn_last_frame == Screen::settings)
        has = k.settings.focus(&f);
    else if (!has && k.drawn_last_frame == Screen::osd)
        has = k.osd.focus(&f);
    else if (!has && k.drawn_last_frame == Screen::subtitles)
        has = k.subtitles.focus(&f);
    else if (!has && k.drawn_last_frame == Screen::mediainfo)
        has = k.mediainfo.focus(&f);
    else if (!has && k.drawn_last_frame == Screen::about)
        has = k.about.focus(&f);
    else if (!has && k.drawn_last_frame == Screen::changelog)
        has = k.changelog.focus(&f);
    else if (!has && k.drawn_last_frame == Screen::reader)
        has = k.reader.focus(&f);
    else if (!has && k.drawn_last_frame == Screen::image)
        has = k.image.focus(&f);
    else if (!has && k.drawn_last_frame == Screen::surround)
        has = k.surround.focus(&f);
    else if (!has && k.drawn_last_frame == Screen::provider)
        has = k.provider.focus(&f);
    else if (!has && k.drawn_last_frame == Screen::webpage)
        has = evo::kit::web_browser_focus(&f);
    static std::string o;
    o.clear();
    if (!has)
    {
        o = "null";
        return o.c_str();
    }
    auto str = [&](const std::string &s) {
        o += '"';
        for (unsigned char c : s)
        {
            if (c == '"' || c == '\\')
            {
                o += '\\';
                o += static_cast<char>(c);
            }
            else if (c < 0x20)
            {
                char b[8];
                std::snprintf(b, sizeof b, "\\u%04x", c);
                o += b;
            }
            else
            {
                o += static_cast<char>(c);
            }
        }
        o += '"';
    };
    o += "{\"id\":";
    str(f.id);
    o += ",\"tag\":\"hui\",\"class\":\"focused\",\"text\":";
    str(f.text);
    o += ",\"doc\":";
    str(doc);
    char b[160];
    std::snprintf(b, sizeof b,
                  ",\"index\":%d,\"total\":%d,\"rect\":{\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d}",
                  f.index, f.total, static_cast<int>(f.rect.x), static_cast<int>(f.rect.y),
                  static_cast<int>(f.rect.w), static_cast<int>(f.rect.h));
    o += b;
    o += ",\"focusable\":[";
    for (std::size_t i = 0; i < f.focusable.size(); ++i)
    {
        if (i)
            o += ',';
        o += "{\"id\":";
        str(f.focusable[i].first);
        o += ",\"text\":";
        str(f.focusable[i].second);
        o += '}';
    }
    o += "]}";
    return o.c_str();
}

void evo_hui_update_launch(const evo_ui_launch_params_t *params)
{
    if (params)
        kit().home.set(*params);
}

int evo_hui_render_launch(int width, int height)
{
    Kit &k = kit();
    return k.render(Screen::home, width, height,
                    [&](float dt, hui::gfx::DrawList &list, const Context &ctx) {
                        k.home.update(dt);
                        k.home.draw(list, ctx);
                    });
}

void evo_hui_update_list(const evo_ui_list_params_t *params)
{
    if (params)
        kit().list.set(*params);
}

int evo_hui_render_list(int width, int height)
{
    Kit &k = kit();
    return k.render(Screen::list, width, height,
                    [&](float dt, hui::gfx::DrawList &list, const Context &ctx) {
                        k.list.update(dt);
                        k.list.draw(list, ctx);
                    });
}

void evo_hui_update_browser(const evo_ui_browser_params_t *params)
{
    if (params)
        kit().browser.set(*params);
}

int evo_hui_render_browser(int width, int height)
{
    Kit &k = kit();
    return k.render(Screen::browser, width, height,
                    [&](float dt, hui::gfx::DrawList &list, const Context &ctx) {
                        k.browser.update(dt);
                        k.browser.draw(list, ctx);
                    });
}

void evo_hui_update_settings(const evo_ui_settings_params_t *params)
{
    if (params)
        kit().settings.set(*params);
}

int evo_hui_render_settings(int width, int height)
{
    Kit &k = kit();
    return k.render(Screen::settings, width, height,
                    [&](float dt, hui::gfx::DrawList &list, const Context &ctx) {
                        k.settings.update(dt);
                        k.settings.draw(list, ctx);
                    });
}

void evo_hui_update_playback(const evo_playback_osd_params_t *params)
{
    if (params)
        kit().osd.set(*params);
}

void evo_hui_update_perf_hud(const evo_perf_hud_t *hud)
{
    if (hud)
        kit().osd.set_hud(*hud);
}

int evo_hui_render_playback_osd(int width, int height)
{
    Kit &k = kit();
    if (!k.start())
        return 0;
    /* Over the video: no rail, no backdrop. */
    return k.render(
        Screen::osd, width, height,
        [&](float dt, hui::gfx::DrawList &list, const Context &ctx) {
            k.osd.update(dt);
            k.osd.draw(list, ctx);
        },
        false);
}

void evo_hui_update_subtitles(const evo_ui_subtitles_params_t *params)
{
    if (params)
        kit().subtitles.set(*params);
}

int evo_hui_render_subtitles(int width, int height)
{
    Kit &k = kit();
    return k.render(
        Screen::subtitles, width, height,
        [&](float dt, hui::gfx::DrawList &list, const Context &ctx) {
            k.subtitles.update(dt);
            k.subtitles.draw(list, ctx);
        },
        false);
}

void evo_hui_update_mediainfo(const evo_ui_mediainfo_params_t *params)
{
    if (params)
        kit().mediainfo.set(*params);
}

int evo_hui_render_mediainfo(int width, int height)
{
    Kit &k = kit();
    return k.render(
        Screen::mediainfo, width, height,
        [&](float dt, hui::gfx::DrawList &list, const Context &ctx) {
            k.mediainfo.update(dt);
            k.mediainfo.draw(list, ctx);
        },
        false);
}

void evo_hui_update_about(const evo_ui_about_params_t *params)
{
    if (params)
        kit().about.set(*params);
}

int evo_hui_render_about(int width, int height)
{
    Kit &k = kit();
    return k.render(Screen::about, width, height,
                    [&](float dt, hui::gfx::DrawList &list, const Context &ctx) {
                        k.about.update(dt);
                        k.about.draw(list, ctx);
                    });
}

void evo_hui_update_changelog(const evo_ui_changelog_params_t *params)
{
    if (params)
        kit().changelog.set(*params);
}

int evo_hui_render_changelog(int width, int height)
{
    Kit &k = kit();
    return k.render(Screen::changelog, width, height,
                    [&](float dt, hui::gfx::DrawList &list, const Context &ctx) {
                        k.changelog.update(dt);
                        k.changelog.draw(list, ctx);
                    });
}

int evo_hui_render_closed(int width, int height)
{
    Kit &k = kit();
    return k.render(
        Screen::closed, width, height,
        [&](float dt, hui::gfx::DrawList &list, const Context &ctx) {
            k.closed.update(dt);
            k.closed.draw(list, ctx);
        },
        false);
}

void evo_hui_update_dialog(const evo_ui_dialog_params_t *params)
{
    if (params)
        kit().dialog.set(*params);
}

int evo_hui_render_dialog(int width, int height)
{
    Kit &k = kit();
    return k.render_overlay(Screen::dialog, width, height,
                            [&](float dt, hui::gfx::DrawList &list, const Context &ctx) {
                                k.dialog.update(dt);
                                k.dialog.draw(list, ctx);
                            });
}

void evo_hui_update_toast(const evo_ui_toast_params_t *params)
{
    if (params)
        kit().toast.set(*params);
}

int evo_hui_render_toast(int width, int height)
{
    Kit &k = kit();
    return k.render_overlay(Screen::toast, width, height,
                            [&](float dt, hui::gfx::DrawList &list, const Context &ctx) {
                                k.toast.update(dt);
                                k.toast.draw(list, ctx);
                            });
}

void evo_hui_update_reader(const evo_ui_reader_params_t *params)
{
    if (params)
        kit().reader.set(*params);
}

int evo_hui_render_reader(int width, int height)
{
    Kit &k = kit();
    return k.render(Screen::reader, width, height,
                    [&](float dt, hui::gfx::DrawList &list, const Context &ctx) {
                        k.reader.update(dt);
                        k.reader.draw(list, ctx);
                    });
}

void evo_hui_update_image(const evo_ui_image_params_t *params)
{
    if (params)
        kit().image.set(*params);
}

int evo_hui_render_image(int width, int height)
{
    Kit &k = kit();
    return k.render(
        Screen::image, width, height,
        [&](float dt, hui::gfx::DrawList &list, const Context &ctx) {
            k.image.update(dt);
            k.image.draw(list, ctx);
        },
        false);
}

void evo_hui_update_surround(const evo_ui_surround_params_t *params)
{
    if (!params)
        return;
    Kit &k = kit();
    k.surround.set(*params);
    k.surround.set_display_120(evo_agc_runtime_is_120hz() != 0);
}

int evo_hui_render_surround(int width, int height)
{
    Kit &k = kit();
    return k.render(Screen::surround, width, height,
                    [&](float dt, hui::gfx::DrawList &list, const Context &ctx) {
                        k.surround.update(dt);
                        k.surround.draw(list, ctx);
                    });
}

void evo_hui_update_provider(const evo_hui_provider_params_t *params)
{
    if (params)
        kit().provider.set(*params);
}

int evo_hui_render_provider(int width, int height)
{
    Kit &k = kit();
    return k.render(Screen::provider, width, height,
                    [&](float dt, hui::gfx::DrawList &list, const Context &ctx) {
                        k.provider.update(dt);
                        k.provider.draw(list, ctx);
                    });
}

int evo_hui_render_webpage(int width, int height)
{
    Kit &k = kit();
    return k.render(
        Screen::webpage, width, height,
        [&](float dt, hui::gfx::DrawList &list, const Context &ctx) {
            k.web.update(k.batch);   /* the engine's newest frame into the page texture */
            evo::kit::web_browser_draw(list, ctx, dt);
        }); /* with EVO's rail: the browser sits right of it */
}

/* The engine page for the copied browser UI (browser/evo_browser_hooks.hpp). */
int evo_browser_page_texture(std::uint32_t *tex, float *u1, float *v1)
{
    const WebFrame &w = kit().web;
    if (!w.tex[w.cur])
        return 0;
    *tex = w.tex[w.cur];
    *u1 = w.tex_w ? static_cast<float>(w.page_w) / static_cast<float>(w.tex_w) : 1.0f;
    *v1 = w.tex_h ? static_cast<float>(w.page_h) / static_cast<float>(w.tex_h) : 1.0f;
    static float last_u = -1.0f, last_v = -1.0f;
    static int uv_logged = 0;
    if ((*u1 != last_u || *v1 != last_v) && uv_logged < 60)
    {
        ++uv_logged;
        evo_boot_log("webdiag: page uv %.4f x %.4f (page %dx%d, texture %dx%d, cur %d)", *u1, *v1, w.page_w, w.page_h, w.tex_w, w.tex_h, w.cur);
    }
    last_u = *u1;
    last_v = *v1;
    return 1;
}

int evo_hui_render_webframe(int width, int height)
{
    /* Only the spike draws the page over everything; the Browser section's
     * page screen draws it in its own frame (evo_hui_render_webpage). */
    if (!evo_browser_frame_shown() || !evo_browser_spike_overlay())
        return 0;
    Kit &k = kit();
    return k.render_overlay(Screen::webframe, width, height,
                            [&](float, hui::gfx::DrawList &list, const Context &) {
                                k.web.update(k.batch);
                                const std::uint32_t t = k.web.tex[k.web.cur];
                                if (t)
                                    list.image(t, hui::gfx::Rect{0.0f, 0.0f, 1920.0f, 1080.0f},
                                               hui::gfx::kFullUv, hui::gfx::Color{1.0f, 1.0f, 1.0f, 1.0f});
                            });
}

void evo_hui_update_keyboard(const evo_keyboard_params_t *params)
{
    if (!params)
        return;
    Kit &k = kit();
    k.keyboard_visible = params->visible != 0;
    k.keyboard.set(*params);
}

int evo_hui_render_keyboard(int width, int height)
{
    Kit &k = kit();
    if (!k.keyboard_visible)
        return 0; /* nothing to draw */
    return k.render_overlay(Screen::keyboard, width, height,
                            [&](float dt, hui::gfx::DrawList &list, const Context &ctx) {
                                k.keyboard.update(dt);
                                k.keyboard.draw(list, ctx);
                            });
}

} /* extern "C" */
