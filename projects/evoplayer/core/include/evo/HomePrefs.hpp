#ifndef EVO_HOME_PREFS_HPP
#define EVO_HOME_PREFS_HPP

/*
 * Where EVO opens, and what Home's Library row holds.
 *
 * START SCREEN: index 0 is Home; the others open that provider directly (if
 * it is set up and enabled - otherwise Home, so a fresh install or a removed
 * server never lands on an empty screen). HOME SHORTCUT 1 / 2: the two free
 * tiles of the Library row; the other four (Browse, Recent, Favorites,
 * Settings) stay, so nothing is ever unreachable from Home.
 *
 * Saved by index: append, never reorder.
 */
namespace evo {

struct HomeTarget {
    const char* label;      /* settings value, upper case */
    const char* provider;   /* evo_provider_t::id, "" = Home */
    const char* icon;       /* tile icon */
    const char* detail;     /* tile second line */
};

constexpr HomeTarget kStartScreens[] = {
    {"HOME",     "",         "../icons/icon_home.png",     ""},
    {"STREMIO",  "addons",   "../icons/brand_stremio.png", "Your addons"},
    {"PLEX",     "plex",     "../icons/brand_plex.png",    "Your Plex server"},
    {"JELLYFIN", "jellyfin", "../icons/brand_jellyfin.png", "Your server"},
    {"EMBY",     "emby",     "../icons/brand_emby.png",    "Your server"},
    {"IPTV",     "iptv",     "../icons/icon_tv.png",       "Live TV"},
    {"XTREAM",   "xtream",   "../icons/icon_tv.png",       "Live TV & VOD"},
    {"NUVIO",    "nuvio",    "../icons/brand_nuvio.png",   "Nuvio addons"},
};
constexpr int kStartScreenCount = static_cast<int>(sizeof kStartScreens / sizeof kStartScreens[0]);

/* HOME SHORTCUT choices: three fixed, then every provider of kStartScreens. */
enum : int { kShortcutProviders = 0, kShortcutAbout = 1, kShortcutNone = 2, kShortcutFirstProvider = 3 };
constexpr int kHomeShortcutCount = kShortcutFirstProvider + kStartScreenCount - 1;

/* The provider a shortcut opens, or nullptr for the fixed ones. */
inline const HomeTarget* homeShortcutProvider(int i) {
    return (i >= kShortcutFirstProvider && i < kHomeShortcutCount)
        ? &kStartScreens[i - kShortcutFirstProvider + 1] : nullptr;
}

inline const char* homeShortcutLabel(int i) {
    switch (i) {
    case kShortcutProviders: return "PROVIDERS";
    case kShortcutAbout:     return "ABOUT";
    case kShortcutNone:      return "NONE";
    default: {
        const HomeTarget* t = homeShortcutProvider(i);
        return t ? t->label : "NONE";
    }
    }
}

} // namespace evo

#endif
