#include "evo/screens/PluginMarketScreen.hpp"
#include "evo/Application.hpp"
#include "evo_rmlui_bridge.h"
#include "evo_feedback.h"
#include "evo_toast.h"
#include "evo_plugin.h"
#include "evo_plugin_market.h"
#include "evo_net.h"
#include "evo_boot_log.h"

#include <pthread.h>
#include <sys/stat.h>
#include <sys/time.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace evo {

namespace {

uint64_t nowMs()
{
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return static_cast<uint64_t>(tv.tv_sec) * 1000ull + static_cast<uint64_t>(tv.tv_usec) / 1000ull;
}

enum CatState { CatIdle = 0, CatLoading, CatReady, CatOffline, CatFailed };

/* Everything the workers touch, under g_mu. */
pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
std::vector<evo_market_entry_t> g_entries;
std::vector<char> g_iconReady;        /* parallel to g_entries */
int g_catState = CatIdle;
std::string g_catHost;                /* where the catalog came from, for the subtitle */
std::string g_jobId;                  /* the plugin being installed / removed, "" = none */
bool g_jobDone = false, g_jobOk = false, g_jobRemove = false;
std::string g_jobMsg, g_jobName, g_jobVersion;
int g_updates = 0;                    /* installed plugins the catalog has newer versions of */
int countUpdates(const std::vector<evo_market_entry_t>& list);

std::string root() { return evo_plugins_root(); }
std::string catDir() { return root() + "/.catalog"; }
std::string iconPath(const char* id) { return catDir() + "/" + id + ".png"; }

bool fileExists(const std::string& p)
{
    struct stat st;
    return stat(p.c_str(), &st) == 0;
}

bool writeFile(const std::string& path, const char* data, size_t n)
{
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = n == 0 || std::fwrite(data, 1, n, f) == n;
    return std::fclose(f) == 0 && ok;
}

char* readFile(const std::string& path, size_t* len)
{
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return nullptr;
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > 4 * 1024 * 1024) { std::fclose(f); return nullptr; }
    char* b = static_cast<char*>(std::malloc(static_cast<size_t>(n) + 1));
    if (b && std::fread(b, 1, static_cast<size_t>(n), f) != static_cast<size_t>(n)) { std::free(b); b = nullptr; }
    if (b) { b[n] = 0; if (len) *len = static_cast<size_t>(n); }
    std::fclose(f);
    return b;
}

/* <plugins>/.market.conf: "url=<index.json URL>" points the Marketplace at a
 * fork or a local test server; absent = the evo-plugins repository. */
std::string catalogUrl()
{
    char* conf = readFile(root() + "/.market.conf", nullptr);
    std::string url = EVO_MARKET_DEFAULT_URL;
    if (conf) {
        for (char* line = conf; line && *line;) {
            char* nl = std::strchr(line, '\n');
            if (nl) *nl = 0;
            size_t n = std::strlen(line);
            while (n && (line[n - 1] == '\r' || line[n - 1] == ' ')) line[--n] = 0;
            if (std::strncmp(line, "url=", 4) == 0 && (std::strncmp(line + 4, "http://", 7) == 0 ||
                                                       std::strncmp(line + 4, "https://", 8) == 0))
                url = line + 4;
            line = nl ? nl + 1 : nullptr;
        }
        std::free(conf);
    }
    return url;
}

std::string hostOf(const std::string& url)
{
    const size_t s = url.find("://");
    if (s == std::string::npos) return url;
    const size_t e = url.find('/', s + 3);
    return url.substr(s + 3, e == std::string::npos ? std::string::npos : e - s - 3);
}

int httpGet(const std::string& url, char** body, size_t* len)
{
    int status = 0;
    const int rc = evo_net_http_get_sync(url.c_str(), nullptr, 0, body, len, &status);
    if (rc != 0 || status < 200 || status >= 300) {
        std::free(*body);
        *body = nullptr;
        return rc != 0 ? rc : -status;
    }
    return 0;
}

