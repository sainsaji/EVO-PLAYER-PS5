/*
 * tests/test_cov_offhost.cpp - product files the host build did not compile
 * before (Sonar showed them at 0%), all plain logic:
 *
 *   pp/src/pp_audio_clock.c            the audio master clock and A/V schedule
 *   core/src/audio/bitstream.cpp       HDMI sink formats from the monitor info
 *   browser/browser/navigation.cpp     omnibox: URL or search, link resolution
 *   browser/browser/history.cpp        history and the saved tab session
 *   browser/browser/bookmarks.cpp      bookmarks file
 *   browser/browser/browser_settings.cpp  settings file and user agents
 *
 * bitstream.cpp asks the console for the HDMI monitor info through
 * sceAudioOutSysGetHdmiMonitorInfo; this file defines a stand-in that fills
 * the same buffer layout.
 */

#include "../projects/evoplayer/browser/browser/navigation.hpp"
#include "../projects/evoplayer/browser/browser/history.hpp"
#include "../projects/evoplayer/browser/browser/bookmarks.hpp"
#include "../projects/evoplayer/browser/browser/browser_settings.hpp"
#include "../projects/evoplayer/browser/web/css_engine.hpp"
#include "../projects/evoplayer/browser/web/html_document.hpp"
#include "evo/audio/bitstream.hpp"
#include "pp_audio_clock.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

extern "C" {
    extern int g_tests_run;
    extern int g_tests_passed;
    extern int g_tests_failed;
}

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

using namespace prospero::browser;

/* ---- the console call bitstream.cpp makes ---- */

static int s_hdmi_rc;
static uint8_t s_hdmi[0x180];

extern "C" int sceAudioOutSysGetHdmiMonitorInfo(int type, void *out, unsigned size)
{
    if (type != 1 || size < sizeof s_hdmi) return -1;
    std::memcpy(out, s_hdmi, sizeof s_hdmi);
    return s_hdmi_rc;
}

static void oh_sink(void)
{
    TEST_START("HDMI sink: monitor name and audio formats");
    std::memset(s_hdmi, 0, sizeof s_hdmi);
    std::memcpy(s_hdmi + 0x0B, "SONY TV\x0A    ", 13);     /* EDID pads the name with LF + spaces */
    const uint32_t n = 4;
    std::memcpy(s_hdmi + 0x94, &n, 4);
    const uint8_t fmts[4][2] = { { 1, 8 }, { 2, 6 }, { 10, 8 }, { 0, 0 } };   /* one entry every 8 bytes */
    for (int i = 0; i < 4; ++i) { s_hdmi[0x98 + i * 8] = fmts[i][0]; s_hdmi[0x98 + i * 8 + 1] = fmts[i][1]; }
    s_hdmi_rc = 0;
    pt::Sink s = pt::query_sink();
    TEST_ASSERT(s.ok && s.rc == 0 && s.name == "SONY TV", "name cut at the padding");
    TEST_ASSERT(s.formats.size() == 3 && s.formats[0].coding == 1 && s.formats[0].channels == 8 &&
                s.formats[2].coding == 10, "formats until an empty entry");
    TEST_ASSERT(s.supports(2) && s.supports(10) && !s.supports(7), "supports");

    std::memcpy(s_hdmi + 0x0B, "AVR  \x01X      ", 13);
    const uint32_t many = 1000;                               /* more than fit: bounded by the buffer */
    std::memcpy(s_hdmi + 0x94, &many, 4);
    for (int i = 0; i < 0x180 - 0x98; i += 8) { s_hdmi[0x98 + i] = 7; s_hdmi[0x98 + i + 1] = 6; }
    s = pt::query_sink();
    TEST_ASSERT(s.name == "AVR" && s.formats.size() == (0x180 - 0x98) / 8, "control byte ends the name; count bounded");
    s_hdmi[0x98] = 16;
    s = pt::query_sink();
    TEST_ASSERT(s.formats.empty(), "coding type out of range stops the list");

    s_hdmi_rc = -5;
    s = pt::query_sink();
    TEST_ASSERT(!s.ok && s.rc == -5 && s.name.empty() && s.formats.empty(), "query failed");

    TEST_ASSERT(pt::coding_for(pt::Codec::ac3) == 2 && pt::coding_for(pt::Codec::eac3) == 10 &&
                pt::coding_for(pt::Codec::dts) == 7 && pt::coding_for(pt::Codec::aac) == 6 &&
                pt::coding_for(pt::Codec::truehd) == 12 && pt::coding_for(pt::Codec::dtshd) == 11 &&
                pt::coding_for(pt::Codec::unknown) == 0, "codec to CEA-861 type");
    TEST_ASSERT(!std::strcmp(pt::coding_name(1), "PCM") && !std::strcmp(pt::coding_name(2), "Dolby Digital") &&
                !std::strcmp(pt::coding_name(6), "AAC") && !std::strcmp(pt::coding_name(7), "DTS") &&
                !std::strcmp(pt::coding_name(10), "Dolby Digital Plus") && !std::strcmp(pt::coding_name(11), "DTS-HD") &&
                !std::strcmp(pt::coding_name(12), "Dolby TrueHD") && !std::strcmp(pt::coding_name(99), "Other"), "names");
    TEST_PASS();
}

