#include "evo/screens/PlayerMenuScreen.hpp"
#include "evo/Application.hpp"
#include "evo_rmlui_bridge.h"
#include "evo_feedback.h"
#include "evo_plugin.h"
#include "evo_boot_log.h"
#include "evo_toast.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace evo {

namespace {

struct Row {
    std::string plugin;      /* plugin id */
    std::string action;      /* the plugin's action id */
    std::string label;
    std::string detail;
    std::string icon;        /* the plugin's icon.png, "" = the generic one */
    int audio = 0;           /* #402: 1 an audio preset, 2 "effects off" */
    evo_plugin_audio_preset_t preset{};
};

/* File scope: the answers come back in evo_plugins_poll() through C
 * callbacks, and the generation drops answers for an earlier opening. */
std::vector<Row> g_rows;
unsigned g_gen = 0;
int g_pending = 0;
bool g_offRow = false;      /* #402: the "effects off" row is in */

struct AskCtx {
    unsigned gen;
    std::string plugin, name, icon;
};

void on_actions(int ok, const char* json, const char* err, void* user)
{
    auto* c = static_cast<AskCtx*>(user);
    if (c->gen == g_gen) {
        --g_pending;
        if (ok) {
            evo_plugin_action_t a[16];
            const int n = evo_plugin_actions_parse(json, a, 16);
            for (int i = 0; i < n; ++i)
                g_rows.push_back({c->plugin, a[i].id, a[i].label, a[i].detail[0] ? a[i].detail : c->name, c->icon});
        } else if (err && std::strncmp(err, "no function", 11) != 0) {
            evo_boot_log("player menu: %s actions failed: %s", c->plugin.c_str(), err);
        }
    }
    delete c;
}

/* #402: an audio plugin's presets: one row each, then one "off" row. */
void on_presets(int ok, const char* json, const char* err, void* user)
{
    auto* c = static_cast<AskCtx*>(user);
    if (c->gen == g_gen) {
        --g_pending;
        if (ok) {
            evo_plugin_audio_preset_t p[16];
            const int n = evo_plugin_audio_parse(json, p, 16);
            for (int i = 0; i < n; ++i) {
                Row r{c->plugin, p[i].id, p[i].label, p[i].detail[0] ? p[i].detail : c->name, c->icon};
                r.audio = 1;
                r.preset = p[i];
                g_rows.push_back(r);
            }
            if (n > 0 && !g_offRow) {
                g_offRow = true;
                Row off{"", "", "Audio effects off", "EVO's own sound, untouched", ""};
                off.audio = 2;
                g_rows.push_back(off);
            }
        } else if (err && std::strncmp(err, "no function", 11) != 0) {
            evo_boot_log("player menu: %s presets failed: %s", c->plugin.c_str(), err);
        }
    }
    delete c;
}

void on_action_done(int ok, const char* json, const char* err, void* user)
{
    auto* id = static_cast<std::string*>(user);
    if (ok) applyPluginCommands(json, id->c_str());
    else evo_boot_log("player menu: %s action failed: %s", id->c_str(), err ? err : "");
    delete id;
}

/* [media] or [] when nothing plays (the menu is reachable only from the player). */
std::string media_args(const char* prefix)
{
    char* m = evo_plugin_media_json_now();
    std::string a = "[";
    a += prefix;
    a += m ? m : "{}";
    a += "]";
    std::free(m);
    return a;
}

}  // namespace

PlayerMenuScreen::PlayerMenuScreen()
    : StatefulScreen("PlayerMenuScreen") {
}

void PlayerMenuScreen::onEnter() {
    StatefulScreen::onEnter();
    ++g_gen;
    g_rows.clear();
    g_pending = 0;
    g_offRow = false;
    m_selectedIndex = 0;
    m_scrollOffset = 0;

    char ids[8][EVO_PLUGIN_ID_MAX], names[8][64];
    const int n = evo_plugins_list_kind("playback", ids, names, 8);
    const std::string args = media_args("");
    for (int i = 0; i < n; ++i) {
        std::string icon;
        evo_plugin_info_t info;
        for (int k = 0; k < evo_plugins_count(); ++k)
            if (evo_plugins_info(k, &info) == 0 && std::strcmp(info.id, ids[i]) == 0) icon = info.icon_path;
        auto* c = new AskCtx{g_gen, ids[i], names[i], icon};
        if (evo_plugins_call(ids[i], "actions", args.c_str(), on_actions, c) == 0) ++g_pending;
        else delete c;
    }
    /* #402: audio presets */
    const int na = evo_plugins_list_kind("audio", ids, names, 8);
    for (int i = 0; i < na; ++i) {
        std::string icon;
        evo_plugin_info_t info;
        for (int k = 0; k < evo_plugins_count(); ++k)
            if (evo_plugins_info(k, &info) == 0 && std::strcmp(info.id, ids[i]) == 0) icon = info.icon_path;
        auto* c = new AskCtx{g_gen, ids[i], names[i], icon};
        if (evo_plugins_call(ids[i], "presets", args.c_str(), on_presets, c) == 0) ++g_pending;
        else delete c;
    }
}

