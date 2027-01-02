#include "evo/screens/PluginOptionsScreen.hpp"
#include "evo/Application.hpp"
#include "evo_rmlui_bridge.h"
#include "evo_feedback.h"
#include "evo_toast.h"
#include "evo_keyboard.h"
#include "evo_plugin.h"
#include "evo_boot_log.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

extern "C" {
#include "cJSON.h"
}

namespace evo {

namespace {

struct Opt {
    std::string key, label, value, kind, detail;   /* kind: text | secret | toggle | action */
    bool on = false;
};

std::string g_plugin, g_name;
std::vector<Opt> g_opts;
unsigned g_gen = 0;
bool g_pending = false, g_noOptions = false;

std::string str(const cJSON* o, const char* k)
{
    const cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (cJSON_IsString(v) && v->valuestring) return v->valuestring;
    if (cJSON_IsNumber(v)) {
        char b[32];
        std::snprintf(b, sizeof b, "%.15g", v->valuedouble);
        return b;
    }
    return "";
}

void on_options(int ok, const char* json, const char* err, void* user)
{
    const unsigned gen = static_cast<unsigned>(reinterpret_cast<uintptr_t>(user));
    if (gen != g_gen) return;
    g_pending = false;
    g_opts.clear();
    if (!ok) {
        g_noOptions = true;
        if (err && std::strncmp(err, "no function", 11) != 0)
            evo_boot_log("plugin options: %s: %s", g_plugin.c_str(), err);
        return;
    }
    cJSON* root = cJSON_Parse(json ? json : "");
    const cJSON* it;
    if (cJSON_IsArray(root)) {
        cJSON_ArrayForEach(it, root) {
            if (!cJSON_IsObject(it)) continue;
            Opt o;
            o.key = str(it, "key");
            o.label = str(it, "label");
            if (o.key.empty() || o.label.empty()) continue;
            o.kind = str(it, "kind");
            if (o.kind != "secret" && o.kind != "toggle" && o.kind != "action") o.kind = "text";
            o.detail = str(it, "detail");
            const cJSON* v = cJSON_GetObjectItemCaseSensitive(it, "value");
            o.on = cJSON_IsTrue(v);
            o.value = cJSON_IsBool(v) ? "" : str(it, "value");
            g_opts.push_back(o);
            if (g_opts.size() >= 32) break;
        }
    }
    cJSON_Delete(root);
    g_noOptions = g_opts.empty();
}

void ask()
{
    ++g_gen;
    g_pending = true;
    if (evo_plugins_call(g_plugin.c_str(), "options", nullptr, on_options,
                         reinterpret_cast<void*>(static_cast<uintptr_t>(g_gen))) != 0) {
        g_pending = false;
        g_noOptions = true;
    }
}

void on_set(int ok, const char* json, const char* err, void*)
{
    if (!ok) {
        toast(g_name.c_str(), err && *err ? err : "Could not change it");
    } else if (json && json[0] == '"') {
        /* a string result is a message for the user */
        cJSON* s = cJSON_Parse(json);
        if (cJSON_IsString(s) && s->valuestring && *s->valuestring) toast(g_name.c_str(), s->valuestring);
        cJSON_Delete(s);
    }
    ask();   /* the values may have changed */
}

/* set_option(key, value) with value a JSON string or boolean */
void set(const std::string& key, cJSON* value)
{
    cJSON* a = cJSON_CreateArray();
    cJSON_AddItemToArray(a, cJSON_CreateString(key.c_str()));
    cJSON_AddItemToArray(a, value);
    char* args = cJSON_PrintUnformatted(a);
    cJSON_Delete(a);
    if (args && evo_plugins_call(g_plugin.c_str(), "set_option", args, on_set, nullptr) != 0)
        toast(g_name.c_str(), "The plugin is not running");
    std::free(args);
}

struct KbCtx { std::string plugin, key; };

void on_text(const char* text, void* user)
{
    auto* c = static_cast<KbCtx*>(user);
    if (text && c->plugin == g_plugin) set(c->key, cJSON_CreateString(text));
    delete c;
}

struct RowText { std::string title, detail, badge; };
std::vector<RowText> g_rowText;

}  // namespace

void openPluginOptions(const char* pluginId, const char* pluginName)
{
    g_plugin = pluginId ? pluginId : "";
    g_name = pluginName ? pluginName : g_plugin;
}

PluginOptionsScreen::PluginOptionsScreen()
    : StatefulScreen("PluginOptionsScreen") {
}

void PluginOptionsScreen::onEnter() {
    StatefulScreen::onEnter();
    m_selectedIndex = 0;
    m_scrollOffset = 0;
    g_opts.clear();
    g_noOptions = false;
    ask();
}

void PluginOptionsScreen::navigate(int delta, int total) {
    if (total == 0) return;
    const int next = m_selectedIndex + delta;
    if (next < 0)      { m_selectedIndex = 0;         evo_feedback(EVO_FB_BOUNDARY); return; }
    if (next >= total) { m_selectedIndex = total - 1; evo_feedback(EVO_FB_BOUNDARY); return; }
    m_selectedIndex = next;
    if (m_selectedIndex >= m_scrollOffset + EVO_RMLUI_LIST_ROWS)
        m_scrollOffset = m_selectedIndex - EVO_RMLUI_LIST_ROWS + 1;
    else if (m_selectedIndex < m_scrollOffset)
        m_scrollOffset = m_selectedIndex;
    evo_feedback(EVO_FB_MOVE);
}

bool PluginOptionsScreen::handleInput(uint32_t pressed, uint32_t held, uint32_t released) {
    (void)held;
    (void)released;
    const int total = static_cast<int>(g_opts.size());
    if (pressed & PadButtons::Up)   { navigate(-1, total); return true; }
    if (pressed & PadButtons::Down) { navigate(1, total);  return true; }
    if (pressed & (PadButtons::Circle | PadButtons::Square)) {
        evo_feedback(EVO_FB_CANCEL);
        ++g_gen;
        if (auto sm = Application::getInstance().getScreenManager())
            if (!sm->navigateBack()) sm->navigateTo(ScreenId::SettingsPlugins);
        return true;
    }
    if ((pressed & PadButtons::Cross) && m_selectedIndex >= 0 && m_selectedIndex < total) {
        const Opt o = g_opts[m_selectedIndex];
        evo_feedback(EVO_FB_CONFIRM);
        if (o.kind == "toggle") {
            set(o.key, cJSON_CreateBool(!o.on));
        } else if (o.kind == "action") {
            set(o.key, cJSON_CreateBool(1));
        } else {
            auto* c = new KbCtx{g_plugin, o.key};
            const std::string title = g_name + " - " + o.label;
            /* a secret is never shown again: the field starts empty */
            evo_keyboard_open(title.c_str(), o.kind == "secret" ? "" : o.value.c_str(), 1000, on_text, c);
        }
        return true;
    }
    return false;
}

void PluginOptionsScreen::render(uint32_t* framebuffer, int width, int height) {
    evo_rmlui_list_params_t params;
    std::memset(&params, 0, sizeof(params));
    static char title[96];
    std::snprintf(title, sizeof title, "%s", g_name.c_str());
    params.title = title;
    params.subtitle = "PLUGIN OPTIONS";
    params.section = -1;
    params.rail_focused = 0;

    const int total = static_cast<int>(g_opts.size());
    if (m_selectedIndex >= total) m_selectedIndex = std::max(0, total - 1);
    params.total_count = total;
    params.cursor_index = total ? m_selectedIndex : -1;

    if (total == 0) {
        params.is_empty = 1;
        params.empty_title = g_pending ? "Asking the plugin..." : "No options";
        params.empty_hint = g_pending ? "" : "This plugin has nothing to set up.";
        params.empty_icon = "../icons/icon_wand_sparkles.png";
    } else {
        const int rows = std::min(EVO_RMLUI_LIST_ROWS, std::max(0, total - m_scrollOffset));
        g_rowText.assign(static_cast<size_t>(rows), RowText{});
        params.row_count = rows;
        for (int i = 0; i < rows; ++i) {
            const int idx = m_scrollOffset + i;
            const Opt& o = g_opts[idx];
            RowText& t = g_rowText[i];
            t.title = o.label;
            if (o.kind == "secret") t.detail = o.value.empty() ? "Not set" : "Set (hidden)";
            else if (o.kind == "text") t.detail = o.value.empty() ? "Not set" : o.value;
            if (!o.detail.empty()) t.detail = t.detail.empty() ? o.detail : t.detail + "  -  " + o.detail;
            if (o.kind == "toggle") t.badge = o.on ? "ON" : "OFF";
            params.rows[i].title = t.title.c_str();
            params.rows[i].detail = t.detail.c_str();
            params.rows[i].badge = t.badge.c_str();
            params.rows[i].icon_path = "../icons/icon_wand_sparkles.png";
            params.rows[i].progress = -1;
            params.rows[i].has_chevron = o.kind == "text" || o.kind == "secret";
            params.rows[i].is_focused = (idx == m_selectedIndex);
        }
    }
    params.hint_count = 2;
    params.hints[0].glyph_path = "../icons/btn_cross.png";
    params.hints[0].label = "CHANGE";
    params.hints[1].glyph_path = "../icons/btn_circle.png";
    params.hints[1].label = "BACK";
    evo_rmlui_update_list(&params);
    evo_rmlui_render_list(framebuffer, width, height);
}

} // namespace evo
