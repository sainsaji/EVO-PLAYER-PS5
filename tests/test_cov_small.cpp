/*
 * tests/test_cov_small.cpp - small modules with no other home:
 *   browser/evo_page_engine.cpp   the browser page on EVO's engine seam (the
 *                                 seam's C calls are faked here: no engine)
 *   browser/browser/virtual_cursor.cpp   stick / touchpad pointer
 *   ui/src/evo_input.c            pad buttons to actions, held-key repeat
 *   media/src/evo_perf_monitor.c  CPU / GPU / RAM overlay samples
 *   media/src/evo_speaker_cal.c   per-speaker trim and delay, saved profile
 *   src/evo_crash_note.c          the thumbnail crash quarantine file
 *   src/evo_elfldr.c              loopback sockets, the ELF loader send
 */

#include "browser/evo_page_engine.hpp"
#include "browser/browser/virtual_cursor.hpp"
#include "evo_browser_engine.h"
#include "evo_browser_wire.h"
#include "evo_crash_note.h"
#include "evo_data_path.h"
#include "evo_elfldr.h"
#include "evo_input.h"
#include "evo_perf_monitor.h"
#include "evo_speaker_cal.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <arpa/inet.h>
#include <deque>
#include <netinet/in.h>
#include <sys/socket.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

extern "C" {
    extern int g_tests_run;
    extern int g_tests_passed;
    extern int g_tests_failed;
}

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

/* ---- the engine seam, faked ---- */
namespace {
int fb_state = EVO_BROWSER_STARTING;
std::string fb_why;
std::vector<std::string> fb_calls;
std::deque<evo_browser_event_t> fb_events;

void fb_push(int kind, unsigned arg, const char *text)
{
    evo_browser_event_t e;
    std::memset(&e, 0, sizeof e);
    e.kind = kind;
    e.arg = arg;
    std::snprintf(e.text, sizeof e.text, "%s", text ? text : "");
    fb_events.push_back(e);
}

std::string fb_last() { return fb_calls.empty() ? "" : fb_calls.back(); }
}  // namespace

extern "C" {
void evo_browser_open(void) { fb_calls.push_back("open"); }
evo_browser_state_t evo_browser_state(char *why, int why_cap)
{
    if (why && why_cap > 0) std::snprintf(why, (size_t)why_cap, "%s", fb_why.c_str());
    return (evo_browser_state_t)fb_state;
}
void evo_browser_load(const char *url) { fb_calls.push_back(std::string("load ") + url); }
void evo_browser_nav(int op) { fb_calls.push_back("nav " + std::to_string(op)); }
void evo_browser_pointer(int x, int y, int action, int button)
{
    fb_calls.push_back("ptr " + std::to_string(x) + "," + std::to_string(y) + " " + std::to_string(action) + " " +
                       std::to_string(button));
}
void evo_browser_scroll(int x, int y, int dx, int dy)
{
    fb_calls.push_back("scroll " + std::to_string(x) + "," + std::to_string(y) + " " + std::to_string(dx) + "," +
                       std::to_string(dy));
}
void evo_browser_key(unsigned key_code, unsigned modifiers, int pressed, const char *text)
{
    fb_calls.push_back("key " + std::to_string(key_code) + " " + std::to_string(modifiers) + " " +
                       std::to_string(pressed) + " [" + text + "]");
}
void evo_browser_text(const char *utf8) { fb_calls.push_back(std::string("text ") + utf8); }
void evo_browser_resize(int width, int height)
{
    fb_calls.push_back("resize " + std::to_string(width) + "x" + std::to_string(height));
}
void evo_browser_set_visible(int visible) { fb_calls.push_back("visible " + std::to_string(visible)); }
int evo_browser_poll_event(evo_browser_event_t *ev)
{
    if (fb_events.empty()) return 0;
    *ev = fb_events.front();
    fb_events.pop_front();
    return 1;
}
}

using prospero::web::EngineEvent;
using evo::web::EvoPageEngine;

