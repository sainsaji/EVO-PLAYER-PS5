/*
 * evo_plugin_skip - the `skip` plugin kind (#398).
 *
 * When a file starts (and its duration is known) the playback watcher calls
 * evo_plugin_skip_begin(); every running `skip` plugin gets markers(media) on
 * its worker. Each answer comes back on the main thread in evo_plugins_poll(),
 * is read into intro / credits marks and added to the current file's list.
 * The player polls evo_plugin_skip_get() once a frame and feeds the skip
 * button (#219) with it; nothing here ever waits on a plugin.
 */
#include "evo_plugin.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

#define TO_END 1e9

static evo_plugin_call_kind_fn g_call = evo_plugins_call_kind;

static struct {
    unsigned               ask;     /* which file the answers must belong to */
    unsigned               gen;     /* bumped on every change of the list */
    double                 dur;
    int                    count;
    evo_plugin_skip_mark_t marks[EVO_PLUGIN_SKIP_MAX];
    char                   owner[768];   /* #401: the media table's path: whose marks these are */
} s;

typedef struct {
    unsigned ask;
    int      pending;               /* answers still to come; freed at 0 */
} ask_ctx_t;

static int kind_of(const char *k)
{
    if (!k) return 0;
    static const char *const intro[] = {"intro", "recap", "opening"};
    static const char *const outro[] = {"credits", "outro", "ending"};
    for (size_t i = 0; i < sizeof intro / sizeof *intro; ++i)
        if (strcmp(k, intro[i]) == 0) return 1;
    for (size_t i = 0; i < sizeof outro / sizeof *outro; ++i)
        if (strcmp(k, outro[i]) == 0) return 2;
    return 0;
}

static int num(const cJSON *o, const char *name, double *v)
{
    const cJSON *n = cJSON_GetObjectItemCaseSensitive(o, name);
    if (!cJSON_IsNumber(n) || !isfinite(n->valuedouble)) return 0;
    *v = n->valuedouble;
    return 1;
}

int evo_plugin_skip_parse(const char *json, double duration, evo_plugin_skip_mark_t *out, int max)
{
    if (!json || !out || max <= 0) return 0;
    cJSON *root = cJSON_Parse(json);
    if (!cJSON_IsArray(root)) {     /* nil, {} (an empty Lua table) or junk: no marks */
        cJSON_Delete(root);
        return 0;
    }
    const int known = duration > 0.0;
    int n = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, root) {
        if (n >= max) break;
        if (!cJSON_IsObject(it)) continue;
        const int kind = kind_of(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(it, "kind")));
        double a, b;
        if (!kind || !num(it, "start", &a)) continue;
        if (a < 0.0) {              /* from the end: start = -90 is the last 90 s */
            if (!known) continue;
            a += duration;
            if (a < 0.0) a = 0.0;
        }
        if (!num(it, "stop", &b) && !num(it, "end", &b)) b = known ? duration : TO_END;
        if (known && b > duration) b = duration;
        if (b - a < 1.0) continue;  /* the button needs a stretch to show in */
        out[n].kind = kind;
        out[n].start_sec = a;
        out[n].end_sec = b;
        ++n;
    }
    cJSON_Delete(root);
    return n;
}

static void on_markers(int ok, const char *json, const char *err, void *user)
{
    ask_ctx_t *c = (ask_ctx_t *)user;
    (void)err;                      /* "no function markers" and errors alike: no marks */
    if (ok && c->ask == s.ask && s.count < EVO_PLUGIN_SKIP_MAX) {
        evo_plugin_skip_mark_t got_m[EVO_PLUGIN_SKIP_MAX];
        const int got = evo_plugin_skip_parse(json, s.dur, got_m, EVO_PLUGIN_SKIP_MAX - s.count);
        int added = 0;
        for (int i = 0; i < got; ++i) {
            /* #401: two plugins marking the same intro (e.g. AniSkip and the
             * chapter titles): the first answer wins */
            int dup = 0;
            for (int k = 0; k < s.count && !dup; ++k)
                dup = s.marks[k].kind == got_m[i].kind && got_m[i].start_sec < s.marks[k].end_sec &&
                      s.marks[k].start_sec < got_m[i].end_sec;
            if (!dup && s.count < EVO_PLUGIN_SKIP_MAX) { s.marks[s.count++] = got_m[i]; ++added; }
        }
        if (added) ++s.gen;
    }
    if (--c->pending <= 0) free(c);
}

void evo_plugin_skip_clear(void)
{
    ++s.ask;
    if (s.count) ++s.gen;
    s.count = 0;
    s.owner[0] = 0;
}

const char *evo_plugin_skip_owner(void) { return s.owner; }

void evo_plugin_skip_begin(const char *media_json, double duration)
{
    evo_plugin_skip_clear();
    s.dur = duration;
    if (!media_json) return;
    cJSON *mj = cJSON_Parse(media_json);
    const cJSON *path = cJSON_IsObject(mj) ? cJSON_GetObjectItemCaseSensitive(mj, "path") : NULL;
    snprintf(s.owner, sizeof s.owner, "%s", cJSON_IsString(path) && path->valuestring ? path->valuestring : "");
    cJSON_Delete(mj);
    ++s.gen;                               /* a new owner is a change */
    ask_ctx_t *c = (ask_ctx_t *)calloc(1, sizeof *c);
    const size_t cap = strlen(media_json) + 3;
    char *args = (char *)malloc(cap);
    if (c && args) {
        snprintf(args, cap, "[%s]", media_json);
        c->ask = s.ask;
        /* Real answers only come later, in evo_plugins_poll(); a test sink may
         * answer inside g_call. Start high so neither frees c early, then
         * take off the calls that were never queued. */
        c->pending = 1 << 20;
        const int n = g_call("skip", "markers", args, on_markers, c);
        c->pending -= (1 << 20) - n;
        if (c->pending <= 0) free(c);
    } else {
        free(c);
    }
    free(args);
}

int evo_plugin_skip_get(evo_plugin_skip_mark_t *out, int max, unsigned *gen)
{
    if (gen) *gen = s.gen;
    const int n = s.count < max ? s.count : max;
    if (out && n > 0) memcpy(out, s.marks, (size_t)n * sizeof *out);
    return n;
}

void evo_plugin_skip_set_sink_for_test(evo_plugin_call_kind_fn fn)
{
    g_call = fn ? fn : evo_plugins_call_kind;
    memset(&s, 0, sizeof s);
}
