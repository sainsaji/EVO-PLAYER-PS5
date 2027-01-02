/*
 * evo_plugin_source - the `source` plugin kind (#398): a Lua plugin shown as
 * a provider, so the shared provider screens (shelves, search, detail, the
 * player) work for it unchanged.
 *
 * The provider vtable has no `self` argument, so each plugin gets one of a
 * few static slots whose functions know their slot number. A slot keeps its
 * vtable for the life of the process: after the plugin stops, a screen that
 * still holds the pointer just gets refused calls.
 *
 * Lua side:
 *   list(parent_id, page)   -> {items = {...}, more = bool} or a plain list
 *   search(query, page)     -> the same
 *   resolve(item_id)        -> "https://..." | {url, label, headers, ...} | a list of those
 */
#include "evo_plugin.h"
#include "evo_provider.h"
#include "evo_plugin_source.h"
#include "evo_provider_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

/* ---- Lua tables -> provider data --------------------------------------- */

static void copy_str(char *dst, size_t cap, const cJSON *o, const char *name)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, name);
    if (cJSON_IsString(v) && v->valuestring) {
        snprintf(dst, cap, "%s", v->valuestring);
    } else if (cJSON_IsNumber(v)) {
        snprintf(dst, cap, "%.15g", v->valuedouble);
    }
}

static void copy_first(char *dst, size_t cap, const cJSON *o, const char *a, const char *b)
{
    copy_str(dst, cap, o, a);
    if (!dst[0] && b) copy_str(dst, cap, o, b);
}

static int flag(const cJSON *o, const char *name)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, name);
    return cJSON_IsTrue(v) || (cJSON_IsNumber(v) && v->valuedouble != 0);
}

static double num(const cJSON *o, const char *name)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, name);
    return cJSON_IsNumber(v) ? v->valuedouble : 0.0;
}

static int http_url(const char *u)
{
    return strncmp(u, "http://", 7) == 0 || strncmp(u, "https://", 8) == 0;
}

int evo_plugin_source_items(const char *json, const char *parent, evo_provider_item_t *out, int max,
                            int *has_more)
{
    if (has_more) *has_more = 0;
    if (!json || !out || max <= 0) return 0;
    cJSON *root = cJSON_Parse(json);
    if (!root) return 0;
    const cJSON *list = root;
    if (cJSON_IsObject(root)) {
        list = cJSON_GetObjectItemCaseSensitive(root, "items");
        if (has_more) *has_more = flag(root, "more");
    }
    int n = 0;
    const cJSON *it;
    if (cJSON_IsArray(list)) {
        cJSON_ArrayForEach(it, list) {
            if (n >= max) break;
            if (!cJSON_IsObject(it)) continue;
            evo_provider_item_t *r = &out[n];
            memset(r, 0, sizeof *r);
            copy_str(r->id, sizeof r->id, it, "id");
            copy_first(r->title, sizeof r->title, it, "title", "name");
            if (!r->id[0] || !r->title[0]) continue;      /* nothing to open or show */
            snprintf(r->parent_id, sizeof r->parent_id, "%s", parent ? parent : "");
            copy_str(r->subtitle, sizeof r->subtitle, it, "subtitle");
            copy_first(r->overview, sizeof r->overview, it, "overview", "plot");
            char art[EVO_PROVIDER_MAX_ART_URL] = {0};
            copy_first(art, sizeof art, it, "poster", "art");
            if (http_url(art)) snprintf(r->art_url, sizeof r->art_url, "%s", art);
            art[0] = 0;
            copy_str(art, sizeof art, it, "backdrop");
            if (http_url(art)) snprintf(r->backdrop_url, sizeof r->backdrop_url, "%s", art);
            art[0] = 0;
            copy_str(art, sizeof art, it, "logo");
            if (http_url(art)) snprintf(r->logo_url, sizeof r->logo_url, "%s", art);
            copy_str(r->rating, sizeof r->rating, it, "rating");
            copy_str(r->facts, sizeof r->facts, it, "facts");
            const double d = num(it, "duration");
            r->duration_sec = d > 0 ? (int64_t)d : 0;
            r->is_folder = flag(it, "folder");
            r->is_live = flag(it, "live");
            char kind[16] = {0};
            copy_str(kind, sizeof kind, it, "kind");
            if (r->is_folder || strcmp(kind, "folder") == 0) {
                r->is_folder = 1;
                r->kind = EVO_MEDIA_FOLDER;
            } else if (strcmp(kind, "audio") == 0) {
                r->kind = EVO_MEDIA_AUDIO;
            } else if (r->is_live || strcmp(kind, "channel") == 0) {
                r->is_live = 1;
                r->kind = EVO_MEDIA_STREAM;
            } else {
                r->kind = EVO_MEDIA_VIDEO;
            }
            if (r->is_folder || r->is_live) r->duration_sec = 0;
            ++n;
        }
    }
    cJSON_Delete(root);
    return n;
}

