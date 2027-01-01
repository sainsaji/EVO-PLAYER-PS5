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
    double    pos, dur;
    long long last_progress;
    char      title[256];
    char      path[768];
    char      provider[64];
    char      item_id[256];
} s;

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
    cJSON_AddStringToObject(o, "title", s.title[0] ? s.title : file);
    cJSON_AddStringToObject(o, "file", file);
    cJSON_AddStringToObject(o, "path", s.path);
    cJSON_AddStringToObject(o, "provider", s.provider);
    cJSON_AddStringToObject(o, "item_id", s.item_id);
    cJSON_AddItemToObject(o, "live", cJSON_CreateBool(s.live));
    cJSON_AddNumberToObject(o, "position", (double)(long long)(s.pos * 10.0) / 10.0);
    cJSON_AddNumberToObject(o, "duration", (double)(long long)(s.dur * 10.0) / 10.0);
    cJSON_AddItemToObject(o, "paused", cJSON_CreateBool(s.paused));
    cJSON_AddItemToObject(o, "finished", cJSON_CreateBool(s.finished));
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

static void stop_current(void)
{
    if (!s.finished && !s.live && s.dur > 0.0 && s.pos >= s.dur - FINISH_SLACK_S) {
        s.finished = 1;
        emit("on_finished", "playback_finished");
    }
    emit("on_stop", "playback_stopped");
    s.active = 0;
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
        s.last_progress = now_ms;
        emit("on_start", "playback_started");
        return;
    }

    s.pos = pb->position;
    if (pb->duration > 0.0) s.dur = pb->duration;
    if (pb->title && pb->title[0]) copy(s.title, sizeof s.title, pb->title);

    const int paused = pb->paused ? 1 : 0;
    if (paused != s.paused) {
        s.paused = paused;
        s.last_progress = now_ms;
        emit(paused ? "on_pause" : "on_resume", paused ? "playback_paused" : "playback_resumed");
    } else if (!paused && !s.finished && now_ms - s.last_progress >= PROGRESS_MS) {
        s.last_progress = now_ms;
        emit("on_progress", NULL);
    }
    if (pb->eof && !s.finished && !s.live) {
        s.finished = 1;
        emit("on_finished", "playback_finished");
    }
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
