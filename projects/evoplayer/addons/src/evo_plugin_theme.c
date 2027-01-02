/*
 * evo_plugin_theme - the `theme` plugin kind (#399).
 *
 * A theme plugin ships theme.json (the same keys as a .theme file: bg_top,
 * accent, radius, ...; anything left out inherits from MIDNIGHT), and may
 * ship files that replace EVO's own assets under the same path: icons/<x>.png,
 * wallpaper/<x>, fonts/<x>.ttf (fonts take effect at the next start). It needs no
 * Lua; with a main.lua, theme(ctx) may return colours that depend on
 * something (ctx = {hour, minute}), asked when the theme becomes active and
 * every 10 minutes.
 *
 * This module keeps evo_theme's list in step with the running theme plugins
 * (evo_plugins_revision() says when to look again). A theme.json that is
 * missing or not JSON leaves that plugin out, and a theme that goes away while
 * active falls back to MIDNIGHT; both are logged.
 */
#include "evo_plugin.h"
#include "evo_theme.h"
#include "evo_provider_log.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"

#define THEME_JSON_MAX   (64 * 1024)
#define THEME_ASSET_MAX  (8 * 1024 * 1024)
#define LUA_EVERY_MS     (10 * 60 * 1000)

static unsigned  g_seen_plugins;          /* evo_plugins_revision() last rebuilt at */
static int       g_have_seen;
static char      g_lua_for[EVO_PLUGIN_ID_MAX];
static long long g_lua_next;

/* theme.json -> t (on top of MIDNIGHT). 0, or -1 with why. */
static int parse_theme_json(const char *json, const char *fallback_name, evo_theme *t, char *why, size_t cap)
{
    evo_theme_default(t);
    /* the plugin's name, in capitals like the built-ins, unless theme.json names it */
    char up[EVO_THEME_NAME_MAX];
    size_t k = 0;
    for (; fallback_name && fallback_name[k] && k + 1 < sizeof up; ++k)
        up[k] = (char)toupper((unsigned char)fallback_name[k]);
    up[k] = 0;
    snprintf(t->name, sizeof t->name, "%s", up);

    cJSON *j = cJSON_Parse(json);
    if (!cJSON_IsObject(j)) {
        cJSON_Delete(j);
        snprintf(why, cap, "theme.json is not a JSON object");
        return -1;
    }
    for (cJSON *it = j->child; it; it = it->next) {
        char val[64];
        if (cJSON_IsString(it) && it->valuestring) snprintf(val, sizeof val, "%s", it->valuestring);
        else if (cJSON_IsNumber(it)) snprintf(val, sizeof val, "%d", it->valueint);
        else continue;
        if (strcmp(it->string, "name") == 0) {
            for (char *p = val; *p; ++p) *p = (char)toupper((unsigned char)*p);
        }
        if (evo_theme_apply_kv(t, it->string, val) == 0)
            PROV_WARN("theme: %s: bad value for %s ('%s'), kept the default", t->name, it->string, val);
    }
    cJSON_Delete(j);
    return 0;
}

static void rebuild(void)
{
    char ids[EVO_THEME_MAX][EVO_PLUGIN_ID_MAX], names[EVO_THEME_MAX][64];
    const int n = evo_plugins_list_kind("theme", ids, names, EVO_THEME_MAX);
    evo_theme themes[EVO_THEME_MAX];
    char tids[EVO_THEME_MAX][96];
    int count = 0;
    for (int i = 0; i < n; ++i) {
        char *json = NULL, why[120] = "";
        if (evo_plugins_read_file(ids[i], "theme.json", &json, NULL, THEME_JSON_MAX) != 0) {
            PROV_WARN("theme: plugin %s has no theme.json, left out", ids[i]);
            continue;
        }
        const int rc = parse_theme_json(json, names[i], &themes[count], why, sizeof why);
        free(json);
        if (rc != 0) {
            PROV_WARN("theme: plugin %s: %s, left out", ids[i], why);
            continue;
        }
        snprintf(tids[count], sizeof tids[count], "%s", ids[i]);
        ++count;
    }
    const char *before = evo_theme_current()->name;
    char was[EVO_THEME_NAME_MAX];
    snprintf(was, sizeof was, "%s", before);
    if (evo_theme_set_plugin_themes(themes, (const char (*)[96])tids, count))
        PROV_WARN("theme: %s is gone, back to %s", was, evo_theme_current()->name);
    PROV_LOG("theme: %d theme plugin(s), %d themes, active %s", count, evo_theme_count(), evo_theme_current()->name);
    g_lua_for[0] = 0;                       /* ask the Lua again: the values were reset */
}

/* theme(ctx)'s answer: colours over the active theme, if it is still the one asked. */
static void on_theme(int ok, const char *json, const char *err, void *user)
{
    (void)err;
    char *id = (char *)user;
    const char *cur = evo_theme_plugin_id(evo_theme_index());
    if (ok && json && cur && strcmp(cur, id) == 0) {
        cJSON *j = cJSON_Parse(json);
        int changed = 0;
        for (cJSON *it = cJSON_IsObject(j) ? j->child : NULL; it; it = it->next) {
            char val[64];
            if (cJSON_IsString(it) && it->valuestring) snprintf(val, sizeof val, "%s", it->valuestring);
            else if (cJSON_IsNumber(it)) snprintf(val, sizeof val, "%d", it->valueint);
            else continue;
            if (strcmp(it->string, "name") == 0) continue;      /* the name is fixed */
            changed |= evo_theme_apply_kv(evo_theme_current_mut(), it->string, val) == 1;
        }
        cJSON_Delete(j);
        if (changed) evo_theme_touch();
    }
    free(id);
}

void evo_plugin_theme_tick(long long now_ms)
{
    const unsigned rev = evo_plugins_revision();
    if (!g_have_seen || rev != g_seen_plugins) {
        g_have_seen = 1;
        g_seen_plugins = rev;
        rebuild();
    }
    const char *id = evo_theme_plugin_id(evo_theme_index());
    if (!id) {
        g_lua_for[0] = 0;
        return;
    }
    if (strcmp(id, g_lua_for) == 0 && now_ms < g_lua_next) return;
    snprintf(g_lua_for, sizeof g_lua_for, "%s", id);
    g_lua_next = now_ms + LUA_EVERY_MS;
    time_t now = time(NULL);
    struct tm tmv;
    char args[64];
    if (localtime_r(&now, &tmv)) snprintf(args, sizeof args, "[{\"hour\":%d,\"minute\":%d}]", tmv.tm_hour, tmv.tm_min);
    else snprintf(args, sizeof args, "[{}]");
    char *user = strdup(id);
    /* a data-only theme has no worker: the call is refused, nothing to do */
    if (!user || evo_plugins_call(id, "theme", args, on_theme, user) != 0) free(user);
}

int evo_plugin_theme_asset(const char *key, char **out, size_t *len)
{
    if (!key || !out) return 0;
    const char *id = evo_theme_plugin_id(evo_theme_index());
    if (!id) return 0;
    return evo_plugins_read_file(id, key, out, len, THEME_ASSET_MAX) == 0;
}