void* catalogWorker(void*)
{
    const std::string url = catalogUrl();
    mkdir(catDir().c_str(), 0777);
    std::vector<evo_market_entry_t> got(EVO_MARKET_MAX);
    char* body = nullptr;
    size_t len = 0;
    int n = -1, state = CatReady;
    if (httpGet(url, &body, &len) == 0 && body) {
        n = evo_market_parse_index(body, got.data(), EVO_MARKET_MAX);
        if (n >= 0) writeFile(catDir() + "/index.json", body, len);   /* the offline copy */
    }
    std::free(body);
    body = nullptr;
    if (n < 0) {                                  /* offline: the last good copy */
        body = readFile(catDir() + "/index.json", &len);
        if (body) n = evo_market_parse_index(body, got.data(), EVO_MARKET_MAX);
        std::free(body);
        state = n >= 0 ? CatOffline : CatFailed;
    }
    got.resize(n > 0 ? static_cast<size_t>(n) : 0);
    evo_boot_log("market: catalog %s: %d plugins (%s)", hostOf(url).c_str(), n,
                 state == CatReady ? "online" : state == CatOffline ? "saved copy" : "failed");
    pthread_mutex_lock(&g_mu);
    g_entries = got;
    g_iconReady.assign(got.size(), 0);
    for (size_t i = 0; i < got.size(); ++i) g_iconReady[i] = fileExists(iconPath(got[i].id)) ? 1 : 0;
    g_catState = state;
    g_catHost = hostOf(url);
    pthread_mutex_unlock(&g_mu);
    {
        const int u = countUpdates(got);
        pthread_mutex_lock(&g_mu);
        g_updates = u;
        pthread_mutex_unlock(&g_mu);
    }

    /* icons, one at a time; each shows up as it lands */
    for (size_t i = 0; i < got.size() && state == CatReady; ++i) {
        if (fileExists(iconPath(got[i].id)) || std::strncmp(got[i].icon, "http", 4) != 0) continue;
        char* png = nullptr;
        size_t plen = 0;
        if (httpGet(got[i].icon, &png, &plen) == 0 && png && plen > 8 && plen < 256 * 1024 &&
            std::memcmp(png, "\x89PNG", 4) == 0 && writeFile(iconPath(got[i].id), png, plen)) {
            pthread_mutex_lock(&g_mu);
            for (size_t k = 0; k < g_entries.size(); ++k)
                if (std::strcmp(g_entries[k].id, got[i].id) == 0) g_iconReady[k] = 1;
            pthread_mutex_unlock(&g_mu);
        }
        std::free(png);
    }
    return nullptr;
}

struct InstallJob { evo_market_entry_t e; };

void* installWorker(void* arg)
{
    auto* job = static_cast<InstallJob*>(arg);
    char* zip = nullptr;
    size_t len = 0;
    char err[160] = {0};
    bool ok = false;
    const int rc = httpGet(job->e.zip, &zip, &len);
    if (rc != 0 || !zip) {
        std::snprintf(err, sizeof err, "Download failed (%d)", rc);
    } else if (job->e.size > 0 && static_cast<long>(len) != job->e.size) {
        std::snprintf(err, sizeof err, "The download is incomplete");
    } else {
        ok = evo_market_install(&job->e, reinterpret_cast<unsigned char*>(zip), len, root().c_str(),
                                evo_plugins_evo_version(), err, sizeof err) == 0;
    }
    std::free(zip);
    evo_boot_log("market: install %s %s: %s", job->e.id, job->e.version, ok ? "ok" : err);
    pthread_mutex_lock(&g_mu);
    g_jobDone = true;
    g_jobOk = ok;
    g_jobRemove = false;
    g_jobMsg = err;
    g_jobName = job->e.name;
    g_jobVersion = job->e.version;
    pthread_mutex_unlock(&g_mu);
    delete job;
    return nullptr;
}

