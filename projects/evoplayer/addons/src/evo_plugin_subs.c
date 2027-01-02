/*
 * evo_plugin_subs - the `subtitles` plugin kind (#398): the Lua tables in and
 * out of search(media) and download(candidate). evo_websub.c asks the plugins
 * from its search and download workers and shows their rows in SEARCH ONLINE
 * next to the built-in sites.
 */
#include "evo_plugin.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

void evo_plugin_safe_path(const char *in, char *out, size_t cap)
{
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!in) return;
    const char *scheme = strstr(in, "://");
    if (!scheme) {                      /* a local path: as is */
        snprintf(out, cap, "%s", in);
        return;
    }
    const char *host = scheme + 3;
    const char *slash = strchr(host, '/');
    const char *at = strchr(host, '@');
    if (at && (!slash || at < slash)) host = at + 1;   /* drop user:password@ */
    snprintf(out, cap, "%.*s%s", (int)(scheme + 3 - in), in, host);
    out[strcspn(out, "?#")] = 0;        /* tokens ride in the query */
}

static void str_field(const cJSON *o, const char *const *names, char *out, size_t cap)
{
    out[0] = 0;
    for (; *names; ++names) {
        const char *v = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o, *names));
        if (v && v[0]) {
            snprintf(out, cap, "%s", v);
            return;
        }
        const cJSON *n = cJSON_GetObjectItemCaseSensitive(o, *names);
        if (cJSON_IsNumber(n)) {
            snprintf(out, cap, "%.0f", n->valuedouble);
            return;
        }
    }
}

char *evo_plugin_subs_media_json(const char *title, const char *query, int year, int season,
                                 int episode, const char *path, const char *moviehash)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    char safe[768];
    evo_plugin_safe_path(path, safe, sizeof safe);
    const char *b = strrchr(safe, '/');
    cJSON_AddStringToObject(o, "title", title ? title : "");
    cJSON_AddStringToObject(o, "query", query ? query : "");
    cJSON_AddNumberToObject(o, "year", year > 0 ? year : 0);
    cJSON_AddNumberToObject(o, "season", season > 0 ? season : 0);
    cJSON_AddNumberToObject(o, "episode", episode > 0 ? episode : 0);
    cJSON_AddStringToObject(o, "file", b ? b + 1 : safe);
    cJSON_AddStringToObject(o, "path", safe);
    cJSON_AddStringToObject(o, "moviehash", moviehash ? moviehash : "");
    char *txt = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return txt;
}

int evo_plugin_subs_parse(const char *json, evo_plugin_sub_cand_t *out, int max)
{
    if (!json || !out || max <= 0) return 0;
    cJSON *root = cJSON_Parse(json);
    if (!cJSON_IsArray(root)) {
        cJSON_Delete(root);
        return 0;
    }
    static const char *const kLabel[] = {"label", "name", "release", "title", NULL};
    static const char *const kLang[] = {"lang", "language", NULL};
    static const char *const kDetail[] = {"detail", "info", NULL};
    int n = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, root) {
        if (n >= max) break;
        if (!cJSON_IsObject(it)) continue;
        evo_plugin_sub_cand_t *c = &out[n];
        memset(c, 0, sizeof *c);
        str_field(it, kLabel, c->label, sizeof c->label);
        if (!c->label[0]) continue;      /* nothing to show on the row */
        str_field(it, kLang, c->lang, sizeof c->lang);
        str_field(it, kDetail, c->detail, sizeof c->detail);
        c->cand_json = cJSON_PrintUnformatted(it);
        if (!c->cand_json) continue;
        ++n;
    }
    cJSON_Delete(root);
    return n;
}

int evo_plugin_subs_download_parse(const char *json, char **text, size_t *len, char *url, size_t urlcap)
{
    if (text) *text = NULL;
    if (len) *len = 0;
    if (url && urlcap) url[0] = 0;
    if (!json) return 0;
    cJSON *root = cJSON_Parse(json);
    if (!root) return 0;
    const char *t = NULL, *u = NULL;
    if (cJSON_IsString(root)) {
        t = root->valuestring;
    } else if (cJSON_IsObject(root)) {
        t = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "text"));
        u = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "url"));
    }
    int kind = 0;
    if (t && t[0] && text) {
        *text = strdup(t);
        if (*text) {
            if (len) *len = strlen(t);
            kind = 1;
        }
    } else if (u && (strncmp(u, "http://", 7) == 0 || strncmp(u, "https://", 8) == 0) && url &&
               strlen(u) < urlcap) {
        snprintf(url, urlcap, "%s", u);
        kind = 2;
    }
    cJSON_Delete(root);
    return kind;
}
