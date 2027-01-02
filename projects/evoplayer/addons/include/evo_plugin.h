/*
 * evo_plugin - Lua plugins (#397).
 *
 * A plugin is a folder: plugin.json (manifest), main.lua, icon.png (256x256)
 * and optional other .lua files. Installed ones live in
 * <data>/plugins/<id>/; built-in ones are embedded and registered with
 * evo_plugins_add_builtin(). Format reference: docs/plugins/format.md.
 *
 * Three layers, each testable on the host:
 *   - manifest: parse and check plugin.json, semver, the network permission;
 *   - vm: one sandboxed Lua 5.4 state (no io/os/package/debug, a memory cap, an
 *     instruction budget per call) with the `evo` table; runs on the thread
 *     that calls it;
 *   - registry: finds plugins, runs each enabled one on its own worker thread
 *     and hands call results back on the main thread in evo_plugins_poll(),
 *     the way evo_net callbacks come back in evo_net_poll().
 *
 * A plugin that errors while loading, runs past its budget or hits its memory
 * cap is stopped, disabled for the session and logged once; EVO carries on.
 */
#ifndef EVO_PLUGIN_H
#define EVO_PLUGIN_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The plugin API this EVO provides. A manifest's "api" must be <= this. */
#define EVO_PLUGIN_API_VERSION 1

#define EVO_PLUGIN_MAX        32
#define EVO_PLUGIN_ID_MAX     96
#define EVO_PLUGIN_KINDS_MAX  8
#define EVO_PLUGIN_HOSTS_MAX  16

/* ------------------------------------------------------------------ */
/* manifest                                                            */

typedef struct evo_plugin_manifest {
    char id[EVO_PLUGIN_ID_MAX];    /* reverse-dns: org.evo.hello */
    char name[64];
    char version[24];              /* semver x.y.z[-pre] */
    int  api;
    char author[64];
    char description[256];
    char min_evo[24];              /* "" = any */
    char kinds[EVO_PLUGIN_KINDS_MAX][24];
    int  kind_count;
    char net_hosts[EVO_PLUGIN_HOSTS_MAX][96];  /* from "network:<host>" */
    int  net_host_count;
    int  perm_settings;
    int  perm_playback;
} evo_plugin_manifest_t;

/* Parses plugin.json. `evo_version` is the running EVO ("0.14.0"), checked
 * against min_evo. Returns 0, or -1 with a one-line reason in err. */
int evo_plugin_manifest_parse(const char *json, const char *evo_version,
                              evo_plugin_manifest_t *out, char *err, size_t errcap);

/* "1.2.3" or "1.2.3-beta" -> v[0..2]; 0 or -1 if it is not semver. */
int evo_semver_parse(const char *s, int v[3]);
/* <0, 0, >0 like strcmp; a version that does not parse sorts lowest. */
int evo_semver_cmp(const char *a, const char *b);

/* 1 if the manifest's network permissions let the plugin reach `url`
 * (http or https only; "*.example.com" also covers example.com; "*" = any). */
int evo_plugin_url_allowed(const evo_plugin_manifest_t *m, const char *url);

/* ------------------------------------------------------------------ */
/* host services                                                       */

typedef struct evo_plugin_ops {
    /* Blocking HTTP with EVO's timeouts. headers are "Name: value". Returns 0
     * and a malloc'd body (the caller frees it), or <0. Called on a worker. */
    int  (*http)(const char *method, const char *url, const char *body,
                 const char **headers, int header_count,
                 char **out_body, size_t *out_len, int *out_status);
    /* level 0 info, 1 warn, 2 error. Called on a worker. */
    void (*log)(const char *plugin_id, int level, const char *msg);
    /* Called on the main thread (queued from the worker). */
    void (*toast)(const char *title, const char *msg);
    /* evo.version; also checked against a manifest's min_evo. */
    const char *evo_version;
} evo_plugin_ops_t;

/* ------------------------------------------------------------------ */
/* vm                                                                  */

typedef struct evo_plugin_limits {
    size_t             mem_cap;       /* bytes for the whole Lua state */
    unsigned long long instr_budget;  /* VM instructions per load or call */
} evo_plugin_limits_t;

#define EVO_PLUGIN_DEFAULT_MEM_CAP  (16u * 1024u * 1024u)
#define EVO_PLUGIN_DEFAULT_BUDGET   200000000ull   /* ~1-2 s of Lua */