struct RemoveJob { std::string id, name; bool builtin; };

void* removeWorker(void* arg)
{
    auto* job = static_cast<RemoveJob*>(arg);
    const bool ok = (job->builtin ? evo_market_remove_code(root().c_str(), job->id.c_str())
                                  : evo_market_remove(root().c_str(), job->id.c_str())) == 0;
    evo_boot_log("market: remove %s: %s", job->id.c_str(), ok ? "ok" : "failed");
    pthread_mutex_lock(&g_mu);
    g_jobDone = true;
    g_jobOk = ok;
    g_jobRemove = true;
    g_jobMsg = ok ? "" : "Could not delete its folder";
    g_jobName = job->name;
    pthread_mutex_unlock(&g_mu);
    delete job;
    return nullptr;
}

bool spawn(void* (*fn)(void*), void* arg)
{
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t t;
    const bool ok = pthread_create(&t, &attr, fn, arg) == 0;
    pthread_attr_destroy(&attr);
    return ok;
}

/* Every kind installs since #399 (themes). */
bool unsupported(const evo_market_entry_t& e) { (void)e; return false; }

/* The installed version of id, "" when it is not installed. */
std::string installedVersion(const char* id)
{
    evo_plugin_info_t info;
    for (int i = 0; i < evo_plugins_count(); ++i)
        if (evo_plugins_info(i, &info) == 0 && std::strcmp(info.id, id) == 0) return info.version;
    return "";
}

/* #401: 1 when id has a Marketplace copy that Triangle can remove (a plain
 * built-in has none); *builtin says whether a built-in copy stays behind. */
bool removable(const char* id, bool* builtin)
{
    evo_plugin_info_t info;
    for (int i = 0; i < evo_plugins_count(); ++i)
        if (evo_plugins_info(i, &info) == 0 && std::strcmp(info.id, id) == 0) {
            if (builtin) *builtin = info.builtin != 0;
            return !info.builtin || info.updated;
        }
    return false;
}

int countUpdates(const std::vector<evo_market_entry_t>& list)
{
    int n = 0;
    for (const auto& e : list) {
        const std::string inst = installedVersion(e.id);
        if (!inst.empty() && evo_market_version_cmp(inst.c_str(), e.version) < 0) ++n;
    }
    return n;
}

/* At most once a day, some time after start: refresh the saved catalog and
 * count the updates, for the badge on Settings -> Plugins. Never installs. */
void* startupCheckWorker(void*)
{
    const std::string stamp = catDir() + "/last_check";
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    long last = 0;
    if (char* s = readFile(stamp, nullptr)) { last = std::atol(s); std::free(s); }
    std::vector<evo_market_entry_t> got(EVO_MARKET_MAX);
    int n = -1;
    if (tv.tv_sec - last >= 24 * 3600) {
        mkdir(catDir().c_str(), 0777);
        char* body = nullptr;
        size_t len = 0;
        if (httpGet(catalogUrl(), &body, &len) == 0 && body) {
            n = evo_market_parse_index(body, got.data(), EVO_MARKET_MAX);
            if (n >= 0) {
                writeFile(catDir() + "/index.json", body, len);
                char b[24];
                const int w = std::snprintf(b, sizeof b, "%ld", static_cast<long>(tv.tv_sec));
                writeFile(stamp, b, static_cast<size_t>(w));
            }
        }
        std::free(body);
    }
    if (n < 0) {
        size_t len = 0;
        if (char* body = readFile(catDir() + "/index.json", &len)) {
            n = evo_market_parse_index(body, got.data(), EVO_MARKET_MAX);
            std::free(body);
        }
    }
    got.resize(n > 0 ? static_cast<size_t>(n) : 0);
    const int u = countUpdates(got);
    pthread_mutex_lock(&g_mu);
    g_updates = u;
    pthread_mutex_unlock(&g_mu);
    if (u > 0) evo_boot_log("market: %d plugin update(s) in the catalog", u);
    return nullptr;
}

