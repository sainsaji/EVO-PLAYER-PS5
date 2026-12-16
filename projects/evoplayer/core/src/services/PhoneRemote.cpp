/*
 * PhoneRemote.cpp - the phone as a remote (#238). See evo_phone_remote.h.
 *
 * The log server's thread only queues text commands here; everything that
 * touches the player or the UI runs on the main thread in
 * evo_phone_remote_poll(), the same thread the pad drives it from. Keys become
 * one-frame button presses, exactly like the dev remote's `key`, so menus
 * react as to a real tap.
 *
 * The same endpoints drive release builds from tools/evo-remote.sh (no USB dev
 * remote there): the UI snapshot is the dev remote's evo_ui.json document, the
 * parked flag is the one its evo_status carries.
 */
#include "evo_phone_remote.h"
#include "evo_usb_remote.h"   /* evo_player_position_s, evo_stop_media_playback, evo_open_*_path, soft close */
#include "evo_boot_log.h"
#include "evo_keyboard.h"
#include "evo_playback.h"
#include "evo_rmlui_devstate.h"
#include "evo/Application.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>

extern int screen;   /* Bridge.cpp: the current ScreenId as an int */

/* Bridge.cpp, every build (the header declares them for dev builds only). */
extern "C" void evo_remote_goto_screen(int screen_id);
extern "C" void evo_remote_open_provider(const char *id);
extern "C" void evo_remote_open_image(const char *path);
extern "C" void evo_remote_open_text(const char *path);