typedef struct evo_plugin_vm evo_plugin_vm_t;

/* `dir` holds the plugin's other .lua files for require() (NULL for a
 * built-in); `settings_path` is its settings.json (NULL = no storage).
 * The manifest and ops are copied. NULL on out-of-memory. */
evo_plugin_vm_t *evo_plugin_vm_new(const evo_plugin_manifest_t *m, const char *dir,
                                   const char *settings_path,
                                   const evo_plugin_limits_t *limits,
                                   const evo_plugin_ops_t *ops);

/* Status of a load or call. */
#define EVO_PLUGIN_OK       0
#define EVO_PLUGIN_ERROR   -1   /* a Lua error: the plugin is broken */
#define EVO_PLUGIN_KILLED  -2   /* budget or memory cap: the state is dead */
#define EVO_PLUGIN_NOFUNC  -3   /* the plugin does not provide that function */

/* Runs main.lua. */
int evo_plugin_vm_load(evo_plugin_vm_t *vm, const char *code, size_t len,
                       char *err, size_t errcap);

/* Calls the global function `fn` with the JSON array `args_json` unpacked as
 * its arguments (NULL = none). Its first result comes back JSON-encoded in a
 * malloc'd *out_json ("null" when it returns nothing). */
int evo_plugin_vm_call(evo_plugin_vm_t *vm, const char *fn, const char *args_json,
                       char **out_json, char *err, size_t errcap);

/* 1 once the budget or the memory cap stopped it; every later call fails. */
int evo_plugin_vm_killed(const evo_plugin_vm_t *vm);
size_t evo_plugin_vm_mem_used(const evo_plugin_vm_t *vm);
/* Drains toasts the plugin queued: returns 1 and fills title/msg, or 0. */
int evo_plugin_vm_take_toast(evo_plugin_vm_t *vm, char *title, size_t tcap,
                             char *msg, size_t mcap);
void evo_plugin_vm_free(evo_plugin_vm_t *vm);

/* ------------------------------------------------------------------ */
/* registry (main thread unless noted)                                 */

enum {
    EVO_PLUGIN_STATE_OFF = 0,      /* switched off by the user */
    EVO_PLUGIN_STATE_LOADING,
    EVO_PLUGIN_STATE_RUNNING,
    EVO_PLUGIN_STATE_FAILED,       /* disabled for this session; see error */
    EVO_PLUGIN_STATE_INVALID       /* bad manifest or files; never runs */
};

typedef struct evo_plugin_info {
    char id[EVO_PLUGIN_ID_MAX];
    char name[64];
    char version[24];
    char author[64];
    char description[256];
    char icon_path[256];           /* "" = no icon; built-ins use the kit path */
    int  builtin;
    int  enabled;                  /* the user's switch */
    int  state;                    /* EVO_PLUGIN_STATE_* */
    char error[160];
} evo_plugin_info_t;

/* Scans built-ins and <data>/plugins/, starts the enabled ones. ops is copied. */
int  evo_plugins_init(const evo_plugin_ops_t *ops);
/* Stops every worker without waiting on one that is inside an HTTP call. */
void evo_plugins_shutdown(void);
/* Once a frame: call results and toasts. */
void evo_plugins_poll(void);

int  evo_plugins_count(void);
int  evo_plugins_info(int index, evo_plugin_info_t *out);
/* Flips the user's switch, saves it, starts or stops the worker. */
int  evo_plugins_set_enabled(const char *id, int on);

/* ok=1: json is the function's result. ok=0: err says why. Main thread. */
typedef void (*evo_plugin_result_cb)(int ok, const char *json, const char *err, void *user);
/* Queues a call to a running plugin; 0 queued, -1 not running. */
int  evo_plugins_call(const char *id, const char *fn, const char *args_json,
                      evo_plugin_result_cb cb, void *user);

/* 1 if a running plugin declares `kind` in its manifest (skip building the
 * arguments when nobody listens). Any thread. */
int  evo_plugins_has_kind(const char *kind);
/* Queues fn(args) on every running plugin that declares `kind`; no result.
 * A plugin without fn ignores it. Returns how many took it. Any thread. */
int  evo_plugins_notify(const char *kind, const char *fn, const char *args_json);