/* Main thread, every frame: a finished job is loaded or forgotten here. */
void pumpJob()
{
    pthread_mutex_lock(&g_mu);
    if (!g_jobDone) { pthread_mutex_unlock(&g_mu); return; }
    const std::string id = g_jobId, msg = g_jobMsg, name = g_jobName, ver = g_jobVersion;
    const bool ok = g_jobOk, removed = g_jobRemove;
    g_jobDone = false;
    g_jobId.clear();
    pthread_mutex_unlock(&g_mu);
    if (removed) {
        toast(name.c_str(), ok ? "Removed" : msg.c_str());
        return;
    }
    if (!ok) {
        toast(name.c_str(), msg.c_str());
        return;
    }
    char err[160] = {0};
    if (evo_plugins_reload(id.c_str(), err, sizeof err) != 0) {
        toast(name.c_str(), err);
        return;
    }
    const std::string m = "Installed v" + ver;
    toast(name.c_str(), m.c_str());
    pthread_mutex_lock(&g_mu);
    const std::vector<evo_market_entry_t> list = g_entries;
    pthread_mutex_unlock(&g_mu);
    const int u = countUpdates(list);
    pthread_mutex_lock(&g_mu);
    g_updates = u;
    pthread_mutex_unlock(&g_mu);
}

/* Row strings live here: the list params hold plain pointers. */
struct RowText { std::string title, detail, badge, icon; };
std::vector<RowText> g_rowText;

}  // namespace

void pluginMarketTick()
{
    static uint64_t s_first = 0;
    static bool s_started = false;
    if (s_started) return;
    const uint64_t now = nowMs();
    if (!s_first) s_first = now;
    /* 30 s in: after boot, library scans and the first screen have settled */
    if (now - s_first < 30000 || !evo_plugins_root()[0]) return;
    s_started = true;
    spawn(startupCheckWorker, nullptr);
}

int pluginMarketUpdateCount()
{
    pthread_mutex_lock(&g_mu);
    const int n = g_updates;
    pthread_mutex_unlock(&g_mu);
    return n;
}

PluginMarketScreen::PluginMarketScreen()
    : StatefulScreen("PluginMarketScreen") {
}

void PluginMarketScreen::onEnter() {
    StatefulScreen::onEnter();
    m_selectedIndex = 0;
    m_scrollOffset = 0;
    m_removeArmedIndex = -1;
    pthread_mutex_lock(&g_mu);
    const bool loading = g_catState == CatLoading;
    if (!loading) g_catState = CatLoading;
    pthread_mutex_unlock(&g_mu);
    if (!loading && !spawn(catalogWorker, nullptr)) {
        pthread_mutex_lock(&g_mu);
        g_catState = CatFailed;
        pthread_mutex_unlock(&g_mu);
    }
}

void PluginMarketScreen::navigate(int delta, int total) {
    if (total == 0) return;
    const int next = m_selectedIndex + delta;
    if (next < 0)      { m_selectedIndex = 0;         evo_feedback(EVO_FB_BOUNDARY); return; }
    if (next >= total) { m_selectedIndex = total - 1; evo_feedback(EVO_FB_BOUNDARY); return; }
    m_selectedIndex = next;
    m_removeArmedIndex = -1;
    if (m_selectedIndex >= m_scrollOffset + EVO_RMLUI_LIST_ROWS)
        m_scrollOffset = m_selectedIndex - EVO_RMLUI_LIST_ROWS + 1;
    else if (m_selectedIndex < m_scrollOffset)
        m_scrollOffset = m_selectedIndex;
    evo_feedback(EVO_FB_MOVE);
}