static int one_stream(const cJSON *s, evo_stream_choice_t *c)
{
    memset(c, 0, sizeof *c);
    if (cJSON_IsString(s)) {
        if (!s->valuestring || !http_url(s->valuestring)) return 0;
        snprintf(c->url, sizeof c->url, "%s", s->valuestring);
        snprintf(c->label, sizeof c->label, "Direct");
        return 1;
    }
    if (!cJSON_IsObject(s)) return 0;
    copy_str(c->url, sizeof c->url, s, "url");
    if (!http_url(c->url)) return 0;
    copy_str(c->label, sizeof c->label, s, "label");
    if (!c->label[0]) snprintf(c->label, sizeof c->label, "Direct");
    copy_str(c->container, sizeof c->container, s, "container");
    copy_str(c->video_range, sizeof c->video_range, s, "range");
    c->width = (int)num(s, "width");
    c->height = (int)num(s, "height");
    c->is_live = flag(s, "live");
    char sub[sizeof c->sub_url] = {0};
    copy_str(sub, sizeof sub, s, "subtitle");
    if (http_url(sub)) snprintf(c->sub_url, sizeof c->sub_url, "%s", sub);
    const cJSON *h = cJSON_GetObjectItemCaseSensitive(s, "headers");
    const cJSON *kv;
    size_t used = 0;
    if (cJSON_IsObject(h)) {
        cJSON_ArrayForEach(kv, h) {
            if (!cJSON_IsString(kv) || !kv->string || !kv->valuestring) continue;
            /* a header name or value with a line break would smuggle another header */
            if (strpbrk(kv->string, "\r\n:") || strpbrk(kv->valuestring, "\r\n")) continue;
            const int w = snprintf(c->headers + used, sizeof c->headers - used, "%s: %s\r\n",
                                   kv->string, kv->valuestring);
            if (w < 0 || (size_t)w >= sizeof c->headers - used) {
                c->headers[used] = 0;                 /* did not fit: leave it out */
                break;
            }
            used += (size_t)w;
        }
    }
    return 1;
}

int evo_plugin_source_streams(const char *json, evo_stream_choice_t *out, int max)
{
    if (!json || !out || max <= 0) return 0;
    cJSON *root = cJSON_Parse(json);
    if (!root) return 0;
    int n = 0;
    if (cJSON_IsArray(root)) {
        const cJSON *s;
        cJSON_ArrayForEach(s, root) {
            if (n >= max) break;
            n += one_stream(s, &out[n]);
        }
    } else {
        n = one_stream(root, &out[0]);
    }
    cJSON_Delete(root);
    return n;
}

void evo_plugin_source_provider_id(const char *plugin_id, char *out, size_t cap)
{
    size_t o = 0;
    for (const char *p = plugin_id ? plugin_id : ""; *p && o + 1 < cap && o + 1 < EVO_PROVIDER_MAX_ID; ++p) {
        char c = *p;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) c = '-';
        out[o++] = c;
    }
    while (o > 0 && (out[o - 1] == '-' || out[o - 1] == '_')) --o;
    out[o] = 0;
}

/* ---- the slots ----------------------------------------------------------- */

#define SLOTS 8
#define MAX_ITEMS 200
#define MAX_STREAMS 16