static void oh_audio_clock(void)
{
    pp_audio_clock c;
    pp_audio_clock_stats st;
    int64_t d = 0;
    TEST_START("Audio clock: prime, play, pause, seek, schedule video");
    pp_audio_clock_init(&c, 0, 0);
    TEST_ASSERT(c.sample_rate == 48000 && c.channels == 2 && c.device_latency_samples == 2048 &&
                pp_audio_clock_generation(&c) == 1 && pp_audio_clock_state(&c) == PP_AV_CLOCK_UNPRIMED, "defaults");
    TEST_ASSERT(pp_audio_clock_media_us(&c) == 0 && pp_audio_clock_schedule_video(&c, 0, &d) == PP_AV_HOLD && d == 0,
                "unprimed: hold");

    pp_audio_clock_note_submitted(&c, 4800);                  /* ignored before prime */
    TEST_ASSERT(c.samples_submitted == 0, "not primed");
    pp_audio_clock_prime(&c, 10000000);
    TEST_ASSERT(pp_audio_clock_state(&c) == PP_AV_CLOCK_PRIMING && pp_audio_clock_media_us(&c) == 10000000, "primed at the first pts");
    pp_audio_clock_note_submitted(&c, 1048);                  /* still inside the device latency */
    TEST_ASSERT(c.samples_played == 0 && c.samples_queued == 1048 && pp_audio_clock_media_us(&c) == 10000000, "in the device");
    pp_audio_clock_note_submitted(&c, 48000);                 /* 49048 in, 2048 queued: 47000 played */
    TEST_ASSERT(c.samples_played == 47000 && pp_audio_clock_media_us(&c) == 10000000 + 979166, "latency-corrected playhead");
    pp_audio_clock_mark_running(&c);
    TEST_ASSERT(pp_audio_clock_is_running(&c), "running");

    /* Video against the audio clock (audio at ~10.979 s). */
    const int64_t a = pp_audio_clock_media_us(&c);
    TEST_ASSERT(pp_audio_clock_schedule_video(&c, a - 100000, &d) == PP_AV_DROP && d == -100000, "100 ms late: drop");
    TEST_ASSERT(pp_audio_clock_schedule_video(&c, a - 20000, &d) == PP_AV_PRESENT, "20 ms late: show");
    TEST_ASSERT(pp_audio_clock_schedule_video(&c, a + 5000, nullptr) == PP_AV_PRESENT, "on time");
    pp_audio_clock_set_thresholds(&c, 1000, 0, 2000, 0);     /* 0 keeps a threshold */
    TEST_ASSERT(c.on_time_us == 1000 && c.late_drop_us == 45000 && c.max_early_us == 2000 && c.hard_resync_us == 500000, "thresholds");
    TEST_ASSERT(pp_audio_clock_schedule_video(&c, a + 9000000, &d) == PP_AV_PRESENT && d == 9000000, "far early: short wait, shown");

    pp_audio_clock_set_from_fps(&c, 24.0);
    TEST_ASSERT(c.on_time_us == 13888 && c.late_drop_us == 54165 && c.max_early_us == 291662, "from 24 fps");
    pp_audio_clock_set_from_fps(&c, 240.0);
    TEST_ASSERT(c.on_time_us == 8000 && c.late_drop_us == 40000 && c.max_early_us == 100000, "floors at high fps");
    pp_audio_clock_set_from_fps(&c, 0.5);
    TEST_ASSERT(c.on_time_us == 8000, "below 1 fps ignored");

    pp_audio_clock_pause(&c);
    TEST_ASSERT(pp_audio_clock_state(&c) == PP_AV_CLOCK_PAUSED && pp_audio_clock_media_us(&c) == a, "paused at the playhead");
    TEST_ASSERT(pp_audio_clock_schedule_video(&c, a, &d) == PP_AV_HOLD, "paused: hold");
    pp_audio_clock_pause(&c);
    pp_audio_clock_resume(&c);
    pp_audio_clock_resume(&c);
    pp_audio_clock_get_stats(&c, &st);
    TEST_ASSERT(pp_audio_clock_is_running(&c) && st.pause_count == 1 && st.resume_count == 1 && st.last_media_us == a &&
                st.samples_played == 47000 && st.device_latency_us == 42666, "resumed once");

    pp_audio_clock_set_device_latency_samples(&c, 0);
    TEST_ASSERT(c.samples_played == 49048, "no latency: all played");
    pp_audio_clock_note_underrun(&c);
    pp_audio_clock_begin_seek(&c);
    TEST_ASSERT(pp_audio_clock_state(&c) == PP_AV_CLOCK_SEEKING && pp_audio_clock_generation(&c) == 2 &&
                pp_audio_clock_media_us(&c) == 0 && c.samples_submitted == 0, "seeking");
    pp_audio_clock_mark_running(&c);
    TEST_ASSERT(pp_audio_clock_is_running(&c), "running again");
    pp_audio_clock_mark_eof(&c);
    TEST_ASSERT(pp_audio_clock_media_us(&c) == 0 && !pp_audio_clock_is_running(&c), "eof");
    pp_audio_clock_mark_running(&c);
    TEST_ASSERT(pp_audio_clock_state(&c) == PP_AV_CLOCK_EOF, "eof is not restarted by mark_running");

    pp_audio_clock_reset(&c);
    pp_audio_clock_get_stats(&c, &st);
    TEST_ASSERT(pp_audio_clock_state(&c) == PP_AV_CLOCK_UNPRIMED && pp_audio_clock_generation(&c) == 3 &&
                c.sample_rate == 48000 && c.on_time_us == 8000 && st.resets == 1 && st.underruns == 0, "reset keeps the setup");

    /* NULL is safe everywhere. */
    pp_audio_clock_init(nullptr, 1, 1);
    pp_audio_clock_prime(nullptr, 0);
    pp_audio_clock_begin_seek(nullptr);
    pp_audio_clock_reset(nullptr);
    pp_audio_clock_get_stats(nullptr, &st);
    TEST_ASSERT(pp_audio_clock_schedule_video(nullptr, 0, &d) == PP_AV_HOLD && pp_audio_clock_media_us(nullptr) == 0 &&
                pp_audio_clock_generation(nullptr) == 0 && !pp_audio_clock_is_running(nullptr), "null");
    TEST_PASS();
}

