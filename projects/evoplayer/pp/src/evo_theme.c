/*
 * evo_theme — the theme list: MIDNIGHT (compiled in: the default and the base
 * every other theme inherits from), theme plugins (#399: CARBON, EMBER and
 * AURORA ship as built-in plugins, more come from the Marketplace; see
 * addons/src/evo_plugin_theme.c) and .theme files.
 *
 * File format, deliberately boring so it can be written by hand:
 *
 *     # /mnt/usb0/evo_themes/mytheme.theme
 *     name        = Solar
 *     bg_top      = #0A0E14
 *     accent      = #FFB000
 *     radius      = 14
 *
 * Colours are #RRGGBB or #RRGGBBAA (alpha defaults to FF). Metrics are plain
 * integers. Unknown keys are ignored, and any key left out inherits from the
 * default theme - so a two-line file that only changes the accent is valid.
 */
#include "evo_theme.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "evo_data_path.h"
#include "evo_readdir.h"

/* Overridable so the parser can be exercised on a host with a local
 * directory of .theme files instead of a console.
 *
 * elfldr payload: USB, as documented (docs/ui/theming.md). App module: USB is
 * ENOENT in the sandbox until tools/sandbox-unjail (task 7), so custom themes
 * come from /download0/evoplayer/themes/ instead. */
#ifndef EVO_THEME_DIR
#ifdef EVO_APP_MODULE
#define EVO_THEME_DIR evo_data_path("themes")
#else
#define EVO_THEME_DIR "/mnt/usb0/evo_themes"
#endif
#endif

static evo_theme g_themes[EVO_THEME_MAX];
static char      g_ids[EVO_THEME_MAX][96];     /* plugin id per entry, "" = not a plugin */
static int       g_count;
static int       g_active;
static int       g_inited;
static evo_theme g_files[EVO_THEME_MAX];       /* .theme files */
static int       g_file_count;
static evo_theme g_plug[EVO_THEME_MAX];        /* #399 theme plugins */
static char      g_plug_id[EVO_THEME_MAX][96];
static int       g_plug_count;
static char      g_wanted[EVO_THEME_NAME_MAX]; /* the saved choice, even before its plugin loaded */
static unsigned  g_rev = 1;

/* ------------------------------------------------------------------------ */
/* Built-ins.
 *
 * Shared design rules, so themes stay coherent:
 *   - the page background is a near-black vertical gradient, never flat
 *   - cards sit one step above it and carry their own subtle gradient
 *   - resting borders are low-contrast hairlines; the accent is reserved for
 *     the selected row, icons and rails, so the eye has one thing to follow
 *   - text is three weights: primary, secondary, muted
 * ------------------------------------------------------------------------ */

static const evo_theme k_builtin[] = {
    {
        .name = "MIDNIGHT",
        .bg_top          = EVO_RGBA(0x08, 0x0D, 0x16, 255),
        .bg_bottom       = EVO_RGBA(0x03, 0x05, 0x0A, 255),
        .scrim           = EVO_RGBA(0x00, 0x00, 0x00, 180),
        .surface         = EVO_RGBA(0x10, 0x1A, 0x2C, 240),
        .surface_alt     = EVO_RGBA(0x0C, 0x14, 0x22, 240),
        .surface_sel     = EVO_RGBA(0x16, 0x22, 0x3A, 250),
        .surface_sel_alt = EVO_RGBA(0x12, 0x1C, 0x30, 250),
        .border          = EVO_RGBA(0x5A, 0x7D, 0xB4, 51),
        .border_sel      = EVO_RGBA(0xFF, 0xCD, 0x00, 255),
        .shadow          = EVO_RGBA(0x00, 0x00, 0x00, 150),
        .accent          = EVO_RGBA(0xFF, 0xCD, 0x00, 255),
        .accent_soft     = EVO_RGBA(0xFF, 0xCD, 0x00, 50),
        .accent_alt      = EVO_RGBA(0x00, 0xCD, 0xFF, 255),
        .danger          = EVO_RGBA(0xFF, 0x5C, 0x5C, 255),
        .text_primary    = EVO_RGBA(0xEE, 0xF4, 0xFF, 255),
        .text_secondary  = EVO_RGBA(0xA3, 0xB6, 0xD0, 255),
        .text_muted      = EVO_RGBA(0x5E, 0x71, 0x8C, 255),
        .radius = 16, .border_px = 1, .shadow_px = 12, .rail_px = 4,
        .row_h = 84, .row_gap = 10, .pad_x = 24,
    },
};

#define BUILTIN_COUNT ((int)(sizeof k_builtin / sizeof k_builtin[0]))

