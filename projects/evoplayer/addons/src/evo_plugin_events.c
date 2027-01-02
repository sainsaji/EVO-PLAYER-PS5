/*
 * evo_plugin_events.c - #398 scrobbler and events hooks.
 *
 * EVO hands over the playback state once a frame (evo_plugin_events_tick);
 * this file remembers the last state and turns each change into plugin calls:
 *
 *   kind "scrobbler": on_start(media), on_pause(media), on_resume(media),
 *                     on_progress(media) every 10 s while playing,
 *                     on_finished(media) when the end is reached,
 *                     on_stop(media) always last (media.finished says which).
 *   kind "events":    on_event(name, media) with name playback_started /
 *                     playback_paused / playback_resumed / playback_finished /
 *                     playback_stopped, and on_event("app_started", {version}).
 *
 * Calls are queued with evo_plugins_notify() and never waited on. The media
 * table is documented in docs/plugins/hooks.md.
 */
#include "evo_plugin.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

#define PROGRESS_MS 10000
/* A stop this close to the end counts as finished (credits skipped). */
#define FINISH_SLACK_S 5.0

static evo_plugin_notify_fn g_sink = evo_plugins_notify;
static int g_test_sink;

static struct {
    int       active, paused, finished, live;
    int       skip_asked;   /* markers() asked for this file (#398 skip) */
    int       meta_asked;   /* lookup() asked for this file (#398 metadata) */
    int       start_pending;  /* on_start held for the metadata answer */
    long long start_ms;
    double    pos, dur;
    long long last_progress;
    char      title[256];
    char      path[768];
    char      provider[64];
    char      item_id[256];
    int       nch;                 /* #401 chapters */
    double    ch_start[64];
    char      ch_title[64][96];
} s;

static void take_chapters(const evo_plugin_playback_t *pb)
{
    int n = pb->chapter_count > 0 && pb->chapter_starts ? pb->chapter_count : 0;
    if (n > 64) n = 64;
    s.nch = n;
    for (int i = 0; i < n; ++i) {
        s.ch_start[i] = pb->chapter_starts[i];
        snprintf(s.ch_title[i], sizeof s.ch_title[i], "%s",
                 pb->chapter_titles && pb->chapter_titles[i] ? pb->chapter_titles[i] : "");
    }
}

static void copy(char *dst, size_t cap, const char *src)
{
    snprintf(dst, cap, "%s", src ? src : "");
}

/* "dir/Movie (2020).mkv?x=1" -> "Movie (2020).mkv" */
static void base_name(const char *path, char *out, size_t cap)
{
    const char *b = strrchr(path, '/');
    b = b ? b + 1 : path;
    size_t n = strcspn(b, "?#");
    if (n >= cap) n = cap - 1;
    memcpy(out, b, n);
    out[n] = 0;
}

static cJSON *media_json(void)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    char file[256];
    base_name(s.path, file, sizeof file);
    /* a metadata plugin's answer for this file, when there is one */
    evo_plugin_meta_t mt;
    const int have = evo_plugin_meta_get(&mt, NULL);
    const char *title = have && mt.title[0] ? mt.title : s.title[0] ? s.title : file;
    cJSON_AddStringToObject(o, "title", title);
    cJSON_AddStringToObject(o, "file", file);
    cJSON_AddStringToObject(o, "path", s.path);
    cJSON_AddStringToObject(o, "provider", s.provider);
    cJSON_AddStringToObject(o, "item_id", s.item_id);
    cJSON_AddItemToObject(o, "live", cJSON_CreateBool(s.live));
    cJSON_AddNumberToObject(o, "position", (double)(long long)(s.pos * 10.0) / 10.0);
    cJSON_AddNumberToObject(o, "duration", (double)(long long)(s.dur * 10.0) / 10.0);
    cJSON_AddItemToObject(o, "paused", cJSON_CreateBool(s.paused));
    cJSON_AddItemToObject(o, "finished", cJSON_CreateBool(s.finished));
    if (s.nch > 0) {
        cJSON *a = cJSON_CreateArray();
        if (a) cJSON_AddItemToObject(o, "chapters", a);
        for (int i = 0; a && i < s.nch; ++i) {
            cJSON *c = cJSON_CreateObject();
            if (!c) break;
            cJSON_AddStringToObject(c, "title", s.ch_title[i]);
            cJSON_AddNumberToObject(c, "start", (double)(long long)(s.ch_start[i] * 1000.0) / 1000.0);
            cJSON_AddItemToArray(a, c);
        }
    }
    if (have) {
        if (mt.show[0]) cJSON_AddStringToObject(o, "show", mt.show);
        if (mt.year) cJSON_AddNumberToObject(o, "year", mt.year);
        if (mt.season) cJSON_AddNumberToObject(o, "season", mt.season);
        if (mt.episode) cJSON_AddNumberToObject(o, "episode", mt.episode);
        if (mt.imdb[0]) cJSON_AddStringToObject(o, "imdb", mt.imdb);
    }
    return o;
}

static void send_args(const char *kind, const char *fn, cJSON *args)
{
    char *txt = args ? cJSON_PrintUnformatted(args) : NULL;
    if (txt) g_sink(kind, fn, txt);
    free(txt);
}

/* fn to scrobblers, event (may be NULL) to events plugins. */
static void emit(const char *fn, const char *event)
{
    const int scrob = g_test_sink || evo_plugins_has_kind("scrobbler");
    const int evts = event && (g_test_sink || evo_plugins_has_kind("events"));
    if (!scrob && !evts) return;
    cJSON *m = media_json();
    char *mt = m ? cJSON_PrintUnformatted(m) : NULL;
    cJSON_Delete(m);
    if (!mt) return;
    /* event names are fixed identifiers: no escaping needed */
    const size_t cap = strlen(mt) + 64;
    char *args = (char *)malloc(cap);
    if (args) {
        if (scrob) {
            snprintf(args, cap, "[%s]", mt);
            g_sink("scrobbler", fn, args);
        }
        if (evts) {
            snprintf(args, cap, "[\"%s\",%s]", event, mt);
            g_sink("events", "on_event", args);
        }
        free(args);
    }
    free(mt);
}