static void oh_navigation(void)
{
    TEST_START("Browser: omnibox, search URLs, link resolution");
    TEST_ASSERT(Navigation::resolve_input("   ") == "about:start", "empty");
    TEST_ASSERT(Navigation::resolve_input(" HTTPS://Example.com/x ") == "HTTPS://Example.com/x", "scheme kept, trimmed");
    TEST_ASSERT(Navigation::resolve_input("about:blank") == "about:blank", "about:");
    TEST_ASSERT(Navigation::resolve_input("example.com/path") == "https://example.com/path", "bare domain");
    TEST_ASSERT(Navigation::resolve_input("localhost") == "https://localhost", "localhost");
    TEST_ASSERT(Navigation::resolve_input("cats & dogs?") == "https://html.duckduckgo.com/html/?q=cats+%26+dogs%3F", "search");
    TEST_ASSERT(Navigation::resolve_input("ps5", SearchEngine::Google) == "https://www.google.com/search?q=ps5&gbv=1", "google");
    TEST_ASSERT(Navigation::make_search_url("a b", SearchEngine::Bing) == "https://www.bing.com/search?q=a+b", "bing");
    TEST_ASSERT(Navigation::make_search_url("x", SearchEngine::Startpage) == "https://www.startpage.com/sp/search?query=x", "startpage");
    TEST_ASSERT(!Navigation::is_direct_url(".com") && !Navigation::is_direct_url("word.") &&
                !Navigation::is_direct_url("two words.com") && Navigation::is_direct_url("10.0.0.1"), "direct url rules");
    TEST_ASSERT(Navigation::url_encode("a-_.~Z9 /\xC3\xA9") == "a-_.~Z9+%2F%C3%A9", "encode");
    TEST_ASSERT(!std::strcmp(Navigation::search_engine_name(SearchEngine::Google), "Google") &&
                !std::strcmp(Navigation::search_engine_name(SearchEngine::Bing), "Bing") &&
                !std::strcmp(Navigation::search_engine_name(SearchEngine::Startpage), "Startpage") &&
                !std::strcmp(Navigation::search_engine_name(SearchEngine::DuckDuckGo), "DuckDuckGo"), "engine names");
    TEST_ASSERT(Navigation::extract_host("https://a.b:8443/x") == "a.b" && Navigation::extract_host("plain/x") == "plain", "host");
    TEST_ASSERT(Navigation::is_secure("HTTPS://x") && !Navigation::is_secure("http://x"), "secure");

    const char *base = "https://site.org/dir/page.html#top";
    TEST_ASSERT(Navigation::resolve_link(base, "") == base, "empty href");
    TEST_ASSERT(Navigation::resolve_link(base, "http://o/x") == "http://o/x", "absolute");
    TEST_ASSERT(Navigation::resolve_link(base, "javascript:void(0)") == "javascript:void(0)", "javascript:");
    TEST_ASSERT(Navigation::resolve_link(base, "//cdn.org/a.js") == "https://cdn.org/a.js", "protocol-relative");
    TEST_ASSERT(Navigation::resolve_link(base, "/root") == "https://site.org/root", "root-relative");
    TEST_ASSERT(Navigation::resolve_link(base, "#end") == "https://site.org/dir/page.html#end", "anchor replaces anchor");
    TEST_ASSERT(Navigation::resolve_link("http://h/p", "#a") == "http://h/p#a", "anchor added");
    TEST_ASSERT(Navigation::resolve_link(base, "next.html") == "https://site.org/dir/next.html", "path-relative");
    TEST_ASSERT(Navigation::resolve_link("http://h", "x") == "http://h/x", "base without a path");
    TEST_ASSERT(Navigation::resolve_link("h.org", "/r") == "https://h.org/r", "base without a scheme");

    TEST_ASSERT(Navigation::is_tv_app("https://tv.youtube.com") && Navigation::is_tv_app("https://www.youtube.com/tv#/") &&
                Navigation::is_tv_app("https://x.com/leanback?a=1") && Navigation::is_tv_app("x.com/tv"), "tv apps");
    TEST_ASSERT(!Navigation::is_tv_app("https://x.com/tvshows") && !Navigation::is_tv_app("https://x.com") &&
                !Navigation::is_tv_app("https://x.com/a/tv"), "not tv apps");
    TEST_PASS();
}

