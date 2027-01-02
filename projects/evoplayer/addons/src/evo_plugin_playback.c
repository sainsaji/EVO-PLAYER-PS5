/*
 * evo_plugin_playback - the `playback` plugin kind (#398): the tables in and
 * out of actions(media), action(id, media) and on_tick(media).
 *
 * actions() fills the player menu (hold Options in the player); action()
 * runs when a row is picked; on_tick() runs every few seconds while a file
 * plays. action() and on_tick() may return player commands, which
 * PlayerScreen.cpp carries out.
 */
#include "evo_plugin.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

static void copy_str(char *dst, size_t cap, const cJSON *o, const char *name)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, name);
    if (cJSON_IsString(v) && v->valuestring) snprintf(dst, cap, "%s", v->valuestring);
    else if (cJSON_IsNumber(v)) snprintf(dst, cap, "%.15g", v->valuedouble);
}

int evo_plugin_actions_parse(const char *json, evo_plugin_action_t *out, int max)
{
    if (!json || !out || max <= 0) return 0;
    cJSON *root = cJSON_Parse(json);
    if (!cJSON_IsArray(root)) {
        cJSON_Delete(root);
        return 0;
    }
    int n = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, root) {
        if (n >= max) break;
        if (!cJSON_IsObject(it)) continue;
        evo_plugin_action_t *a = &out[n];
        memset(a, 0, sizeof *a);
        copy_str(a->id, sizeof a->id, it, "id");
        copy_str(a->label, sizeof a->label, it, "label");
        if (!a->id[0] || !a->label[0]) continue;
        copy_str(a->detail, sizeof a->detail, it, "detail");
        ++n;
    }
    cJSON_Delete(root);
    return n;
}

static int num(const cJSON *o, const char *name, double *v)
{
    const cJSON *n = cJSON_GetObjectItemCaseSensitive(o, name);
    if (!cJSON_IsNumber(n) || !isfinite(n->valuedouble)) return 0;
    *v = n->valuedouble;
    return 1;
}

int evo_plugin_cmds_parse(const char *json, evo_plugin_cmds_t *c)
{
    if (!c) return 0;
    memset(c, 0, sizeof *c);
    if (!json) return 0;
    cJSON *root = cJSON_Parse(json);
    if (!cJSON_IsObject(root)) {            /* nil or anything else: nothing to do */
        cJSON_Delete(root);
        return 0;
    }
    const cJSON *p = cJSON_GetObjectItemCaseSensitive(root, "pause");
    if (cJSON_IsBool(p)) {
        c->set_pause = 1;
        c->pause = cJSON_IsTrue(p);
    }
    c->stop = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "stop"));
    c->next = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "next"));
    c->previous = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "previous"));
    double v;
    if (num(root, "seek", &v) && v >= 0.0) { c->set_seek = 1; c->seek = v; }
    if (num(root, "seek_by", &v)) { c->set_seek_by = 1; c->seek_by = v; }
    cJSON_Delete(root);
    return c->set_pause || c->stop || c->next || c->previous || c->set_seek || c->set_seek_by;
}
