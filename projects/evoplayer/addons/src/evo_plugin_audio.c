/*
 * evo_plugin_audio - the `audio` plugin kind (#402).
 *
 * A plugin lists presets; EVO's DSP (media/src/evo_audio_dsp.c) does the work.
 *
 *   function presets(media)
 *     return {
 *       {id = "night", label = "Night mode", detail = "Quiet loud scenes",
 *        night = 70, dialogue = 4},
 *       {id = "voice", label = "Clear voices", dialogue = 8, bass = -3},
 *     }
 *   end
 *
 * Fields: night 0..100, dialogue 0..12 dB, bass / mid / treble -12..12 dB.
 * The presets appear in the player menu (Options held); the pick is kept in
 * <plugins>/.audio (plugin id + preset id) and applied again at the next
 * start. A plugin switched off or removed takes its effect with it.
 */
#include "evo_plugin.h"
#include "evo_audio_dsp.h"
#include "evo_provider_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

static char     g_plugin[EVO_PLUGIN_ID_MAX];   /* whose preset is on, "" = none */
static char     g_preset[64];
static int      g_loaded;                      /* .audio read */
static int      g_restored;                    /* the saved pick was applied (or given up) */
static unsigned g_seen_rev;

static float fnum(const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsNumber(v) ? (float)v->valuedouble : 0.0f;
}

static void str(char *dst, size_t cap, const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    snprintf(dst, cap, "%s", cJSON_IsString(v) && v->valuestring ? v->valuestring : "");
}

int evo_plugin_audio_parse(const char *json, evo_plugin_audio_preset_t *out, int max)
{
    cJSON *j = json ? cJSON_Parse(json) : NULL;
    int n = 0;
    for (cJSON *it = cJSON_IsArray(j) ? j->child : NULL; it && n < max; it = it->next) {
        if (!cJSON_IsObject(it)) continue;
        evo_plugin_audio_preset_t *p = &out[n];
        memset(p, 0, sizeof *p);
        str(p->id, sizeof p->id, it, "id");
        str(p->label, sizeof p->label, it, "label");
        str(p->detail, sizeof p->detail, it, "detail");
        if (!p->id[0] || !p->label[0]) continue;
        p->night = (int)fnum(it, "night");
        p->dialogue_db = fnum(it, "dialogue");
        p->bass_db = fnum(it, "bass");
        p->mid_db = fnum(it, "mid");
        p->treble_db = fnum(it, "treble");
        ++n;
    }
    cJSON_Delete(j);
    return n;
}

static void conf_path(char *out, size_t cap) { snprintf(out, cap, "%s/.audio", evo_plugins_root()); }

static void save(void)
{
    char path[320];
    conf_path(path, sizeof path);
    if (!g_plugin[0]) { remove(path); return; }
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "%s\n%s\n", g_plugin, g_preset);
    fclose(f);
}

static void load(void)
{
    if (g_loaded) return;
    g_loaded = 1;
    char path[320], a[EVO_PLUGIN_ID_MAX] = "", b[64] = "";
    conf_path(path, sizeof path);
    FILE *f = fopen(path, "rb");
    if (!f) { g_restored = 1; return; }
    if (fgets(a, sizeof a, f) && fgets(b, sizeof b, f)) {
        a[strcspn(a, "\r\n")] = 0;
        b[strcspn(b, "\r\n")] = 0;
        snprintf(g_plugin, sizeof g_plugin, "%s", a);
        snprintf(g_preset, sizeof g_preset, "%s", b);
    }
    fclose(f);
    if (!g_plugin[0]) g_restored = 1;
}

void evo_plugin_audio_choose(const char *plugin, const evo_plugin_audio_preset_t *p)
{
    load();
    g_restored = 1;
    if (!plugin || !p) {
        g_plugin[0] = g_preset[0] = 0;
        evo_audio_dsp_set(NULL);
        PROV_LOG("audio: effects off");
    } else {
        snprintf(g_plugin, sizeof g_plugin, "%s", plugin);
        snprintf(g_preset, sizeof g_preset, "%s", p->id);
        evo_audio_dsp_params_t v = {p->night, p->dialogue_db, p->bass_db, p->mid_db, p->treble_db};
        evo_audio_dsp_set(&v);
        PROV_LOG("audio: %s / %s (night %d, dialogue %.1f dB, eq %.1f/%.1f/%.1f dB)", plugin, p->id, p->night,
                 p->dialogue_db, p->bass_db, p->mid_db, p->treble_db);
    }
    save();
}

int evo_plugin_audio_current(char *plugin, size_t pcap, char *preset, size_t scap)
{
    load();
    if (plugin) snprintf(plugin, pcap, "%s", g_plugin);
    if (preset) snprintf(preset, scap, "%s", g_preset);
    return g_plugin[0] != 0;
}

/* The saved pick's presets came back: apply the one with the saved id. */
static void on_restore(int ok, const char *json, const char *err, void *user)
{
    (void)err;
    char *id = (char *)user;
    if (ok && strcmp(id, g_plugin) == 0) {
        evo_plugin_audio_preset_t p[16];
        const int n = evo_plugin_audio_parse(json, p, 16);
        for (int i = 0; i < n; ++i)
            if (strcmp(p[i].id, g_preset) == 0) {
                evo_audio_dsp_params_t v = {p[i].night, p[i].dialogue_db, p[i].bass_db, p[i].mid_db, p[i].treble_db};
                evo_audio_dsp_set(&v);
                PROV_LOG("audio: restored %s / %s", g_plugin, g_preset);
                break;
            }
    }
    free(id);
}

static int running(const char *id)
{
    char ids[16][EVO_PLUGIN_ID_MAX];
    const int n = evo_plugins_list_kind("audio", ids, NULL, 16);
    for (int i = 0; i < n; ++i)
        if (strcmp(ids[i], id) == 0) return 1;
    return 0;
}

void evo_plugin_audio_tick(void)
{
    load();
    const unsigned rev = evo_plugins_revision();
    if (rev == g_seen_rev) return;
    g_seen_rev = rev;
    if (!g_plugin[0]) return;
    if (!g_restored) {
        if (!running(g_plugin)) return;          /* not up yet: next change */
        g_restored = 1;
        char *user = strdup(g_plugin);
        if (!user || evo_plugins_call(g_plugin, "presets", "[{}]", on_restore, user) != 0) free(user);
        return;
    }
    /* the plugin whose preset is on went away: so does its effect (the pick is
     * kept, so switching it back on brings it back at the next start) */
    if (!running(g_plugin) && evo_audio_dsp_active()) {
        evo_audio_dsp_set(NULL);
        g_restored = 0;
        PROV_LOG("audio: %s is off, effects off", g_plugin);
    }
}

void evo_plugin_audio_reset_for_test(void)
{
    g_plugin[0] = g_preset[0] = 0;
    g_loaded = g_restored = 0;
    g_seen_rev = 0;
    evo_audio_dsp_set(NULL);
}