static void oh_history(void)
{
    TEST_START("Browser: history, tab session");
    History h;
    TEST_ASSERT(h.empty() && !h.record("about:start", "x", 1) && !h.record("file:///a", "x", 1), "only web pages");
    TEST_ASSERT(h.record("https://a.org", "A\ttab", 10) && h.entries()[0].title == "A tab", "title on one line");
    TEST_ASSERT(!h.record("https://a.org", "", 11) && !h.record("https://a.org", "A tab", 12), "same page again: nothing new");
    TEST_ASSERT(h.record("https://a.org", "A2", 13) && h.entries().size() == 1 && h.entries()[0].title == "A2", "title updated");
    TEST_ASSERT(h.record("https://b.org", "B", 20) && h.record("https://a.org", "", 30), "revisit");
    TEST_ASSERT(h.entries().size() == 2 && h.entries()[0].url == "https://a.org" && h.entries()[0].title == "A2" &&
                h.entries()[0].visited == 30, "moved to front, old title kept");
    for (int i = 0; i < 510; ++i) h.record("https://n.org/" + std::to_string(i), "", i);
    TEST_ASSERT(h.entries().size() == History::kMaxEntries && h.entries()[0].url == "https://n.org/509", "capped at 500");

    const std::string path = "/tmp/evo_cov_history.txt";
    TEST_ASSERT(h.save_to_file(path), "saved");
    History g;
    TEST_ASSERT(g.load_from_file(path) && g.entries().size() == History::kMaxEntries &&
                g.entries()[0].url == "https://n.org/509" && g.entries()[0].visited == 509, "loaded");
    std::FILE *f = std::fopen(path.c_str(), "wb");
    std::fputs("# c\r\nno tab\n5\tfile:///x\tbad\n7\thttps://ok.org\n8\thttps://t.org\tTitle\r\n", f);
    std::fclose(f);
    TEST_ASSERT(g.load_from_file(path) && g.entries().size() == 2 && g.entries()[0].title.empty() &&
                g.entries()[1].title == "Title" && g.entries()[1].visited == 8, "odd lines skipped");
    TEST_ASSERT(g.remove(1) && !g.remove(5) && g.entries().size() == 1, "remove");
    g.clear();
    TEST_ASSERT(g.empty() && !g.load_from_file("/tmp/evo_cov_no_such_file"), "clear, missing file");
    std::remove(path.c_str());

    TabSession s;
    s.urls = { "https://a.org", "https://b.org" };
    s.active = 1;
    TEST_ASSERT(s.encode() == "active=1\nhttps://a.org\nhttps://b.org\n", "encode");
    TabSession t;
    TEST_ASSERT(TabSession::decode("active=7\nhttps://x\nwith space\n\n", &t) && t.urls.size() == 1 && t.active == 0, "decode clamps");
    TEST_ASSERT(!TabSession::decode("active=0\n", &t), "no tabs");
    TEST_ASSERT(s.save_to_file("/tmp/evo_cov_tabs.txt") && t.load_from_file("/tmp/evo_cov_tabs.txt") &&
                t.urls == s.urls && t.active == 1, "round trip");
    std::remove("/tmp/evo_cov_tabs.txt");
    TEST_ASSERT(is_restorable_url("http://x") && !is_restorable_url("about:blank"), "restorable");
    TEST_PASS();
}