static void sm_page_engine(void)
{
    TEST_START("Browser page: commands, startup, page events");
    fb_calls.clear();
    fb_state = EVO_BROWSER_STARTING;
    EvoPageEngine::install();
    auto page = prospero::web::create_page_engine(800, 600);
    auto *e = static_cast<EvoPageEngine *>(page.get());
    TEST_ASSERT(e && EvoPageEngine::current() == e && fb_last() == "open", "made through the factory, engine opened");

    e->load_uri("https://a.example/");
    TEST_ASSERT(fb_last() == "load https://a.example/" && e->status().loading && e->status().progress == 0.1f &&
                e->status().uri == "https://a.example/", "load");
    e->reload();
    TEST_ASSERT(fb_last() == "nav 3", "reload");
    e->stop_loading();
    TEST_ASSERT(fb_last() == "nav 4", "stop");
    e->go_back();
    TEST_ASSERT(fb_last() == "nav 1", "back");
    e->go_forward();
    TEST_ASSERT(fb_last() == "nav 2", "forward");
    e->set_zoom_level(2.0f);
    e->resize(1024, 768);
    TEST_ASSERT(fb_last() == "nav 2", "not ready: size kept for later");
    e->set_visible(true);
    TEST_ASSERT(fb_last() == "nav 2", "not ready: visibility kept for later");
    e->pointer_motion(5, 6);
    TEST_ASSERT(fb_last() == "ptr 5,6 0 0", "move");
    e->pointer_button(5, 6, 1, true);
    TEST_ASSERT(fb_last() == "ptr 5,6 1 1", "down");
    e->pointer_button(5, 6, 1, false);
    TEST_ASSERT(fb_last() == "ptr 5,6 2 1", "up");
    e->scroll(1, 2, 3, 120);
    TEST_ASSERT(fb_last() == "scroll 1,2 -3,-120", "scroll direction flipped for the host");
    e->key(13, true, 4);
    TEST_ASSERT(fb_last() == "key 13 4 1 []", "key");
    e->insert_text("");
    TEST_ASSERT(fb_last() == "key 13 4 1 []", "empty text not sent");
    e->insert_text("hi");
    TEST_ASSERT(fb_last() == "text hi", "text");

    /* Ready: the size and visibility go out once. */
    fb_state = EVO_BROWSER_READY;
    fb_calls.clear();
    TEST_ASSERT(e->take_events().empty(), "no events");
    TEST_ASSERT(fb_calls.size() == 2 && fb_calls[0] == "resize 1024x768" && fb_calls[1] == "visible 1", "setup sent");
    e->take_events();
    TEST_ASSERT(fb_calls.size() == 2, "only once");
    e->resize(640, 480);
    TEST_ASSERT(fb_last() == "resize 640x480", "resize now goes out");
    e->set_visible(false);
    TEST_ASSERT(fb_last() == "visible 0", "hidden");
    std::string why;
    TEST_ASSERT(e->engine_state(&why) == EVO_BROWSER_READY && e->engine_state(nullptr) == EVO_BROWSER_READY, "state");
    TEST_ASSERT(!e->take_frame([](const void *, uint32_t, uint32_t) {}), "frames do not pass through here");

    fb_push(EVOB_EV_URL, 0, "https://b.example/");
    fb_push(EVOB_EV_TITLE, 0, "Page B");
    fb_push(EVOB_EV_LOAD_STARTED, 0, "");
    fb_push(EVOB_EV_NAV_STATE, 3, "");
    fb_push(EVOB_EV_TEXT_FOCUS, 1, "");
    fb_push(EVOB_EV_CURSOR, 1, "");
    fb_push(EVOB_EV_SCRIPT, 0, "{}");
    auto evs = e->take_events();
    auto st = e->status();
    TEST_ASSERT(evs.empty() && st.uri == "https://b.example/" && st.title == "Page B" && st.loading &&
                st.can_go_back && st.can_go_forward, "page state");
    TEST_ASSERT(e->hand() && e->take_text_focus() && !e->take_text_focus(), "hand cursor, text focus once");
    fb_push(EVOB_EV_LOAD_FINISHED, 0, "");
    fb_push(EVOB_EV_NAV_STATE, 0, "");
    fb_push(EVOB_EV_CURSOR, 0, "");
    e->take_events();
    st = e->status();
    TEST_ASSERT(!st.loading && st.progress == 1.0f && !st.can_go_back && !e->hand(), "finished");

    fb_push(EVOB_EV_LOAD_FAILED, 0, "https://c.example/\nconnection refused");
    fb_push(EVOB_EV_LOAD_FAILED, 0, "https://d.example/");
    fb_push(EVOB_EV_FULLSCREEN, 1, "");
    fb_push(EVOB_EV_FULLSCREEN, 0, "");
    fb_push(EVOB_EV_ENGINE_ERROR, 0, "out of memory");
    fb_push(EVOB_EV_NEW_WINDOW, 0, "https://popup.example/");
    fb_push(EVOB_EV_NEW_WINDOW, 0, "");
    evs = e->take_events();
    TEST_ASSERT(evs.size() == 5, "five events");
    TEST_ASSERT(evs[0].type == EngineEvent::Type::LoadFailed && evs[0].url == "https://c.example/" &&
                evs[0].message == "connection refused", "load failed: url and reason");
    TEST_ASSERT(evs[1].url == "https://d.example/" && evs[1].message.empty(), "no reason");
    TEST_ASSERT(evs[2].type == EngineEvent::Type::FullscreenEntered && evs[3].type == EngineEvent::Type::FullscreenExited,
                "fullscreen");
    TEST_ASSERT(evs[4].type == EngineEvent::Type::ProcessTerminated && evs[4].message == "out of memory", "engine error");
    TEST_ASSERT(fb_last() == "load https://popup.example/", "a new window loads in this page");

    /* The engine fails: one event with the reason. */
    fb_state = EVO_BROWSER_FAILED;
    fb_why = "no loader on :9021";
    evs = e->take_events();
    TEST_ASSERT(evs.size() == 1 && evs[0].type == EngineEvent::Type::ProcessTerminated &&
                evs[0].message == "no loader on :9021" && evs[0].url == "https://popup.example/", "failed");
    TEST_ASSERT(e->take_events().empty(), "reported once");
    TEST_ASSERT(e->engine_state(&why) == EVO_BROWSER_FAILED && why == "no loader on :9021", "why");

    /* A newer page owns the view: the old one goes quiet. */
    fb_state = EVO_BROWSER_READY;
    fb_why = "";
    {
        auto second = prospero::web::create_page_engine(320, 200);
        TEST_ASSERT(EvoPageEngine::current() == second.get(), "newest page is live");
        fb_calls.clear();
        e->load_uri("https://ignored.example/");
        e->reload();
        e->insert_text("x");
        e->set_visible(true);
        e->resize(10, 10);
        e->take_events();
        TEST_ASSERT(fb_calls.empty(), "old page sends nothing");
        auto *s = static_cast<EvoPageEngine *>(second.get());
        fb_push(999, 0, "");                       /* a kind this build does not know: ignored */
        s->take_events();
        TEST_ASSERT(fb_calls.size() == 2 && fb_calls[0] == "resize 320x200", "new page set up");
        fb_calls.clear();
    }
    TEST_ASSERT(fb_last() == "visible 0" && !EvoPageEngine::current(), "the live page hides the view when closed");
    fb_calls.clear();
    page.reset();
    TEST_ASSERT(fb_calls.empty(), "an old page closes quietly");
    prospero::web::page_engine_factory() = nullptr;
    TEST_PASS();
}