typedef struct {
    int  used, active, refused;   /* refused: the registry said no (id taken); not retried */
    char plugin[EVO_PLUGIN_ID_MAX];
    char pid[EVO_PROVIDER_MAX_ID];
    char name[64];
    evo_provider_t vt;
} slot_t;
static slot_t g_slots[SLOTS];

typedef struct {
    evo_provider_items_cb   items_cb;
    evo_provider_resolve_cb resolve_cb;
    void *ud;
    int   slot;
    char  parent[EVO_PROVIDER_MAX_ITEM_ID];
} call_t;

static void on_items(int ok, const char *json, const char *err, void *user)
{
    call_t *c = (call_t *)user;
    evo_provider_item_t *items = NULL;
    int n = 0, more = 0;
    if (ok) {
        items = (evo_provider_item_t *)calloc(MAX_ITEMS, sizeof *items);
        if (items) n = evo_plugin_source_items(json, c->parent, items, MAX_ITEMS, &more);
    } else {
        PROV_WARN("plugin source %s: %s", g_slots[c->slot].plugin, err ? err : "failed");
    }
    c->items_cb(ok && items, items, n, more, c->ud);
    free(items);
    free(c);
}

static void on_streams(int ok, const char *json, const char *err, void *user)
{
    call_t *c = (call_t *)user;
    evo_stream_choice_t *ch = NULL;
    int n = 0;
    if (ok) {
        ch = (evo_stream_choice_t *)calloc(MAX_STREAMS, sizeof *ch);
        if (ch) n = evo_plugin_source_streams(json, ch, MAX_STREAMS);
        /* the stream and its subtitle obey the plugin's network permissions,
         * like its own evo.http: a URL can carry data out as well as in */
        int kept = 0;
        for (int i = 0; i < n; ++i) {
            if (!evo_plugins_url_allowed(g_slots[c->slot].plugin, ch[i].url)) {
                PROV_WARN("plugin source %s: stream host not in its permissions", g_slots[c->slot].plugin);
                continue;
            }
            if (ch[i].sub_url[0] && !evo_plugins_url_allowed(g_slots[c->slot].plugin, ch[i].sub_url))
                ch[i].sub_url[0] = 0;
            if (kept != i) ch[kept] = ch[i];
            ++kept;
        }
        n = kept;
    } else {
        PROV_WARN("plugin source %s resolve: %s", g_slots[c->slot].plugin, err ? err : "failed");
    }
    c->resolve_cb(n > 0, ch, n, c->ud);
    free(ch);
    free(c);
}

/* fn(key, page) on the slot's plugin; -1 (and no callback) when it is not running. */
static int do_list(int slot, const char *fn, const char *key, int page, evo_provider_items_cb cb, void *ud)
{
    if (!g_slots[slot].active || !cb) return -1;
    call_t *c = (call_t *)calloc(1, sizeof *c);
    cJSON *a = cJSON_CreateArray();
    char *args = NULL;
    if (c && a) {
        cJSON_AddItemToArray(a, cJSON_CreateString(key ? key : ""));
        cJSON_AddItemToArray(a, cJSON_CreateNumber(page));
        args = cJSON_PrintUnformatted(a);
    }
    cJSON_Delete(a);
    if (!c || !args) { free(c); free(args); return -1; }
    c->items_cb = cb;
    c->ud = ud;
    c->slot = slot;
    snprintf(c->parent, sizeof c->parent, "%s", key ? key : "");
    const int rc = evo_plugins_call(g_slots[slot].plugin, fn, args, on_items, c);
    free(args);
    if (rc != 0) { free(c); return -1; }
    return 0;
}

static int do_resolve(int slot, const char *item_id, evo_provider_resolve_cb cb, void *ud)
{
    if (!g_slots[slot].active || !cb) return -1;
    call_t *c = (call_t *)calloc(1, sizeof *c);
    cJSON *a = cJSON_CreateArray();
    char *args = NULL;
    if (c && a) {
        cJSON_AddItemToArray(a, cJSON_CreateString(item_id ? item_id : ""));
        args = cJSON_PrintUnformatted(a);
    }
    cJSON_Delete(a);
    if (!c || !args) { free(c); free(args); return -1; }
    c->resolve_cb = cb;
    c->ud = ud;
    c->slot = slot;
    const int rc = evo_plugins_call(g_slots[slot].plugin, "resolve", args, on_streams, c);
    free(args);
    if (rc != 0) { free(c); return -1; }
    return 0;
}