static void oh_bookmarks_settings(void)
{
    TEST_START("Browser: bookmarks and settings files");
    Bookmarks b;
    TEST_ASSERT(b.items().size() == 8 && b.is_bookmarked("https://github.com"), "defaults");
    b.add_bookmark("Mine", "https://mine.org");
    b.add_bookmark("Dup", "https://mine.org");
    TEST_ASSERT(b.items().size() == 9 && b.items().back().category == "User", "added once");
    TEST_ASSERT(b.remove_bookmark("https://github.com") && !b.remove_bookmark("https://github.com"), "removed");
    const std::string path = "/tmp/evo_cov_bookmarks.txt";
    TEST_ASSERT(b.save_to_file(path), "saved");
    Bookmarks c;
    c.remove_bookmark("https://archive.org");
    TEST_ASSERT(c.load_from_file(path) && c.items().size() == 8 && c.items().back().title == "Mine" &&
                c.is_bookmarked("https://archive.org") && !c.is_bookmarked("https://github.com"), "loaded");
    std::FILE *f = std::fopen(path.c_str(), "wb");
    std::fputs("# only junk\r\none\ttwo\n", f);
    std::fclose(f);
    TEST_ASSERT(c.load_from_file(path) && c.items().size() == 8, "nothing usable: defaults back");
    TEST_ASSERT(!c.load_from_file("/tmp/evo_cov_no_such_file"), "missing file");
    std::remove(path.c_str());

    BrowserSettings s;
    TEST_ASSERT(s.engine_user_agent().empty() && s.user_agent_string().find("PlayStation 5") != std::string::npos, "system UA");
    static const struct { UserAgentMode m; const char *name, *ua; } k[] = {
        { UserAgentMode::DesktopChrome, "Desktop (Chrome)", "Chrome/128" },
        { UserAgentMode::DesktopSafari, "Desktop (Safari)", "Macintosh" },
        { UserAgentMode::MobileSafari, "Mobile (iPhone)", "iPhone" },
        { UserAgentMode::ChromecastTV, "Smart TV (Chromecast)", "CrKey" },
        { UserAgentMode::ProsperoPS5, "PlayStation 5 (system)", "ProsperoBrowser" },
    };
    for (const auto &e : k) {
        s.user_agent_mode = e.m;
        TEST_ASSERT(!std::strcmp(user_agent_mode_name(e.m), e.name) && s.user_agent_string().find(e.ua) != std::string::npos, e.name);
    }
    s.user_agent_mode = UserAgentMode::MobileSafari;
    TEST_ASSERT(s.engine_user_agent() == s.user_agent_string(), "engine gets the chosen UA");

    s.search_engine = SearchEngine::Bing;
    s.javascript_enabled = false;
    s.webgl_enabled = false;
    s.theme_index = 3;
    s.cursor_sensitivity = 1.5f;
    s.default_zoom = 1.25f;
    s.restore_tabs = false;
    const std::string sp = "/tmp/evo_cov_browser.cfg";
    TEST_ASSERT(s.save_to_file(sp), "settings saved");
    BrowserSettings r;
    TEST_ASSERT(r.load_from_file(sp) && r.search_engine == SearchEngine::Bing && r.user_agent_mode == UserAgentMode::MobileSafari &&
                !r.javascript_enabled && !r.webgl_enabled && r.theme_index == 3 && r.cursor_sensitivity == 1.5f &&
                r.default_zoom == 1.25f && !r.restore_tabs, "round trip");
    f = std::fopen(sp.c_str(), "wb");
    std::fputs("# x\r\nnoequals\njavascript_enabled=true\nrestore_tabs=true\nwebgl_enabled=yes\nunknown=1\n", f);
    std::fclose(f);
    TEST_ASSERT(r.load_from_file(sp) && r.javascript_enabled && r.restore_tabs && !r.webgl_enabled, "true/1, anything else false");
    TEST_ASSERT(!r.load_from_file("/tmp/evo_cov_no_such_file"), "missing");
    std::remove(sp.c_str());
    TEST_PASS();
}