/* ------------------------------------------------------------------------ */
/* .theme parsing                                                            */
/* ------------------------------------------------------------------------ */

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* "#RRGGBB" or "#RRGGBBAA" -> packed. Returns 0 if unparseable. */
static int parse_colour(const char *s, uint32_t *out)
{
    int v[8], n = 0;

    while (*s == ' ' || *s == '\t') s++;
    if (*s == '#') s++;

    while (n < 8 && hexval(*s) >= 0)
        v[n++] = hexval(*s++);

    if (n != 6 && n != 8)
        return 0;

    int r = v[0] * 16 + v[1];
    int g = v[2] * 16 + v[3];
    int b = v[4] * 16 + v[5];
    int a = (n == 8) ? v[6] * 16 + v[7] : 255;

    *out = EVO_RGBA(r, g, b, a);
    return 1;
}

static void trim(char *s)
{
    char *e;
    while (*s == ' ' || *s == '\t') memmove(s, s + 1, strlen(s));
    e = s + strlen(s);
    while (e > s && (e[-1] == '\n' || e[-1] == '\r' ||
                     e[-1] == ' '  || e[-1] == '\t'))
        *--e = 0;
}

int evo_theme_apply_kv(evo_theme *t, const char *key, const char *val)
{
    if (!t || !key || !val) return 0;
    #define COL(k, field)  \
        if (!strcmp(key, k)) return parse_colour(val, &t->field);
    #define NUM(k, field)  \
        if (!strcmp(key, k)) { t->field = (int16_t)atoi(val); return 1; }

    if (!strcmp(key, "name")) {
        snprintf(t->name, sizeof t->name, "%s", val);
        return 1;
    }
    COL("bg_top",          bg_top)
    COL("bg_bottom",       bg_bottom)
    COL("scrim",           scrim)
    COL("surface",         surface)
    COL("surface_alt",     surface_alt)
    COL("surface_sel",     surface_sel)
    COL("surface_sel_alt", surface_sel_alt)
    COL("border",          border)
    COL("border_sel",      border_sel)
    COL("shadow",          shadow)
    COL("accent",          accent)
    COL("accent_soft",     accent_soft)
    COL("accent_alt",      accent_alt)
    COL("danger",          danger)
    COL("text_primary",    text_primary)
    COL("text_secondary",  text_secondary)
    COL("text_muted",      text_muted)
    NUM("radius",    radius)
    NUM("border_px", border_px)
    NUM("shadow_px", shadow_px)
    NUM("rail_px",   rail_px)
    NUM("row_h",     row_h)
    NUM("row_gap",   row_gap)
    NUM("pad_x",     pad_x)
    #undef COL
    #undef NUM
    return -1;                       /* not a theme key */
}

void evo_theme_default(evo_theme *out)
{
    if (out) *out = k_builtin[0];
}

static int load_theme_file(const char *path, evo_theme *t)
{
    FILE *f = fopen(path, "r");
    char line[256];

    if (!f)
        return 0;

    /* Anything not specified inherits from the default theme, so a file that
     * only overrides the accent is perfectly valid. */
    *t = k_builtin[0];
    snprintf(t->name, sizeof t->name, "CUSTOM");

    while (fgets(line, sizeof line, f)) {
        char *hash = strchr(line, '#');
        char *eq;
        char key[64], val[128];

        /* '#' starts a comment only when it is not a colour literal, i.e. not
         * immediately after '='. */
        if (hash == line) {
            *hash = 0;                      /* whole-line comment */
        } else if (hash && (hash[-1] == ' ' || hash[-1] == '\t')) {
            /* Walk back over the run of spaces. Indices, not pointers: the
             * pointer form formed `line - 1` when the run reached the start
             * of the buffer. */
            size_t i = (size_t)(hash - line);
            while (i > 0 && (line[i - 1] == ' ' || line[i - 1] == '\t')) i--;
            if (i == 0 || line[i - 1] != '=')
                *hash = 0;
        }

        eq = strchr(line, '=');
        if (!eq) continue;

        *eq = 0;
        snprintf(key, sizeof key, "%s", line);
        snprintf(val, sizeof val, "%s", eq + 1);
        trim(key);
        trim(val);
        if (!key[0] || !val[0]) continue;

        evo_theme_apply_kv(t, key, val);
    }

    fclose(f);
    return 1;
}

/* ------------------------------------------------------------------------ */

/* MIDNIGHT, then the theme plugins, then the files; a name already listed is
 * skipped. The active theme is kept by name; the saved choice wins when it is
 * back. Returns 1 when the active theme had to fall back to MIDNIGHT. */
