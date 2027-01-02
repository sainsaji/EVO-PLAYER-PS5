#pragma once
/*
 * evo_assets.h - EVO's asset files (assets/{hui,icons,fonts,wallpaper,web,
 * plugins,...}), linked into the binary so the .ffpfsc is self-contained: the
 * /app0 sandbox EPERMs directory traversal, so loose files inside the package
 * cannot be relied on (#60).
 *
 * EVO_ASSETS / EVO_ASSETS_COUNT are defined in the GENERATED
 * core/gen/evo_assets_index.cpp (tools/gen_assets.py, run by every build; the
 * bytes themselves are core/gen/evo_assets.bin, pulled in with .incbin).
 * evo_assets_find() (core/src/evo_assets.cpp) is what everything else calls.
 */
#include <string>

struct EvoAssetFile {
    const char* path;              /* canonical key, e.g. "hui/fonts/inter-regular.huifont" */
    const unsigned char* data;
    unsigned int size;
};

extern const EvoAssetFile EVO_ASSETS[];
extern const unsigned int EVO_ASSETS_COUNT;

/*
 * Looks up `raw_path` among the embedded assets. Callers pass whatever prefixed
 * form they already use (/app0/assets/icons/icon_home.png,
 * projects/evoplayer/assets/hui/sfx/..., ...): the known on-disk asset
 * directory prefixes are stripped down to the key ("icons/icon_home.png")
 * before matching. Returns nullptr when the path is not embedded, so the caller
 * can fall back to the filesystem.
 */
const EvoAssetFile* evo_assets_find(const std::string& raw_path);