static bool oh_color(const char *s, int r, int g, int b, int a)
{
    prospero::web::CssColor c;
    return prospero::web::CssColor::parse(s, c) && c.r == r && c.g == g && c.b == b && c.a == a;
}

static void oh_css(void)
{
    using namespace prospero::web;
    CssColor c;
    TEST_START("Browser: CSS colours, declarations, cascade");
    TEST_ASSERT(oh_color(" #fff ", 255, 255, 255, 255) && oh_color("#1234", 0x11, 0x22, 0x33, 0x44) &&
                oh_color("#a0b0c0", 0xa0, 0xb0, 0xc0, 255) && oh_color("#A0B0C080", 0xa0, 0xb0, 0xc0, 0x80), "hex forms");
    TEST_ASSERT(!CssColor::parse("#zzz", c) && !CssColor::parse("#12345", c) && !CssColor::parse("#gg0000", c) &&
                !CssColor::parse("  ", c), "bad hex");
    TEST_ASSERT(oh_color("rgb(1, 2, 300)", 1, 2, 255, 255) && oh_color("rgba(10 20 30 / 0.5)", 10, 20, 30, 127), "rgb()");
    TEST_ASSERT(!CssColor::parse("rgb(1,2)", c) && oh_color("Teal", 20, 184, 166, 255) && oh_color("transparent", 0, 0, 0, 0) &&
                !CssColor::parse("nope", c), "names");
    CssColor u{1, 2, 3, 4};
    TEST_ASSERT(u.to_u32() == 0x01020304u && !u.is_transparent(), "packed");

    BlockStyle s = CssEngine::parse_declarations(
        "color: red; background: #000; border: 2px solid blue; border-radius: 1em; font-size: large; "
        "font-weight: 700; font-style: italic; text-decoration: underline overline; text-align: center; "
        "display: none; padding: 10pt; margin-top: 50%; margin-bottom: 4px; opacity: 0.5; bogus; :x; color:");
    TEST_ASSERT(s.has_color && s.color.r == 239 && s.color.a == 127 && s.has_bg && s.background_color.a == 127, "colours, opacity");
    TEST_ASSERT(s.has_border && s.border_width == 2.0f && s.border_color.b == 246 && s.border_radius == 18.0f, "border shorthand, em");
    TEST_ASSERT(s.has_font_size && s.font_size == 22.0f && s.has_bold && s.is_bold && s.is_italic && s.is_underline, "font");
    TEST_ASSERT(s.has_align && s.text_align == 1 && s.display_none, "align, display");
    TEST_ASSERT(s.padding_x > 13.3f && s.padding_x < 13.4f && s.margin_top == 9.0f && s.margin_bottom == 4.0f, "pt, %, px");
    s = CssEngine::parse_declarations("border-color: #333; font-weight: normal; text-align: right; font-size: 14px;"
                                      "padding-left: 3px; padding-top: 2; border-width: 4px");
    TEST_ASSERT(s.has_border && s.border_width == 4.0f && s.has_bold && !s.is_bold && s.text_align == 2 &&
                s.font_size == 14.0f && s.padding_x == 3.0f && s.padding_y == 2.0f, "longhands, unitless");
    s = CssEngine::parse_declarations("text-align: left; font-size: xx-large; font-weight: 500");
    TEST_ASSERT(s.has_align && s.text_align == 0 && s.font_size == 32.0f && !s.has_bold, "left, keywords, weight 500 unset");

    CssEngine e;
    BlockStyle h1 = e.compute_style("H1", "", "");
    TEST_ASSERT(h1.font_size == 32.0f && h1.is_bold && h1.margin_bottom == 16.0f, "built-in h1");
    TEST_ASSERT(e.compute_style("h5", "", "").is_bold, "grouped selector");
    TEST_ASSERT(e.has_body_background() && e.body_background().r == 0x0d, "built-in body background");

    e.parse_stylesheet("/* note */ .note { color: #00ff00 } p.big { font-size: 40px } div#box { padding: 5px }"
                       " * { font-style: italic } body { background: #101010 }");
    BlockStyle p = e.compute_style("p", " big  note ", "");
    TEST_ASSERT(p.color.g == 255 && p.font_size == 40.0f && p.is_italic, "class, tag.class, *");
    TEST_ASSERT(e.compute_style("div", "", "box").padding_x == 5.0f, "tag#id");
    TEST_ASSERT(e.compute_style("p", "", "", "color: #123456").color.r == 0x12, "inline wins");
    TEST_ASSERT(e.body_background().r == 0x10, "page body background");
    e.compute_style("body", "", "", "background: #202020");
    TEST_ASSERT(e.body_background().r == 0x20, "inline body background");

    /* BUG #326: rules apply in source order; specificity is computed but unused,
     * so a later "p" beats an earlier "#main". It should stay blue. */
    e.parse_stylesheet("#main { color: #0000ff } p { color: #ff0000 }");
    TEST_ASSERT(e.compute_style("p", "", "main").color.r == 255, "BUG #326: tag rule beats id rule");
    /* BUG #327: the @media block's closing brace is glued to the next
     * selector, so the rule after it is lost. ".after" should match. */
    e.parse_stylesheet("@media screen { p { color: red } } .after { color: #00ff00 }");
    TEST_ASSERT(!e.compute_style("div", "after", "").has_color, "BUG #327: rule after @media lost");

    e.reset();
    TEST_ASSERT(e.body_background().r == 0x0d && e.compute_style("p", "note", "").color.r == 0xcb, "reset to built-ins");
    e.parse_stylesheet("p { color: red ");             /* no closing brace: ignored */
    TEST_ASSERT(e.compute_style("p", "", "").color.r == 0xcb, "unterminated rule ignored");
    TEST_PASS();
}