/* #398 scrobbler + events hooks. EVO hands over the playback state once a
 * frame; evo_plugin_events.c turns the changes into on_start / on_pause /
 * on_resume / on_progress / on_finished / on_stop (kind "scrobbler") and
 * on_event(name, media) (kind "events"). Strings are copied. */
typedef struct evo_plugin_playback {
    int         active;            /* a file is open */
    int         paused;
    int         eof;               /* reached the end */
    int         live;
    double      position;          /* seconds */
    double      duration;          /* seconds; 0 = unknown */
    const char *title;             /* what the OSD shows */
    const char *path;              /* file path or URL, tokens already removed */
    const char *provider;          /* "" = local file */
    const char *item_id;           /* the provider's id, "" = local */
} evo_plugin_playback_t;

void evo_plugin_events_tick(const evo_plugin_playback_t *pb, long long now_ms);
/* on_event("app_started", {version}) once. */
void evo_plugin_events_app_started(const char *evo_version);
/* Host tests: where the events go instead of evo_plugins_notify(); NULL
 * restores it, and the watcher forgets what it saw. */
typedef int (*evo_plugin_notify_fn)(const char *kind, const char *fn, const char *args_json);
void evo_plugin_events_set_sink_for_test(evo_plugin_notify_fn fn);

/* Queues fn(args) with a result on every running plugin that declares `kind`;
 * cb runs once per queued call (main thread). Returns how many were queued. */
int  evo_plugins_call_kind(const char *kind, const char *fn, const char *args_json,
                           evo_plugin_result_cb cb, void *user);

/* #400 Marketplace. reload: (re)read <root>/<id>/ after an install or update
 * and start it if its switch is on (0, or -1 with err). forget: stop and hide
 * a plugin whose folder was deleted. Main thread. */
int  evo_plugins_reload(const char *id, char *err, size_t errcap);
int  evo_plugins_forget(const char *id);
/* The plugins folder and the EVO version the registry checks against. */
const char *evo_plugins_root(void);
const char *evo_plugins_evo_version(void);

/* 1 if plugin `id`'s manifest lets it reach `url` (for URLs a plugin hands
 * EVO to fetch, e.g. a subtitle download). */
int  evo_plugins_url_allowed(const char *id, const char *url);

/* Running plugins that declare `kind`: ids and names (either may be NULL).
 * Returns how many, up to max. Any thread. */
int  evo_plugins_list_kind(const char *kind, char ids[][EVO_PLUGIN_ID_MAX], char names[][64], int max);

/* For worker threads that may block (subtitle search, downloads): queue a
 * call, then wait for its result. Never wait on the main thread: results are
 * delivered there, in evo_plugins_poll(). call_async returns NULL when the
 * plugin is not running; pending_wait always frees p, returns 1 with a
 * malloc'd *out_json on success, 0 with err on failure or timeout. */
typedef struct evo_plugin_pending evo_plugin_pending_t;
evo_plugin_pending_t *evo_plugins_call_async(const char *id, const char *fn, const char *args_json);
int  evo_plugins_pending_wait(evo_plugin_pending_t *p, int timeout_ms, char **out_json, char *err, int errcap);

/* A path or URL safe to hand a plugin: no user:password@, no ?query or #. */
void evo_plugin_safe_path(const char *in, char *out, size_t cap);

/* #398 subtitles kind (evo_plugin_subs.c): search(media) -> candidates,
 * download(candidate) -> subtitle text or {url}. */
typedef struct evo_plugin_sub_cand {
    char  label[64];               /* label | name | release | title */
    char  lang[16];                /* lang | language */
    char  detail[64];              /* detail | info, optional */
    char *cand_json;               /* the whole candidate, handed back to download(); malloc'd */
} evo_plugin_sub_cand_t;
/* The media table for search(): title, query, year, season, episode, file,
 * path (safe), moviehash (OpenSubtitles hash, "" when unknown). malloc'd. */
char *evo_plugin_subs_media_json(const char *title, const char *query, int year, int season,
                                 int episode, const char *path, const char *moviehash);
/* A search() result -> candidates (rows without a label are dropped). */
int  evo_plugin_subs_parse(const char *json, evo_plugin_sub_cand_t *out, int max);
/* A download() result: 1 = subtitle text in *text (malloc'd), 2 = a http(s)
 * URL for EVO to fetch (zip / gz / srt), 0 = nothing usable. */
int  evo_plugin_subs_download_parse(const char *json, char **text, size_t *len, char *url, size_t urlcap);