bool PluginMarketScreen::handleInput(uint32_t pressed, uint32_t held, uint32_t released) {
    (void)held;
    (void)released;
    pthread_mutex_lock(&g_mu);
    const int total = static_cast<int>(g_entries.size());
    const bool busy = !g_jobId.empty();
    evo_market_entry_t cur{};
    const bool have = m_selectedIndex >= 0 && m_selectedIndex < total;
    if (have) cur = g_entries[m_selectedIndex];
    pthread_mutex_unlock(&g_mu);

    if (pressed & PadButtons::Up)   { navigate(-1, total); return true; }
    if (pressed & PadButtons::Down) { navigate(1, total);  return true; }
    if (pressed & PadButtons::Circle) {
        evo_feedback(EVO_FB_CANCEL);
        if (auto sm = Application::getInstance().getScreenManager())
            if (!sm->navigateBack()) sm->navigateTo(ScreenId::SettingsPlugins);
        return true;
    }
    if (!have) return false;
    const std::string inst = installedVersion(cur.id);

    if (pressed & PadButtons::Cross) {
        if (busy) { toast("MARKETPLACE", "Wait for the one in progress"); return true; }
        if (!inst.empty() && evo_market_version_cmp(inst.c_str(), cur.version) >= 0) {
            toast(cur.name, "Already up to date");
            evo_feedback(EVO_FB_BOUNDARY);
            return true;
        }
        if (unsupported(cur)) {
            toast(cur.name, "Themes come in a later EVO update");
            evo_feedback(EVO_FB_BOUNDARY);
            return true;
        }
        if (cur.min_evo[0] && evo_market_version_cmp(evo_plugins_evo_version(), cur.min_evo) < 0) {
            const std::string m = std::string("Needs EVO ") + cur.min_evo + " or newer";
            toast(cur.name, m.c_str());
            evo_feedback(EVO_FB_BOUNDARY);
            return true;
        }
        evo_feedback(EVO_FB_CONFIRM);
        pthread_mutex_lock(&g_mu);
        g_jobId = cur.id;
        pthread_mutex_unlock(&g_mu);
        auto* job = new InstallJob{cur};
        if (!spawn(installWorker, job)) {
            delete job;
            pthread_mutex_lock(&g_mu);
            g_jobId.clear();
            pthread_mutex_unlock(&g_mu);
        } else {
            toast(cur.name, inst.empty() ? "Installing..." : "Updating...");
        }
        return true;
    }
    if (pressed & PadButtons::Triangle) {
        evo_boot_log("market: Triangle on %s (installed '%s', busy %d)", cur.id, inst.c_str(), busy ? 1 : 0);
        bool builtin = false;
        if (!removable(cur.id, &builtin) || busy) {
            if (!inst.empty() && !busy) toast(cur.name, "Built into EVO: switch it off in Plugins instead");
            evo_feedback(EVO_FB_BOUNDARY);
            return true;
        }
        const uint64_t now = nowMs();
        if (m_removeArmedIndex != m_selectedIndex || now - m_removeArmedMs > 3000) {
            m_removeArmedIndex = m_selectedIndex;
            m_removeArmedMs = now;
            toast(cur.name, "Press Triangle again to remove it");
            return true;
        }
        m_removeArmedIndex = -1;
        evo_feedback(EVO_FB_CONFIRM);
        evo_plugins_forget(cur.id);      /* stop it now, on the main thread */
        pthread_mutex_lock(&g_mu);
        g_jobId = cur.id;
        pthread_mutex_unlock(&g_mu);
        auto* job = new RemoveJob{cur.id, cur.name, builtin};
        if (!spawn(removeWorker, job)) {
            delete job;
            pthread_mutex_lock(&g_mu);
            g_jobId.clear();
            pthread_mutex_unlock(&g_mu);
        }
        return true;
    }
    return false;
}