static void sm_cursor(void)
{
    TEST_START("Browser cursor: stick, touchpad, click pulse");
    prospero::browser::VirtualCursor c;
    TEST_ASSERT(c.x() == 960.0f && c.y() == 540.0f && c.screen_x() == 960, "centre of 1080p");
    c.set_bounds(0, 0, 100, 100);
    TEST_ASSERT(c.x() == 100.0f && c.y() == 100.0f, "clamped into new bounds");
    c.set_position(-5, 50);
    TEST_ASSERT(c.x() == 0.0f && c.y() == 50.0f, "position clamped");
    c.update_stick(0.05f, 0.0f, 1.0f);
    TEST_ASSERT(!c.is_moving() && c.x() == 0.0f, "inside the dead zone");
    c.update_stick(1.0f, 0.0f, 0.05f);
    TEST_ASSERT(c.is_moving() && std::fabs(c.x() - 45.0f) < 0.01f, "full push: 900 px/s");
    c.update_stick(0.56f, 0.0f, 0.1f);
    TEST_ASSERT(std::fabs(c.x() - (45.0f + 0.25f * 90.0f)) < 0.05f, "half push: a quarter of the speed");
    c.update_stick(1.0f, 0.0f, 10.0f);
    TEST_ASSERT(c.x() == 100.0f, "stops at the edge");
    c.set_speed_multiplier(10.0f);
    TEST_ASSERT(c.speed_multiplier() == 3.0f, "multiplier capped");
    c.set_speed_multiplier(0.0f);
    TEST_ASSERT(c.speed_multiplier() == 0.2f, "multiplier floor");
    c.set_speed_multiplier(2.0f);
    c.set_position(50, 50);
    c.update_touchpad(5, -100);
    TEST_ASSERT(c.x() == 60.0f && c.y() == 0.0f, "touchpad scaled and clamped");
    c.set_button_down(true);
    TEST_ASSERT(c.is_button_down() && c.click_pulse() == 1.0f, "click pulse");
    c.update_animation(0.1f);
    TEST_ASSERT(std::fabs(c.click_pulse() - 0.4f) < 0.001f, "fades");
    c.set_button_down(true);
    TEST_ASSERT(std::fabs(c.click_pulse() - 0.4f) < 0.001f, "held: no new pulse");
    c.update_animation(1.0f);
    c.update_animation(1.0f);
    TEST_ASSERT(c.click_pulse() == 0.0f, "gone");
    c.set_button_down(false);
    c.set_shape(prospero::browser::CursorShape::Text);
    TEST_ASSERT(!c.is_button_down() && c.shape() == prospero::browser::CursorShape::Text, "shape");
    TEST_PASS();
}

