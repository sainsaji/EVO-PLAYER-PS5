#include "evo_rmlui_bundle.h"
#include "evo_plugin.h"
#include <cstdlib>
#include <cstring>

namespace {

/*
 * Every prefix the codebase has ever glued onto an asset filename, longest
 * first so e.g. "/workspace/projects/evoplayer/assets/" is stripped whole
 * rather than partially matching a shorter prefix first. Once stripped, what
 * remains is exactly a bundle key: "rml/launch.rml", "fonts/Lato-Bold.ttf",
 * "icons/icon_home.png".
 *
 * NOTE: this list is intentionally the same "wherever a dev might be running
 * this from" set evo_rmlui_app.cpp and evo_rmlui_render.cpp already tried one
 * at a time before #60 - it is not new surface area, just centralized.
 */
const char* const kPrefixes[] = {
    "/workspace/projects/evoplayer/assets/",
    "/data/homebrew/EVOPlayer/assets/",
    "projects/evoplayer/assets/",
    "/mnt/usb0/assets/",
    "/app0/assets/",
    "/assets/",
    "assets/",
};

std::string Normalize(const std::string& raw_path) {
    for (const char* prefix : kPrefixes) {
        size_t n = std::strlen(prefix);
        if (raw_path.compare(0, n, prefix) == 0)
            return raw_path.substr(n);
    }
    /* Not one of the known prefixes - maybe already a bare bundle key
     * ("rml/launch.rml"), maybe an unrelated path. Either way, try it as-is;
     * the table lookup below is the real filter. */
    return raw_path;
}

} // namespace

const EvoRmlBundleFile* evo_rmlui_bundle_find(const std::string& raw_path) {
    const std::string key = Normalize(raw_path);
    for (unsigned i = 0; i < EVO_RML_BUNDLE_COUNT; i++) {
        if (key == EVO_RML_BUNDLE[i].path)
            return &EVO_RML_BUNDLE[i];
    }
    return nullptr;
}

/* #401: every assets/plugins/<id>/ becomes a built-in plugin: plugin.json +
 * main.lua (+ icon.png, shown through the kit's bundle path). The bundle has
 * no trailing NUL, so the two texts are copied once and kept for the run. */
extern "C" int evo_plugins_register_bundled(void) {
    static const char kPre[] = "plugins/";
    static const char kManifest[] = "/plugin.json";
    int n = 0;
    for (unsigned i = 0; i < EVO_RML_BUNDLE_COUNT; i++) {
        const std::string key = EVO_RML_BUNDLE[i].path;
        if (key.compare(0, sizeof kPre - 1, kPre) != 0) continue;
        const size_t ml = sizeof kManifest - 1;
        if (key.size() <= sizeof kPre - 1 + ml || key.compare(key.size() - ml, ml, kManifest) != 0) continue;
        const std::string dir = key.substr(0, key.size() - ml);          /* plugins/<id> */
        if (dir.find('/', sizeof kPre - 1) != std::string::npos) continue; /* one level only */
        /* no main.lua: only a theme (#399), which the registry checks */
        const EvoRmlBundleFile* lua = evo_rmlui_bundle_find(dir + "/main.lua");
        auto copy = [](const EvoRmlBundleFile* f) -> char* {
            if (!f) return nullptr;
            char* s = static_cast<char*>(std::malloc(f->size + 1));
            if (s) { std::memcpy(s, f->data, f->size); s[f->size] = 0; }
            return s;
        };
        char* manifest = copy(&EVO_RML_BUNDLE[i]);
        char* code = copy(lua);
        char* icon = nullptr;
        if (evo_rmlui_bundle_find(dir + "/icon.png")) {
            const std::string p = "../" + dir + "/icon.png";
            icon = static_cast<char*>(std::malloc(p.size() + 1));
            if (icon) std::memcpy(icon, p.c_str(), p.size() + 1);
        }
        if (manifest && (code || !lua) && evo_plugins_add_builtin(manifest, code, icon) == 0) {
            ++n;
        } else {
            std::free(manifest); std::free(code); std::free(icon);
        }
    }
    /* #399: a built-in's other files (theme.json, icons/...) */
    evo_plugins_set_builtin_reader([](const char* id, const char* name, char** out, size_t* len) -> int {
        const EvoRmlBundleFile* f = evo_rmlui_bundle_find(std::string(kPre) + id + "/" + name);
        if (!f) return -1;
        char* s = static_cast<char*>(std::malloc(f->size + 1));
        if (!s) return -1;
        std::memcpy(s, f->data, f->size);
        s[f->size] = 0;
        *out = s;
        if (len) *len = f->size;
        return 0;
    });
    return n;
}

/* assets/web/<name> for the log server (C): the viewer page and its fonts. */
extern "C" const unsigned char* evo_web_asset(const char* name, unsigned* size) {
    const EvoRmlBundleFile* f = evo_rmlui_bundle_find(std::string("web/") + name);
    if (!f) return nullptr;
    if (size) *size = f->size;
    return f->data;
}