static bool oh_has_text(const prospero::web::HtmlDocument &d, const char *needle)
{
    for (const auto &b : d.blocks())
        if (b.text.find(needle) != std::string::npos || b.link_url.find(needle) != std::string::npos) return true;
    return false;
}

static void oh_html_entities(void)
{
    using namespace prospero::web;
    TEST_START("Browser: numeric entities, skipped body tags, h2");
    HtmlDocument d;
    const std::string html =
        "<body><style>p{}</style><iframe src=x>no</iframe><template><p>no</p></template>"
        "<h2>Sub</h2><p>&#xe9;&#X4E2D;&#x1F600;&#xA9; &#233;&#20013; &#xZZ; &#12a;</p></body>";
    TEST_ASSERT(d.parse_and_layout(html, "https://a.example/", 1280, 720), "parsed");
    const auto &bl = d.blocks();
    TEST_ASSERT(bl.size() == 2 && bl[0].type == BlockType::Heading2 && bl[0].text == "Sub", "h2, skipped tags gone");
    TEST_ASSERT(bl[1].text.rfind("\xC3\xA9\xE4\xB8\xAD\xF0\x9F\x98\x80\xC2\xA9 \xC3\xA9\xE4\xB8\xAD", 0) == 0,
                "hex and decimal to 2, 3 and 4 byte UTF-8");
    TEST_ASSERT(bl[1].text.find("&#xZZ;") != std::string::npos && bl[1].text.find("&#12a;") != std::string::npos,
                "bad entities kept as text");
    TEST_ASSERT(!oh_has_text(d, "no"), "iframe and template content dropped");
    TEST_PASS();
}