namespace
{

std::mutex g_mx;
constexpr int kQueue = 16;
constexpr size_t kMaxCmd = 511;
std::string g_queue[kQueue];
int g_count = 0;
unsigned int g_buttons = 0;       /* main thread only */
unsigned int g_hold_buttons = 0;  /* main thread only */
long long g_hold_until_ms = 0;    /* main thread only */

struct Snapshot
{
    int active = 0, paused = 0, music = 0;
    double pos = 0.0, dur = 0.0;
    std::string title;
};
Snapshot g_snap;             /* guarded by g_mx */

/* UI snapshot (evo_rmlui_dev_ui_json): built on the main thread only while a
 * client asked within kUiWantMs, at most every kUiEveryMs. */
constexpr long long kUiWantMs = 5000;
constexpr long long kUiEveryMs = 100;
std::atomic<long long> g_ui_wanted_ms{-1000000};
std::string g_ui_json;       /* guarded by g_mx */
unsigned g_ui_seq = 0;       /* guarded by g_mx */
long long g_ui_t_ms = 0;     /* guarded by g_mx */

std::atomic<int> g_parked{0};
std::string g_shot;          /* guarded by g_mx */

long long now_ms()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

/* Pad masks, as in evo_usb_remote.c (kept as literals: that file is C). */
const struct { const char *name; unsigned int mask; } kKeys[] = {
    {"up", 0x0010}, {"right", 0x0020}, {"down", 0x0040}, {"left", 0x0080},
    {"l2", 0x0100}, {"r2", 0x0200}, {"l1", 0x0400}, {"r1", 0x0800},
    {"triangle", 0x1000}, {"circle", 0x2000}, {"cross", 0x4000}, {"square", 0x8000},
    {"options", 0x0008}, {"l3", 0x0002}, {"r3", 0x0004},
    {"touchpad", 0x00100000}, {"touchpad_left", 0x00200000}, {"touchpad_right", 0x00400000},
    /* aliases, as the dev remote takes them */
    {"x", 0x4000}, {"o", 0x2000}, {"t", 0x1000}, {"sq", 0x8000},
    {"pad_left", 0x00200000}, {"pad_right", 0x00400000},
    {"shot", 0x0002},   /* l3: the frame loop's screenshot */
};

unsigned int key_mask(const char *name)
{
    for (const auto &k : kKeys)
        if (std::strcmp(name, k.name) == 0)
            return k.mask;
    return 0;
}

bool starts(const char *c, const char *prefix)
{
    return std::strncmp(c, prefix, std::strlen(prefix)) == 0;
}

/* The commands that take an argument: "<word> <arg>", the arg non-empty. */
const char *const kArgCmds[] = {
    "seek ", "chapter ", "play ", "playshare ", "screen ", "provider ",
    "image ", "text ", "type ",
};

bool known(const char *c)
{
    if (starts(c, "key "))
        return key_mask(c + 4) != 0;
    if (starts(c, "hold "))
    {
        char name[32] = {0};
        int ms = 0;
        return std::sscanf(c + 5, "%31s %d", name, &ms) == 2 && ms > 0 && ms <= 10000 && key_mask(name) != 0;
    }
    for (const char *p : kArgCmds)
        if (starts(c, p))
            return c[std::strlen(p)] != '\0';
    return std::strcmp(c, "pause") == 0 || std::strcmp(c, "stop") == 0 || std::strcmp(c, "quit") == 0 ||
           std::strcmp(c, "exit") == 0 || std::strcmp(c, "kbdone") == 0 || std::strcmp(c, "kbclose") == 0;
}

void run(const std::string &cmd)
{
    const char *c = cmd.c_str();
    auto &app = evo::Application::getInstance();
    if (starts(c, "key "))
    {
        g_buttons |= key_mask(c + 4);
        return;
    }
    if (starts(c, "hold "))
    {
        char name[32] = {0};
        int ms = 0;
        if (std::sscanf(c + 5, "%31s %d", name, &ms) == 2)
        {
            g_hold_buttons = key_mask(name);
            g_hold_until_ms = now_ms() + ms;
        }
        return;
    }
    /* Not a pad command: say so in the log (paths and typed text left out). */
    {
        const char *sp = std::strchr(c, ' ');
        evo_log("phone remote: %.*s", sp ? static_cast<int>(sp - c) : static_cast<int>(std::strlen(c)), c);
    }
    if (std::strcmp(c, "quit") == 0)
    {
        app.requestSoftClose();
        return;
    }
    if (std::strcmp(c, "exit") == 0)
    {
        app.requestCloseAndExit();
        return;
    }
    if (starts(c, "play "))
    {
        evo_open_media_path(c + 5);
        return;
    }
    if (starts(c, "playshare "))
    {
        evo_open_share_path(c + 10);
        return;
    }
    if (starts(c, "screen "))
    {
        evo_remote_goto_screen(std::atoi(c + 7));
        return;
    }
    if (starts(c, "provider "))
    {
        evo_remote_open_provider(c + 9);
        return;
    }
    if (starts(c, "image "))
    {
        evo_remote_open_image(c + 6);
        return;
    }
    if (starts(c, "text "))
    {
        evo_remote_open_text(c + 5);
        return;
    }
    if (starts(c, "type "))
    {
        if (!evo_keyboard_queue_text(c + 5))
            evo_log("phone remote: type - no virtual keyboard open");
        return;
    }
    if (std::strcmp(c, "kbdone") == 0)
    {
        if (!evo_keyboard_queue_submit())
            evo_log("phone remote: kbdone - no virtual keyboard open");
        return;
    }
    if (std::strcmp(c, "kbclose") == 0)
    {
        if (evo_keyboard_is_open())
            evo_keyboard_close();
        return;
    }
    auto *pc = app.getPlaybackController();
    if (!pc || !pc->isActive())
        return;  /* the player commands need something playing */
    if (std::strcmp(c, "pause") == 0)
        pc->togglePause();
    else if (std::strcmp(c, "stop") == 0)
        evo_stop_media_playback();
    else if (starts(c, "chapter "))
        pc->jumpChapter(std::atoi(c + 8) < 0 ? -1 : 1);
    else if (starts(c, "seek "))
    {
        const char *a = c + 5;
        double t = (a[0] == '+' || a[0] == '-') ? evo_player_position_s() + std::atof(a) : std::atof(a);
        const double dur = pc->getDurationSeconds();
        if (t < 0.0)
            t = 0.0;
        if (dur > 1.0 && t > dur - 1.0)
            t = dur - 1.0;
        pc->seekTo(t);
    }
}

void json_str(std::string &out, const std::string &s)
{
    out += '"';
    for (unsigned char ch : s)
    {
        if (ch == '"' || ch == '\\')
        {
            out += '\\';
            out += static_cast<char>(ch);
        }
        else if (ch < 0x20)
            out += ' ';
        else
            out += static_cast<char>(ch);
    }
    out += '"';
}

size_t copy_out(const std::string &j, char *out, size_t cap)
{
    const size_t n = j.size() < cap - 1 ? j.size() : cap - 1;
    std::memcpy(out, j.data(), n);
    out[n] = '\0';
    return n;
}

void sample_ui(long long now)
{
    static long long last = 0;
    if (now - g_ui_wanted_ms.load() > kUiWantMs || now - last < kUiEveryMs)
        return;
    last = now;
    const char *json = evo_rmlui_dev_ui_json(screen, evo_pb_is_paused());
    if (!json)
        return;
    std::lock_guard<std::mutex> lock(g_mx);
    if (g_ui_json == json)
        return;
    g_ui_json = json;
    ++g_ui_seq;
    g_ui_t_ms = now;
}

} // namespace