void PlayerMenuScreen::navigate(int delta) {
    const int n = static_cast<int>(g_rows.size());
    if (n == 0) return;
    const int next = m_selectedIndex + delta;
    if (next < 0)  { m_selectedIndex = 0;     evo_feedback(EVO_FB_BOUNDARY); return; }
    if (next >= n) { m_selectedIndex = n - 1; evo_feedback(EVO_FB_BOUNDARY); return; }
    m_selectedIndex = next;
    if (m_selectedIndex >= m_scrollOffset + EVO_RMLUI_LIST_ROWS)
        m_scrollOffset = m_selectedIndex - EVO_RMLUI_LIST_ROWS + 1;
    else if (m_selectedIndex < m_scrollOffset)
        m_scrollOffset = m_selectedIndex;
    evo_feedback(EVO_FB_MOVE);
}

void PlayerMenuScreen::leave() {
    ++g_gen;   /* late answers no longer belong to an open menu */
    if (auto sm = Application::getInstance().getScreenManager()) {
        if (!sm->navigateBack())
            sm->navigateTo(ScreenId::Player);
    }
}

bool PlayerMenuScreen::handleInput(uint32_t pressed, uint32_t held, uint32_t released) {
    (void)held;
    (void)released;
    if (pressed & PadButtons::Up)   { navigate(-1); return true; }
    if (pressed & PadButtons::Down) { navigate(1);  return true; }
    if (pressed & PadButtons::Cross) {
        if (m_selectedIndex >= 0 && m_selectedIndex < static_cast<int>(g_rows.size())) {
            evo_feedback(EVO_FB_CONFIRM);
            const Row& r = g_rows[m_selectedIndex];
            if (r.audio) {
                /* #402: EVO applies the preset itself; the plugin is not called */
                if (r.audio == 1) evo_plugin_audio_choose(r.plugin.c_str(), &r.preset);
                else evo_plugin_audio_choose(nullptr, nullptr);
                toast("AUDIO", r.audio == 1 ? r.label.c_str() : "Effects off");
                leave();
                return true;
            }
            /* [action_id, media]: the id is the plugin's own string, escaped as JSON */
            std::string q = "\"";
            for (char ch : r.action) {
                if (ch == '"' || ch == '\\') q += '\\';
                if (static_cast<unsigned char>(ch) >= 0x20) q += ch;
            }
            q += "\",";
            const std::string args = media_args(q.c_str());
            auto* who = new std::string(r.plugin);
            if (evo_plugins_call(r.plugin.c_str(), "action", args.c_str(), on_action_done, who) != 0)
                delete who;
            evo_boot_log("player menu: %s -> %s", r.plugin.c_str(), r.action.c_str());
        }
        leave();
        return true;
    }
    if (pressed & (PadButtons::Circle | PadButtons::Options)) {
        evo_feedback(EVO_FB_CANCEL);
        leave();
        return true;
    }
    return false;
}

void PlayerMenuScreen::render(uint32_t* framebuffer, int width, int height) {
    evo_rmlui_list_params_t params;
    std::memset(&params, 0, sizeof(params));
    params.title = "PLAYER MENU";
    params.subtitle = "From your plugins";
    params.section = -1;
    params.rail_focused = 0;

    const int total = static_cast<int>(g_rows.size());
    if (m_selectedIndex >= total) m_selectedIndex = std::max(0, total - 1);
    char curPlugin[EVO_PLUGIN_ID_MAX], curPreset[64];
    const bool effectsOn = evo_plugin_audio_current(curPlugin, sizeof curPlugin, curPreset, sizeof curPreset);
    params.total_count = total;
    params.cursor_index = total ? m_selectedIndex : -1;

    if (total == 0) {
        params.is_empty = 1;
        params.empty_title = g_pending > 0 ? "Asking your plugins..." : "Nothing here yet";
        params.empty_hint = g_pending > 0 ? "" : "Playback and audio plugins add rows here, e.g. a sleep timer or night mode. See Settings > Plugins.";
        params.empty_icon = "../icons/icon_folder.png";
    } else {
        const int rowsToDisplay = std::min(EVO_RMLUI_LIST_ROWS, std::max(0, total - m_scrollOffset));
        params.row_count = rowsToDisplay;
        for (int i = 0; i < rowsToDisplay; ++i) {
            const int idx = m_scrollOffset + i;
            params.rows[i].title = g_rows[idx].label.c_str();
            params.rows[i].detail = g_rows[idx].detail.c_str();
            const Row& rw = g_rows[idx];
            const bool on = (rw.audio == 1 && effectsOn && rw.plugin == curPlugin && rw.action == curPreset) ||
                            (rw.audio == 2 && !effectsOn);
            params.rows[i].badge = on ? "ON" : "";
            params.rows[i].icon_path = g_rows[idx].icon.empty() ? (rw.audio ? "../icons/icon_volume.png" : "../icons/icon_wand_sparkles.png")
                                                                : g_rows[idx].icon.c_str();
            params.rows[i].progress = -1;
            params.rows[i].has_chevron = 0;
            params.rows[i].is_focused = (idx == m_selectedIndex);
        }
    }

    params.hint_count = 2;
    params.hints[0].glyph_path = "../icons/btn_cross.png";
    params.hints[0].label = "SELECT";
    params.hints[1].glyph_path = "../icons/btn_circle.png";
    params.hints[1].label = "BACK";

    evo_rmlui_update_list(&params);
    evo_rmlui_render_list(framebuffer, width, height);
}

} // namespace evo