static void oh_html(void)
{
    using namespace prospero::web;
    TEST_START("Browser: HTML to blocks, links, built-in pages");
    HtmlDocument d;
    TEST_ASSERT(d.is_empty() && d.title() == "New Tab", "new tab");
    const std::string html =
        "<html><head><title> My &amp; Page </title><style>p{color:red}</style></head>"
        "<body class=x><!-- hidden --><h1>Head</h1><p>Some <b>bold</b>\n text &lt;3 &#65;&#x42;</p>"
        "<a href=\"/x\">Go there</a><ul><li>One</li></ul><hr><pre>code()</pre><h4>Small</h4>"
        "<script>document.write('no')</script><noscript>no</noscript><svg><text>no</text></svg>"
        "<p>Line<br>two <input value=\"v\"></p></body></html>";
    TEST_ASSERT(d.parse_and_layout(html, "https://site.org/dir/page", 1280, 720), "parsed");
    TEST_ASSERT(d.title() == "My & Page" && d.url() == "https://site.org/dir/page", "title decoded");
    const auto &bl = d.blocks();
    TEST_ASSERT(bl.size() >= 8, "blocks");
    TEST_ASSERT(bl[0].type == BlockType::Heading1 && bl[0].text == "Head", "h1");
    TEST_ASSERT(bl[1].type == BlockType::Paragraph && bl[1].text == "Some bold text <3 AB", "inline tags, entities, spaces");
    TEST_ASSERT(bl[2].type == BlockType::Link && bl[2].text == "Go there" && bl[2].link_url == "https://site.org/x", "link resolved");
    TEST_ASSERT(bl[3].type == BlockType::ListItem && bl[4].type == BlockType::Divider && bl[5].type == BlockType::CodeBlock &&
                bl[6].type == BlockType::Heading3, "list, rule, code, h4");
    TEST_ASSERT(oh_has_text(d, "[v]") && !oh_has_text(d, "no"), "input value kept; script, noscript, svg dropped");
    TEST_ASSERT(d.links().size() == 1 && d.total_height() > 0.0f, "one link, laid out");
    const LinkTarget &lt = d.links()[0];
    const LinkTarget *hit = d.hit_test_link(lt.box.x + lt.box.width / 2, lt.box.y + lt.box.height / 2);
    TEST_ASSERT(hit && hit->url == "https://site.org/x", "hit test");
    TEST_ASSERT(d.hit_test_link(-50, -50) == nullptr, "miss");

    TEST_ASSERT(d.parse_and_layout("<p>no title</p>", "http://host.lan:8080/", 800, 600) && d.title() == "host.lan", "title from host");
    TEST_ASSERT(d.parse_and_layout("<head></head>text only", "", 800, 600) && d.title() == "Web Page" &&
                d.blocks().size() == 1 && d.blocks()[0].text == "text only", "no body tag, no host");

    std::string big;
    for (int i = 0; i < 1100; ++i) big += "<p>x</p>";
    TEST_ASSERT(d.parse_and_layout(big, "https://a", 800, 600) && d.blocks().size() == 1001 &&
                d.blocks().back().text.find("Limit Reached") != std::string::npos, "capped at 1000 blocks");

    d.create_start_page(1280, 720);
    TEST_ASSERT(d.is_empty() && d.url() == "about:start" && d.title() == "Prospero Browser - Start", "start page (drawn by the UI)");
    d.create_version_page(1280, 720);
    TEST_ASSERT(oh_has_text(d, "about:start"), "version page links home");
    d.create_help_page(1280, 720);
    TEST_ASSERT(!d.is_empty(), "help page");
    d.create_error_page("https://down.example/", "Connection refused", 503, 1280, 720);
    TEST_ASSERT(oh_has_text(d, "down.example") && oh_has_text(d, "503"), "error page names the address and code");
    d.create_crash_page("https://crash.example/", "out of memory", 1280, 720);
    TEST_ASSERT(oh_has_text(d, "crash.example"), "crash page");
    d.clear();
    TEST_ASSERT(d.is_empty() && d.links().empty(), "cleared");
    TEST_PASS();
}

extern "C" void test_cov_offhost(void)
{
    oh_css();
    oh_html();
    oh_html_entities();
    oh_sink();
    oh_audio_clock();
    oh_navigation();
    oh_history();
    oh_bookmarks_settings();
}