static void sm_input(void)
{
    TEST_START("Pad input: press, held repeat, no repeat on X");
    evo_input in;
    evo_input_reset(&in);
    const uint32_t UP = 0x10, CROSS = 0x4000, R3 = 0x4;
    evo_input_update(&in, UP | CROSS, 1000);
    TEST_ASSERT(evo_input_pressed(&in, EVO_ACT_UP) && evo_input_fired(&in, EVO_ACT_UP) &&
                evo_input_pressed(&in, EVO_ACT_CONFIRM) && evo_input_any(&in), "fresh press");
    TEST_ASSERT(evo_input_held(&in, EVO_ACT_UP) && !evo_input_held(&in, EVO_ACT_DOWN), "held");
    evo_input_update(&in, UP | CROSS, 1100);
    TEST_ASSERT(!evo_input_fired(&in, EVO_ACT_UP) && !evo_input_any(&in), "before 220 ms: nothing");
    evo_input_update(&in, UP | CROSS, 1220);
    TEST_ASSERT(evo_input_fired(&in, EVO_ACT_UP) && !evo_input_pressed(&in, EVO_ACT_UP), "first repeat");
    TEST_ASSERT(!evo_input_fired(&in, EVO_ACT_CONFIRM), "X never repeats");
    evo_input_update(&in, UP | CROSS, 1284);
    TEST_ASSERT(!evo_input_fired(&in, EVO_ACT_UP), "65 ms gap");
    evo_input_update(&in, UP | CROSS, 1285);
    TEST_ASSERT(evo_input_fired(&in, EVO_ACT_UP), "second repeat");
    evo_input_update(&in, UP | CROSS, 1800);
    TEST_ASSERT(evo_input_fired(&in, EVO_ACT_UP), "after 750 ms held");
    evo_input_update(&in, UP | CROSS, 1827);
    TEST_ASSERT(!evo_input_fired(&in, EVO_ACT_UP), "28 ms gap");
    evo_input_update(&in, UP | CROSS, 1828);
    TEST_ASSERT(evo_input_fired(&in, EVO_ACT_UP), "fast repeat");
    evo_input_update(&in, R3, 1900);
    TEST_ASSERT(!evo_input_held(&in, EVO_ACT_UP) && evo_input_pressed(&in, EVO_ACT_STICK_R), "release, R3 is 0x4");
    evo_input_update(&in, UP, 1910);
    TEST_ASSERT(evo_input_pressed(&in, EVO_ACT_UP), "pressed again");
    TEST_ASSERT(!evo_input_pressed(&in, (evo_action)-1) && !evo_input_fired(&in, EVO_ACT_COUNT) &&
                !evo_input_held(&in, EVO_ACT_COUNT), "out of range");
    TEST_PASS();
}