void PluginMarketScreen::render(uint32_t* framebuffer, int width, int height) {
    pumpJob();

    pthread_mutex_lock(&g_mu);
    const std::vector<evo_market_entry_t> entries = g_entries;
    const std::vector<char> icons = g_iconReady;
    const int state = g_catState;
    const std::string host = g_catHost, jobId = g_jobId;
    pthread_mutex_unlock(&g_mu);

    const int total = static_cast<int>(entries.size());
    if (m_selectedIndex >= total) m_selectedIndex = std::max(0, total - 1);

    static char subtitle[128];
    if (state == CatLoading && total == 0) std::snprintf(subtitle, sizeof subtitle, "LOADING THE CATALOG...");
    else if (state == CatOffline) std::snprintf(subtitle, sizeof subtitle, "OFFLINE - THE SAVED CATALOG");
    else std::snprintf(subtitle, sizeof subtitle, "CATALOG: %s", host.c_str());

    evo_rmlui_list_params_t params;
    std::memset(&params, 0, sizeof(params));
    params.title = "MARKETPLACE";
    params.subtitle = subtitle;
    params.section = -1;
    params.rail_focused = 0;
    params.total_count = total;
    params.cursor_index = total ? m_selectedIndex : -1;

    std::string curInst;
    if (total == 0) {
        params.is_empty = 1;
        params.empty_title = state == CatLoading ? "Loading the catalog..." :
                             state == CatFailed ? "Could not reach the catalog" : "The catalog is empty";
        params.empty_hint = state == CatFailed ? "Check the internet connection, then open the Marketplace again." : "";
        params.empty_icon = "../icons/icon_wand_sparkles.png";
    } else {
        const int rows = std::min(EVO_RMLUI_LIST_ROWS, std::max(0, total - m_scrollOffset));
        g_rowText.assign(static_cast<size_t>(rows), RowText{});
        params.row_count = rows;
        for (int i = 0; i < rows; ++i) {
            const int idx = m_scrollOffset + i;
            const evo_market_entry_t& e = entries[idx];
            RowText& t = g_rowText[i];
            const std::string inst = installedVersion(e.id);
            if (idx == m_selectedIndex) curInst = inst;
            t.title = e.name;
            t.detail = std::string("v") + e.version + "  -  " + e.kinds + "  -  " + e.description;
            if (jobId == e.id) t.badge = "WORKING...";
            else if (!inst.empty() && evo_market_version_cmp(inst.c_str(), e.version) < 0) t.badge = "UPDATE";
            else if (!inst.empty()) t.badge = "INSTALLED";
            else if (unsupported(e)) t.badge = "COMING SOON";
            else if (e.min_evo[0] && evo_market_version_cmp(evo_plugins_evo_version(), e.min_evo) < 0) t.badge = "NEEDS NEWER EVO";
            t.icon = (idx < static_cast<int>(icons.size()) && icons[idx]) ? iconPath(e.id) : "../icons/icon_wand_sparkles.png";
            params.rows[i].title = t.title.c_str();
            params.rows[i].detail = t.detail.c_str();
            params.rows[i].badge = t.badge.c_str();
            params.rows[i].icon_path = t.icon.c_str();
            params.rows[i].progress = -1;
            params.rows[i].has_chevron = 0;
            params.rows[i].is_focused = (idx == m_selectedIndex);
        }
    }

    const bool update = total && !curInst.empty() &&
                        evo_market_version_cmp(curInst.c_str(), entries[m_selectedIndex].version) < 0;
    int h = 0;
    if (total && (curInst.empty() || update)) {
        params.hints[h].glyph_path = "../icons/btn_cross.png";
        params.hints[h++].label = update ? "UPDATE" : "INSTALL";
    }
    if (total && !curInst.empty() && removable(entries[m_selectedIndex].id, nullptr)) {
        params.hints[h].glyph_path = "../icons/btn_triangle.png";
        params.hints[h++].label = "REMOVE";
    }
    params.hints[h].glyph_path = "../icons/btn_circle.png";
    params.hints[h++].label = "BACK";
    params.hint_count = h;

    evo_rmlui_update_list(&params);
    evo_rmlui_render_list(framebuffer, width, height);
}

} // namespace evo
