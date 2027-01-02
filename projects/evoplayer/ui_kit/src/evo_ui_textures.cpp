/*
 * evo_ui_textures.cpp - see evo_ui_textures.h.
 */
#include "evo_ui_textures.h"

#include <string>
#include <unordered_map>
#include <vector>

namespace {

struct Picture {
    int w = 0, h = 0;
    std::vector<uint32_t> px;   /* premultiplied */
};

std::unordered_map<std::string, Picture>& store()
{
    /* Never destroyed: a screen may still ask for a key during exit. */
    static auto* s = new std::unordered_map<std::string, Picture>();
    return *s;
}

} // namespace

extern "C" void evo_ui_tex_set(const char *key, const uint32_t *bgra, int w, int h)
{
    if (!key || !*key || !bgra || w <= 0 || h <= 0)
        return;
    Picture& p = store()[key];
    p.w = w;
    p.h = h;
    p.px.resize((size_t)w * (size_t)h);
    for (size_t i = 0; i < p.px.size(); ++i) {
        uint32_t c = bgra[i];
        uint32_t a = (c >> 24) & 0xff;
        uint32_t b = (c >> 16) & 0xff;
        uint32_t g = (c >> 8) & 0xff;
        uint32_t r = c & 0xff;
        if (a < 255) {
            r = (r * a + 127) / 255;
            g = (g * a + 127) / 255;
            b = (b * a + 127) / 255;
        }
        p.px[i] = (a << 24) | (b << 16) | (g << 8) | r;
    }
}

extern "C" const uint32_t *evo_ui_tex_pixels(const char *key, int *w, int *h)
{
    if (!key || !*key)
        return nullptr;
    auto it = store().find(key);
    if (it == store().end() || it->second.px.empty())
        return nullptr;
    if (w) *w = it->second.w;
    if (h) *h = it->second.h;
    return it->second.px.data();
}

extern "C" void evo_ui_tex_drop(const char *key)
{
    if (key)
        store().erase(key);
}