/* Metadata answers take a moment; on_start waits for one up to this long, so
 * a scrobbler's first call already knows the show and episode. */
#define META_WAIT_MS 3000

static void flush_start(void)
{
    if (!s.start_pending) return;
    s.start_pending = 0;
    emit("on_start", "playback_started");
}

static void stop_current(void)
{
    flush_start();
    if (!s.finished && !s.live && s.dur > 0.0 && s.pos >= s.dur - FINISH_SLACK_S) {
        s.finished = 1;
        emit("on_finished", "playback_finished");
    }
    emit("on_stop", "playback_stopped");
    s.active = 0;
    evo_plugin_skip_clear();
    evo_plugin_meta_clear();
}

/* metadata plugins: once per file that is not a media-server item (those
 * come with the server's own metadata). */
static void ask_meta(void)
{
    if (s.meta_asked || s.provider[0]) return;
    if (!g_test_sink && !evo_plugins_has_kind("metadata")) return;
    s.meta_asked = 1;
    cJSON *m = media_json();
    char *mt = m ? cJSON_PrintUnformatted(m) : NULL;
    cJSON_Delete(m);
    s.start_pending = evo_plugin_meta_begin(mt) > 0;
    free(mt);
}

/* skip plugins: once per file, when its length is known (a plugin may mark the
 * credits as the last 90 s). Never for a live stream. */
static void ask_skip(void)
{
    if (s.skip_asked || s.live || s.dur <= 0.0) return;
    if (!g_test_sink && !evo_plugins_has_kind("skip")) return;
    s.skip_asked = 1;
    cJSON *m = media_json();
    char *mt = m ? cJSON_PrintUnformatted(m) : NULL;
    cJSON_Delete(m);
    evo_plugin_skip_begin(mt, s.dur);
    free(mt);
}

void evo_plugin_events_tick(const evo_plugin_playback_t *pb, long long now_ms)
{
    if (!pb || !pb->active) {
        if (s.active) stop_current();
        return;
    }
    const char *path = pb->path ? pb->path : "";
    if (s.active && strcmp(path, s.path) != 0) stop_current();   /* next file */

    if (!s.active) {
        s.active = 1;
        s.paused = pb->paused ? 1 : 0;
        s.finished = 0;
        s.live = pb->live ? 1 : 0;
        s.pos = pb->position;
        s.dur = pb->duration > 0.0 ? pb->duration : 0.0;
        copy(s.title, sizeof s.title, pb->title);
        copy(s.path, sizeof s.path, path);
        copy(s.provider, sizeof s.provider, pb->provider);
        copy(s.item_id, sizeof s.item_id, pb->item_id);
        take_chapters(pb);
        s.last_progress = now_ms;
        s.skip_asked = 0;
        s.meta_asked = 0;
        evo_plugin_meta_clear();   /* before on_start: the old file's answer must not leak in */
        s.start_pending = 0;
        s.start_ms = now_ms;
        ask_meta();                /* may hold on_start for its answer */
        if (!s.start_pending) emit("on_start", "playback_started");
        ask_skip();
        return;
    }
    if (s.start_pending && (evo_plugin_meta_get(NULL, NULL) || now_ms - s.start_ms >= META_WAIT_MS))
        flush_start();

    s.pos = pb->position;
    if (pb->duration > 0.0) s.dur = pb->duration;
    if (pb->title && pb->title[0]) copy(s.title, sizeof s.title, pb->title);
    if (!s.skip_asked && pb->chapter_count != s.nch) take_chapters(pb);   /* probed after the first frame */
    ask_skip();

    const int paused = pb->paused ? 1 : 0;
    if (paused != s.paused) {
        flush_start();
        s.paused = paused;
        s.last_progress = now_ms;
        emit(paused ? "on_pause" : "on_resume", paused ? "playback_paused" : "playback_resumed");
    } else if (!paused && !s.finished && now_ms - s.last_progress >= PROGRESS_MS) {
        s.last_progress = now_ms;
        emit("on_progress", NULL);
    }
    if (pb->eof && !s.finished && !s.live) {
        flush_start();
        s.finished = 1;
        emit("on_finished", "playback_finished");
    }
}

char *evo_plugin_media_json_now(void)
{
    if (!s.active) return NULL;
    cJSON *m = media_json();
    char *txt = m ? cJSON_PrintUnformatted(m) : NULL;
    cJSON_Delete(m);
    return txt;
}

void evo_plugin_events_app_started(const char *evo_version)
{
    if (!g_test_sink && !evo_plugins_has_kind("events")) return;
    cJSON *a = cJSON_CreateArray();
    cJSON *d = cJSON_CreateObject();
    if (!a || !d) { cJSON_Delete(a); cJSON_Delete(d); return; }
    cJSON_AddStringToObject(d, "version", evo_version ? evo_version : "");
    cJSON_AddItemToArray(a, cJSON_CreateString("app_started"));
    cJSON_AddItemToArray(a, d);
    send_args("events", "on_event", a);
    cJSON_Delete(a);
}

void evo_plugin_events_set_sink_for_test(evo_plugin_notify_fn fn)
{
    g_sink = fn ? fn : evo_plugins_notify;
    g_test_sink = fn != NULL;
    memset(&s, 0, sizeof s);
}