static int rebuild(void)
{
    char active[EVO_THEME_NAME_MAX];
    snprintf(active, sizeof active, "%s", (g_count > 0 && g_active < g_count) ? g_themes[g_active].name : "");
    g_count = 0;
    g_themes[g_count] = k_builtin[0];
    g_ids[g_count][0] = 0;
    ++g_count;
    for (int pass = 0; pass < 2; ++pass) {
        const int n = pass == 0 ? g_plug_count : g_file_count;
        for (int i = 0; i < n && g_count < EVO_THEME_MAX; ++i) {
            const evo_theme *t = pass == 0 ? &g_plug[i] : &g_files[i];
            int dup = 0;
            for (int k = 0; k < g_count && !dup; ++k) dup = strcmp(g_themes[k].name, t->name) == 0;
            if (dup) continue;
            g_themes[g_count] = *t;
            snprintf(g_ids[g_count], sizeof g_ids[g_count], "%s", pass == 0 ? g_plug_id[i] : "");
            ++g_count;
        }
    }
    int pick = -1;
    for (int i = 0; i < g_count && pick < 0; ++i)
        if (g_wanted[0] && strcmp(g_themes[i].name, g_wanted) == 0) pick = i;
    for (int i = 0; i < g_count && pick < 0; ++i)
        if (active[0] && strcmp(g_themes[i].name, active) == 0) pick = i;
    const int fell_back = pick < 0 && active[0] && strcmp(active, k_builtin[0].name) != 0;
    g_active = pick < 0 ? 0 : pick;
    ++g_rev;
    return fell_back;
}

void evo_theme_init(void)
{
    evo_dir_t *d;
    struct dirent *e;

    if (g_inited)
        return;
    g_inited = 1;
    g_file_count = 0;

    /* Plug and play: whatever is in the folder, in directory order. */
    char theme_dir[512];
    snprintf(theme_dir, sizeof theme_dir, "%s", EVO_THEME_DIR);

    d = evo_opendir(theme_dir);
    if (d) {
        while ((e = evo_readdir(d)) != NULL && g_file_count < EVO_THEME_MAX) {
            size_t n = strlen(e->d_name);
            char path[512];

            if (n < 7 || strcmp(e->d_name + n - 6, ".theme") != 0)
                continue;
            if (e->d_name[0] == '.')
                continue;

            snprintf(path, sizeof path, "%s/%s", theme_dir, e->d_name);
            if (load_theme_file(path, &g_files[g_file_count]))
                g_file_count++;
        }
        evo_closedir(d);
    }
    rebuild();
}

int evo_theme_set_plugin_themes(const evo_theme *themes, const char (*ids)[96], int n)
{
    if (!g_inited) evo_theme_init();
    if (n < 0) n = 0;
    if (n > EVO_THEME_MAX) n = EVO_THEME_MAX;
    for (int i = 0; i < n; ++i) {
        g_plug[i] = themes[i];
        snprintf(g_plug_id[i], sizeof g_plug_id[i], "%s", ids ? ids[i] : "");
    }
    g_plug_count = n;
    return rebuild();
}

const char *evo_theme_plugin_id(int index)
{
    if (!g_inited) evo_theme_init();
    if (index < 0 || index >= g_count || !g_ids[index][0]) return NULL;
    return g_ids[index];
}

evo_theme *evo_theme_current_mut(void)
{
    return (evo_theme *)evo_theme_current();
}

void evo_theme_touch(void) { ++g_rev; }
unsigned evo_theme_revision(void) { return g_rev; }

void evo_theme_reset(void)
{
    g_count  = 0;
    g_active = 0;
    g_inited = 0;
    g_plug_count = 0;
    g_file_count = 0;
    g_wanted[0] = 0;
    ++g_rev;
}

const evo_theme *evo_theme_current(void)
{
    if (!g_inited)
        evo_theme_init();
    if (g_active < 0 || g_active >= g_count)
        g_active = 0;
    return &g_themes[g_active];
}

int evo_theme_count(void)
{
    if (!g_inited) evo_theme_init();
    return g_count;
}

const char *evo_theme_name(int index)
{
    if (!g_inited) evo_theme_init();
    if (index < 0 || index >= g_count)
        return NULL;
    return g_themes[index].name;
}

const evo_theme *evo_theme_at(int index)
{
    if (!g_inited) evo_theme_init();
    if (index < 0 || index >= g_count)
        return NULL;
    return &g_themes[index];
}

int evo_theme_index(void)
{
    return g_active;
}

int evo_theme_set(int index)
{
    if (!g_inited) evo_theme_init();
    if (g_count <= 0) return 0;
    if (index < 0) index = g_count - 1;
    if (index >= g_count) index = 0;
    g_active = index;
    snprintf(g_wanted, sizeof g_wanted, "%s", g_themes[index].name);
    ++g_rev;
    return g_active;
}

/*
 * Settings persist the theme by name, not index: a USB theme that is present
 * on one boot and absent on the next would otherwise shift every index after
 * it and silently select a different theme. An unknown name falls back to the
 * default rather than failing.
 */
int evo_theme_set_by_name(const char *name)
{
    if (!g_inited) evo_theme_init();
    if (!name || !*name) return g_active;

    for (int i = 0; i < g_count; i++) {
        if (strcmp(g_themes[i].name, name) == 0)
            return evo_theme_set(i);
    }
    /* #399: not here (yet): a theme plugin may bring it once plugins load */
    snprintf(g_wanted, sizeof g_wanted, "%s", name);
    return g_active;
}
