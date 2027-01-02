/*
 * evo_plugin_meta - the `metadata` plugin kind (#398). When a local or
 * network file (not a media-server item, which has its own metadata) starts,
 * the playback watcher asks every `metadata` plugin lookup(media). The first
 * useful answer wins for that file. The player shows its title line, and the
 * media table other plugins get carries its fields (show, year, season,
 * episode, imdb), which is what a scrobbler needs.
 */
#include "evo_plugin.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

static evo_plugin_call_kind_fn g_call = evo_plugins_call_kind;

static struct {
    unsigned          ask;
    unsigned          gen;
    int               have;
    evo_plugin_meta_t m;
} s;

typedef struct { unsigned ask; int pending; } meta_ctx_t;

static void copy_str(char *dst, size_t cap, const cJSON *o, const char *name)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, name);
    if (cJSON_IsString(v) && v->valuestring) snprintf(dst, cap, "%s", v->valuestring);
}

static int int_of(const cJSON *o, const char *name)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, name);
    if (cJSON_IsNumber(v) && isfinite(v->valuedouble) && v->valuedouble > 0 && v->valuedouble < 100000)
        return (int)v->valuedouble;
    if (cJSON_IsString(v) && v->valuestring) {
        const int n = atoi(v->valuestring);
        return n > 0 && n < 100000 ? n : 0;
    }
    return 0;
}

static int http_url(const char *u)
{
    return strncmp(u, "https://", 8) == 0 || strncmp(u, "http://", 7) == 0;
}

int evo_plugin_meta_parse(const char *json, evo_plugin_meta_t *m)
{
    if (!m) return 0;
    memset(m, 0, sizeof *m);
    if (!json) return 0;
    cJSON *root = cJSON_Parse(json);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return 0;
    }
    copy_str(m->title, sizeof m->title, root, "title");
    copy_str(m->show, sizeof m->show, root, "show");
    copy_str(m->plot, sizeof m->plot, root, "plot");
    copy_str(m->imdb, sizeof m->imdb, root, "imdb");
    copy_str(m->poster, sizeof m->poster, root, "poster");
    copy_str(m->backdrop, sizeof m->backdrop, root, "backdrop");
    if (!http_url(m->poster)) m->poster[0] = 0;
    if (!http_url(m->backdrop)) m->backdrop[0] = 0;
    m->year = int_of(root, "year");
    m->season = int_of(root, "season");
    m->episode = int_of(root, "episode");
    cJSON_Delete(root);
    return m->title[0] != 0 || m->show[0] != 0;   /* something to show */
}

static void on_lookup(int ok, const char *json, const char *err, void *user)
{
    meta_ctx_t *c = (meta_ctx_t *)user;
    (void)err;
    if (ok && c->ask == s.ask && !s.have) {
        evo_plugin_meta_t m;
        if (evo_plugin_meta_parse(json, &m)) {
            s.m = m;
            s.have = 1;
            ++s.gen;
        }
    }
    if (--c->pending <= 0) free(c);
}

void evo_plugin_meta_clear(void)
{
    ++s.ask;
    if (s.have) ++s.gen;
    s.have = 0;
}

int evo_plugin_meta_begin(const char *media_json)
{
    evo_plugin_meta_clear();
    if (!media_json) return 0;
    int asked = 0;
    meta_ctx_t *c = (meta_ctx_t *)calloc(1, sizeof *c);
    const size_t cap = strlen(media_json) + 3;
    char *args = (char *)malloc(cap);
    if (c && args) {
        snprintf(args, cap, "[%s]", media_json);
        c->ask = s.ask;
        c->pending = 1 << 20;            /* see evo_plugin_skip_begin */
        const int n = g_call("metadata", "lookup", args, on_lookup, c);
        asked = n;
        c->pending -= (1 << 20) - n;
        if (c->pending <= 0) free(c);
    } else {
        free(c);
    }
    free(args);
    return asked;
}

int evo_plugin_meta_get(evo_plugin_meta_t *out, unsigned *gen)
{
    if (gen) *gen = s.gen;
    if (!s.have) return 0;
    if (out) *out = s.m;
    return 1;
}

void evo_plugin_meta_set_sink_for_test(evo_plugin_call_kind_fn fn)
{
    g_call = fn ? fn : evo_plugins_call_kind;
    memset(&s, 0, sizeof s);
}