static void sm_perf(void)
{
    TEST_START("Perf overlay: two-per-second samples");
    evo_perf_snapshot_t s;
    evo_perf_monitor_reset();
    evo_perf_monitor_get(&s);
    evo_perf_monitor_get(nullptr);
    TEST_ASSERT(s.count == 0, "empty");
    evo_perf_monitor_tick(8.0);                  /* baseline */
    evo_perf_monitor_tick(8.0);
    evo_perf_monitor_get(&s);
    TEST_ASSERT(s.count == 0, "within half a second: no sample");
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    volatile unsigned long spin = 0;
    do { for (int i = 0; i < 100000; i++) spin += (unsigned long)i; clock_gettime(CLOCK_MONOTONIC, &t); }
    while ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000 < 550);
    evo_perf_monitor_tick(8.0);
    evo_perf_monitor_get(&s);
    TEST_ASSERT(s.count == 1 && std::fabs(s.gpu_pct - 48.0f) < 0.1f && s.gpu_peak_pct == s.gpu_pct, "GPU: 8 ms of 16.7");
    TEST_ASSERT(s.cpu_pct > 0.0f && s.ram_total_mb >= 1.0f, "CPU busy, RAM total");
    TEST_ASSERT(std::fabs(s.gpu_hist[EVO_PERF_HIST - 1] - 0.48f) < 0.001f, "history newest last");
    usleep(550 * 1000);
    evo_perf_monitor_tick(0.0);
    evo_perf_monitor_get(&s);
    TEST_ASSERT(s.count == 2 && s.gpu_pct == 0.0f && std::fabs(s.gpu_peak_pct - 48.0f) < 0.1f, "no frames: 0, peak kept");
    evo_perf_monitor_reset();
    TEST_PASS();
}

static void sm_speaker_cal(void)
{
    TEST_START("Speaker calibration: trims, delays, saved profile");
    if (!getenv("EVO_DATA_DIR_OVERRIDE")) {
        setenv("EVO_DATA_DIR_OVERRIDE", "/tmp/evo_test_data", 1);
        evo_data_path_rebind();
    }
    mkdir(evo_data_path(""), 0755);
    std::remove(evo_data_path("speaker_calibration.cfg"));
    evo_speaker_cal_load();
    evo_speaker_cal_t c;
    evo_speaker_cal_get(&c);
    evo_speaker_cal_get(nullptr);
    TEST_ASSERT(!c.enabled && c.gain_db[0] == 0.0f, "no file: off");

    int16_t pcm[8 * 64];
    for (int i = 0; i < 8 * 64; i++) pcm[i] = 1000;
    evo_speaker_cal_process(pcm, 64, 8);
    TEST_ASSERT(pcm[0] == 1000 && pcm[8 * 63 + 7] == 1000, "off: untouched");

    TEST_ASSERT(!evo_speaker_cal_apply(nullptr), "no profile");
    std::memset(&c, 0, sizeof c);
    c.enabled = 7;
    c.gain_db[0] = 20.0f * std::log10(2.0f);     /* x2 */
    c.delay_ms[1] = 1.0f;                         /* 48 samples */
    c.gain_db[2] = NAN;
    c.gain_db[7] = -3.0f;
    c.gain_db[3] = 50.0f;
    c.delay_ms[4] = -5.0f;
    c.delay_ms[5] = 100.0f;
    TEST_ASSERT(evo_speaker_cal_apply(&c), "applied");
    evo_speaker_cal_t g;
    evo_speaker_cal_get(&g);
    TEST_ASSERT(g.enabled == 1 && g.gain_db[2] == 0.0f && g.gain_db[3] == 12.0f && g.delay_ms[4] == 0.0f &&
                g.delay_ms[5] == 30.0f, "clamped: NaN to 0, +/-12 dB, 0..30 ms");

    for (int n = 0; n < 64; n++) {
        for (int ch = 0; ch < 8; ch++) pcm[n * 8 + ch] = (int16_t)(ch == 1 ? n + 1 : 1000);
        if (n == 0) pcm[0] = 30000;
        pcm[n * 8 + 7] = (int16_t)(n - 32);
    }
    evo_speaker_cal_process(pcm, 64, 8);
    TEST_ASSERT(pcm[0] == 32767 && std::abs(pcm[8] - 2000) <= 1, "x2 gain, clipped at full scale");
    TEST_ASSERT(pcm[1] == 0 && pcm[47 * 8 + 1] == 0 && pcm[48 * 8 + 1] == 1 && pcm[63 * 8 + 1] == 16, "1 ms late");
    TEST_ASSERT(pcm[6] == 1000, "untouched channel");
    for (int n = 0; n < 64; ++n) {
        const double target = (n - 32) * std::pow(10.0, -3.0 / 20.0);
        TEST_ASSERT(std::fabs(pcm[n * 8 + 7] - target) <= 0.5, "trim within half an S16 step");
    }
    int16_t two[4] = {5, 5, 5, 5};
    evo_speaker_cal_process(two, 2, 2);
    evo_speaker_cal_process(nullptr, 2, 8);
    TEST_ASSERT(two[0] == 5, "stereo is not calibrated");

    evo_speaker_cal_reset();                      /* delay line emptied */
    for (int i = 0; i < 8 * 64; i++) pcm[i] = 7;
    evo_speaker_cal_process(pcm, 1, 8);
    TEST_ASSERT(pcm[1] == 0, "after a reset the delay starts from silence");

    /* The saved file loads back; a damaged one switches calibration off. */
    std::memset(&c, 0, sizeof c);
    evo_speaker_cal_load();
    evo_speaker_cal_get(&c);
    TEST_ASSERT(c.enabled == 1 && std::fabs(c.delay_ms[1] - 1.0f) < 0.001f && c.gain_db[3] == 12.0f, "reloaded");
    FILE *f = std::fopen(evo_data_path("speaker_calibration.cfg"), "w");
    if (f) { std::fputs("1\n0.0 0.0\nbroken\n", f); std::fclose(f); }
    evo_speaker_cal_load();
    evo_speaker_cal_get(&c);
    TEST_ASSERT(!c.enabled && c.delay_ms[1] == 0.0f, "damaged file: off");
    std::remove(evo_data_path("speaker_calibration.cfg"));
    evo_speaker_cal_load();
    TEST_PASS();
}