static int  slot_init(void) { return 0; }
static void slot_shutdown(void) {}
static int  slot_configured(void) { return 1; }

#define SLOT_FNS(n)                                                                         \
    static int list_##n(const char *p, int pg, evo_provider_items_cb cb, void *ud)          \
    { return do_list(n, "list", p, pg, cb, ud); }                                           \
    static int search_##n(const char *q, int pg, evo_provider_items_cb cb, void *ud)        \
    { return do_list(n, "search", q, pg, cb, ud); }                                         \
    static int resolve_##n(const char *id, evo_provider_resolve_cb cb, void *ud)            \
    { return do_resolve(n, id, cb, ud); }
SLOT_FNS(0) SLOT_FNS(1) SLOT_FNS(2) SLOT_FNS(3) SLOT_FNS(4) SLOT_FNS(5) SLOT_FNS(6) SLOT_FNS(7)

typedef int (*list_fn)(const char *, int, evo_provider_items_cb, void *);
typedef int (*resolve_fn)(const char *, evo_provider_resolve_cb, void *);
static const list_fn kList[SLOTS] = {list_0, list_1, list_2, list_3, list_4, list_5, list_6, list_7};
static const list_fn kSearch[SLOTS] = {search_0, search_1, search_2, search_3,
                                       search_4, search_5, search_6, search_7};
static const resolve_fn kResolve[SLOTS] = {resolve_0, resolve_1, resolve_2, resolve_3,
                                           resolve_4, resolve_5, resolve_6, resolve_7};

static void activate(int s, const char *id, const char *name)
{
    slot_t *sl = &g_slots[s];
    if (!sl->used) {
        memset(sl, 0, sizeof *sl);
        sl->used = 1;
        snprintf(sl->plugin, sizeof sl->plugin, "%s", id);
        evo_plugin_source_provider_id(id, sl->pid, sizeof sl->pid);
        sl->vt.id = sl->pid;
        sl->vt.name = sl->name;
        sl->vt.caps = EVO_PROVIDER_CAP_CATALOG | EVO_PROVIDER_CAP_SEARCH | EVO_PROVIDER_CAP_RESOLVE;
        sl->vt.api_version = EVO_PROVIDER_API_VERSION;
        sl->vt.init = slot_init;
        sl->vt.shutdown = slot_shutdown;
        sl->vt.is_configured = slot_configured;
        sl->vt.list_catalog = kList[s];
        sl->vt.search = kSearch[s];
        sl->vt.resolve = kResolve[s];
    }
    snprintf(sl->name, sizeof sl->name, "%s", name);
    sl->active = 1;
    if (evo_provider_register_dynamic(&sl->vt) != 0) {
        sl->active = 0;
        sl->refused = 1;
    }
}

void evo_plugin_source_sync(void)
{
    char ids[SLOTS][EVO_PLUGIN_ID_MAX], names[SLOTS][64];
    const int n = evo_plugins_list_kind("source", ids, names, SLOTS);
    /* stopped or turned off: leave the provider list */
    for (int s = 0; s < SLOTS; ++s) {
        if (!g_slots[s].active) continue;
        int still = 0;
        for (int i = 0; i < n && !still; ++i) still = strcmp(ids[i], g_slots[s].plugin) == 0;
        if (!still) {
            evo_provider_unregister_dynamic(g_slots[s].pid);
            g_slots[s].active = 0;
        }
    }
    /* new: the slot it had before, else a free one */
    for (int i = 0; i < n; ++i) {
        int s, have = -1, spare = -1;
        for (s = 0; s < SLOTS; ++s) {
            if (g_slots[s].used && strcmp(g_slots[s].plugin, ids[i]) == 0) have = s;
            else if (!g_slots[s].used && spare < 0) spare = s;
        }
        if (have >= 0 && (g_slots[have].active || g_slots[have].refused)) continue;
        s = have >= 0 ? have : spare;
        if (s < 0) continue;                               /* all slots taken this session */
        activate(s, ids[i], names[i]);
    }
}