/* #398 playback kind (evo_plugin_playback.c). */
typedef struct evo_plugin_action {
    char id[64];
    char label[96];
    char detail[96];
} evo_plugin_action_t;
/* An actions() result -> menu rows (rows without id or label are dropped). */
int  evo_plugin_actions_parse(const char *json, evo_plugin_action_t *out, int max);
/* Player commands an action() or on_tick() may return:
 * {pause = bool, stop = true, seek = sec, seek_by = sec, next = true, previous = true}. */
typedef struct evo_plugin_cmds {
    int    set_pause, pause;
    int    stop, next, previous;
    int    set_seek, set_seek_by;
    double seek, seek_by;
} evo_plugin_cmds_t;
/* 1 when the result holds at least one command. */
int  evo_plugin_cmds_parse(const char *json, evo_plugin_cmds_t *c);
/* The media table of the file playing now (the watcher's view), malloc'd
 * JSON; NULL when nothing plays. */
char *evo_plugin_media_json_now(void);

/* #398 metadata kind (evo_plugin_meta.c): lookup(media) for a file that is
 * not a media-server item; the first useful answer wins. Main thread. */
typedef struct evo_plugin_meta {
    char title[192];               /* what the player shows: "Frieren: Beyond Journey's End" */
    char show[128];                /* the series, for an episode */
    int  year, season, episode;    /* 0 = unknown */
    char plot[512];
    char imdb[24];                 /* "tt0111161" */
    char poster[384], backdrop[384];
} evo_plugin_meta_t;
/* A lookup() result -> m. 1 when it has a title or show. */
int  evo_plugin_meta_parse(const char *json, evo_plugin_meta_t *m);
/* Asks the metadata plugins; returns how many were asked. */
int  evo_plugin_meta_begin(const char *media_json);
void evo_plugin_meta_clear(void);
/* 1 with *out when the current file has an answer; *gen changes with it. */
int  evo_plugin_meta_get(evo_plugin_meta_t *out, unsigned *gen);

/* #398 skip kind (evo_plugin_skip.c). The watcher asks every `skip` plugin for
 * markers(media) once a file's duration is known; the answers are merged into
 * one list for that file, which the player reads next to the server's and the
 * chapters' (#219). Main thread. */
typedef struct evo_plugin_skip_mark {
    int    kind;                   /* 1 intro (also recap), 2 credits: evo_segment_kind_t */
    double start_sec;
    double end_sec;                /* 1e9 = to the end when the duration is unknown */
} evo_plugin_skip_mark_t;
#define EVO_PLUGIN_SKIP_MAX 16
/* A markers() result (JSON array of {kind, start, stop}) -> marks. Drops what
 * it cannot read; returns how many it kept. */
int  evo_plugin_skip_parse(const char *json, double duration, evo_plugin_skip_mark_t *out, int max);
/* New file: forgets the old marks, asks the plugins (media_json = the media table). */
void evo_plugin_skip_begin(const char *media_json, double duration);
/* No file: forgets the marks; late answers are dropped. */
void evo_plugin_skip_clear(void);
/* The current file's marks; *gen changes whenever the list does. */
int  evo_plugin_skip_get(evo_plugin_skip_mark_t *out, int max, unsigned *gen);
/* Host tests: where the asks go instead of evo_plugins_call_kind(); NULL restores it. */
typedef int (*evo_plugin_call_kind_fn)(const char *kind, const char *fn, const char *args_json,
                                       evo_plugin_result_cb cb, void *user);
void evo_plugin_skip_set_sink_for_test(evo_plugin_call_kind_fn fn);
void evo_plugin_meta_set_sink_for_test(evo_plugin_call_kind_fn fn);

/* Registers an embedded plugin; call before evo_plugins_init(). The strings
 * must outlive the registry (string literals). */
int  evo_plugins_add_builtin(const char *manifest_json, const char *main_lua,
                             const char *icon_path);

/* EVO only (evo_plugin_glue.c): evo_plugins_init() with evo_net, evo.log and
 * toasts. Call once /data is reachable; later calls do nothing. */
void evo_plugins_start_evo(void);

/* Host tests: where installed plugins and their state file live (default
 * evo_data_path("plugins")), and the running EVO version. */
void evo_plugins_set_root_for_test(const char *root, const char *evo_version);

#ifdef __cplusplus
}
#endif

#endif /* EVO_PLUGIN_H */