static void sm_crash_note(void)
{
    TEST_START("Crash note: quarantine file, stages, clear");
    const char *saved = getenv("EVO_DATA_DIR_OVERRIDE");
    std::string keep = saved ? saved : "";
    setenv("EVO_DATA_DIR_OVERRIDE", "/tmp/evo_cov_crash", 1);
    evo_data_path_rebind();
    mkdir("/tmp/evo_cov_crash", 0755);
    std::remove("/tmp/evo_cov_crash/thumb_quarantine");
    FILE *f = std::fopen("/tmp/evo_cov_crash/thumb_quarantine", "w");
    if (f) {
        std::fputs("decode\t/a.mkv\nprobe\t/b.mkv\n/legacy.mkv\r\nprobe\t\n\ndecode\t/b.mkv\n", f);
        std::fclose(f);
    }
    evo_crash_note_init();
    TEST_ASSERT(evo_crash_note_path() && !std::strcmp(evo_crash_note_path(), "/tmp/evo_cov_crash/thumb_quarantine"), "path");
    evo_crash_note_init();                       /* same root: nothing changes */
    TEST_ASSERT(evo_crash_note_stage(nullptr) == -1 && evo_crash_note_stage("") == -1, "no path");
    TEST_ASSERT(evo_crash_note_stage("/a.mkv") == EVO_CRASH_STAGE_DECODE, "decoder crash");
    TEST_ASSERT(evo_crash_note_stage("/b.mkv") == EVO_CRASH_STAGE_PROBE, "both stages: the strictest");
    TEST_ASSERT(evo_crash_note_stage("/legacy.mkv") == EVO_CRASH_STAGE_DECODE, "a line from before stages");
    TEST_ASSERT(evo_crash_note_stage("/none.mkv") == -1, "not quarantined");

    evo_crash_note_set("/c.mkv", EVO_CRASH_STAGE_PROBE);
    evo_crash_note_commit();
    evo_crash_note_set("", EVO_CRASH_STAGE_DECODE);
    evo_crash_note_commit();                     /* nothing in flight: nothing written */
    evo_crash_note_set(nullptr, EVO_CRASH_STAGE_DECODE);
    std::string longp(700, 'x');
    longp[0] = '/';
    evo_crash_note_set(longp.c_str(), EVO_CRASH_STAGE_DECODE);
    evo_crash_note_commit();
    char buf[4096] = {0};
    f = std::fopen("/tmp/evo_cov_crash/thumb_quarantine", "r");
    size_t n = f ? std::fread(buf, 1, sizeof buf - 1, f) : 0;
    if (f) std::fclose(f);
    buf[n] = 0;
    const char *c = std::strstr(buf, "probe\t/c.mkv\n");
    const char *l = std::strstr(buf, "decode\t/xxx");
    TEST_ASSERT(c && l, "lines appended with their stage");
    TEST_ASSERT(std::strlen(l) == 512, "a long path is cut to fit the line");
    TEST_ASSERT(evo_crash_note_stage("/c.mkv") == -1, "read once per start: new lines count next launch");

    evo_crash_note_clear();
    struct stat st;
    TEST_ASSERT(stat("/tmp/evo_cov_crash/thumb_quarantine", &st) != 0 && evo_crash_note_stage("/a.mkv") == -1, "cleared");
    evo_crash_note_set("/d.mkv", EVO_CRASH_STAGE_DECODE);
    evo_crash_note_commit();

    /* The data root moves (the self-unjail landing): a new file, the cache dropped. */
    setenv("EVO_DATA_DIR_OVERRIDE", "/tmp/evo_cov_crash2", 1);
    evo_data_path_rebind();
    evo_crash_note_init();
    TEST_ASSERT(!std::strcmp(evo_crash_note_path(), "/tmp/evo_cov_crash2/thumb_quarantine") &&
                evo_crash_note_stage("/d.mkv") == -1, "new root");
    evo_crash_note_set("/e.mkv", EVO_CRASH_STAGE_DECODE);
    evo_crash_note_commit();                     /* folder missing: nothing, no crash */
    evo_crash_note_set("", EVO_CRASH_STAGE_DECODE);

    if (keep.empty()) unsetenv("EVO_DATA_DIR_OVERRIDE");
    else setenv("EVO_DATA_DIR_OVERRIDE", keep.c_str(), 1);
    evo_data_path_rebind();
    std::remove("/tmp/evo_cov_crash/thumb_quarantine");
    rmdir("/tmp/evo_cov_crash");
    TEST_PASS();
}