extern "C" int evo_phone_remote_post(const char *cmd)
{
    if (!cmd)
        return -1;
    std::string c(cmd);
    while (!c.empty() && (c.back() == '\n' || c.back() == '\r' || c.back() == ' '))
        c.pop_back();
    if (c.empty() || c.size() > kMaxCmd || !known(c.c_str()))
        return -1;
    std::lock_guard<std::mutex> lock(g_mx);
    if (g_count >= kQueue)
        return -1;
    g_queue[g_count++] = c;
    return 0;
}

extern "C" void evo_phone_remote_poll(void)
{
    std::string todo[kQueue];
    int n = 0;
    {
        std::lock_guard<std::mutex> lock(g_mx);
        for (int i = 0; i < g_count; ++i)
            todo[n++] = std::move(g_queue[i]);
        g_count = 0;
    }
    for (int i = 0; i < n; ++i)
        run(todo[i]);

    Snapshot s;
    if (auto *pc = evo::Application::getInstance().getPlaybackController())
    {
        s.active = pc->isActive() ? 1 : 0;
        if (s.active)
        {
            s.paused = pc->isPaused() ? 1 : 0;
            s.music = pc->isMusicMode() ? 1 : 0;
            s.pos = evo_player_position_s();
            s.dur = pc->getDurationSeconds();
            s.title = pc->getDisplayTitle();
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_mx);
        g_snap = std::move(s);
    }
    sample_ui(now_ms());
}

extern "C" unsigned int evo_phone_remote_take_buttons(void)
{
    unsigned int m = g_buttons;
    g_buttons = 0;
    if (g_hold_buttons)
    {
        if (now_ms() < g_hold_until_ms)
            m |= g_hold_buttons;
        else
            g_hold_buttons = 0;
    }
    return m;
}

extern "C" size_t evo_phone_remote_state_json(char *out, size_t cap)
{
    if (!out || cap == 0)
        return 0;
    Snapshot s;
    {
        std::lock_guard<std::mutex> lock(g_mx);
        s = g_snap;
    }
    std::string j = "{\"active\":" + std::to_string(s.active) + ",\"paused\":" + std::to_string(s.paused) +
                    ",\"music\":" + std::to_string(s.music);
    char num[64];
    std::snprintf(num, sizeof num, ",\"pos\":%.1f,\"dur\":%.1f,\"title\":", s.pos, s.dur);
    j += num;
    json_str(j, s.title);
    j += "}";
    return copy_out(j, out, cap);
}

extern "C" size_t evo_phone_remote_ui_json(char *out, size_t cap)
{
    if (!out || cap == 0)
        return 0;
    g_ui_wanted_ms.store(now_ms());
    std::string j;
    {
        std::lock_guard<std::mutex> lock(g_mx);
        j = "{\"seq\":" + std::to_string(g_ui_seq) + ",\"t_ms\":" + std::to_string(g_ui_t_ms) + ",\"ui\":";
        j += g_ui_json.empty() ? std::string("null") : g_ui_json;
        j += "}";
    }
    return copy_out(j, out, cap);
}

extern "C" void evo_phone_remote_mark_parked(void)
{
    g_parked.store(1);
}

extern "C" int evo_phone_remote_is_parked(void)
{
    return g_parked.load();
}

extern "C" void evo_phone_remote_note_shot(const char *path)
{
    if (!path)
        return;
    std::lock_guard<std::mutex> lock(g_mx);
    g_shot = path;
}

extern "C" int evo_phone_remote_last_shot(char *out, size_t cap)
{
    if (!out || cap == 0)
        return 0;
    std::lock_guard<std::mutex> lock(g_mx);
    if (g_shot.empty() || g_shot.size() >= cap)
        return 0;
    copy_out(g_shot, out, cap);
    return 1;
}