static int sm_listen(int port, int *out_port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<uint16_t>(port));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof a;
    if (bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof a) != 0 || listen(fd, 2) != 0 ||
        getsockname(fd, reinterpret_cast<sockaddr *>(&a), &al) != 0) {
        close(fd);
        return -1;
    }
    if (out_port) *out_port = ntohs(a.sin_port);
    return fd;
}

static void sm_elfldr(void)
{
    TEST_START("ELF loader: loopback sockets and the send");
    int port = 0;
    int l = sm_listen(0, &port);
    TEST_ASSERT(l >= 0, "listener");
    TEST_ASSERT(evo_loopback_port_open(port), "port answers");
    int a0 = accept(l, nullptr, nullptr);
    if (a0 >= 0) close(a0);
    int c = evo_loopback_connect(port, 0);
    int s = accept(l, nullptr, nullptr);
    TEST_ASSERT(c >= 0 && s >= 0, "connected");
    char out[6] = {0};
    TEST_ASSERT(evo_sock_send_all(c, "hello", 5) == 0 && evo_sock_recv_all(s, out, 5) == 0 && !std::strcmp(out, "hello"),
                "round trip");
    close(c);
    TEST_ASSERT(evo_sock_recv_all(s, out, 5) == -1, "peer closed");
    TEST_ASSERT(evo_sock_send_all(-1, "x", 1) == -1, "bad socket");
    close(s);
    close(l);
    TEST_ASSERT(!evo_loopback_port_open(port) && evo_loopback_connect(port, 50) == -1, "closed port");

    int ld = sm_listen(EVO_ELFLDR_PORT, nullptr);
    if (ld >= 0) {
        unsigned char elf[4] = {0x7f, 'E', 'L', 'F'};
        TEST_ASSERT(evo_elfldr_send(elf, sizeof elf, 500) == 0, "sent to the loader port");
        int k = accept(ld, nullptr, nullptr);
        unsigned char got[4] = {0};
        TEST_ASSERT(k >= 0 && evo_sock_recv_all(k, got, 4) == 0 && !std::memcmp(got, elf, 4), "loader got the ELF");
        close(k);
        close(ld);
        TEST_ASSERT(evo_elfldr_send(elf, sizeof elf, 100) == -1, "no loader: refused");
    }
    TEST_PASS();
}

extern "C" void test_cov_small(void)
{
    printf("\n[small modules]\n");
    sm_page_engine();
    sm_cursor();
    sm_input();
    sm_perf();
    sm_speaker_cal();
    sm_crash_note();
    sm_elfldr();
}
