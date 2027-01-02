/*
 * evo_plugin_host - finds plugins and runs each enabled one on its own worker
 * thread (#397). See evo_plugin.h for the model.
 *
 * Threads: the registry (recs, the result queue, the toast queue) belongs to
 * the main thread and is guarded by g_mu wherever a worker touches it. Each
 * worker owns its Lua state and its heap record (worker_t), and frees both on
 * its way out; the main thread never waits on it, so a worker stuck in an HTTP
 * call cannot hold up a toggle or EVO's exit. A worker whose generation no
 * longer matches its rec (switched off, or abandoned by the watchdog) still
 * delivers results but no longer changes the rec's state.
 */
#include "evo_plugin.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "evo_data_path.h"
#include "evo_readdir.h"

#define MAIN_MAX        (1024u * 1024u)
#define MANIFEST_MAX    (64u * 1024u)
#define WATCHDOG_MS     60000
#define CALL_ERRORS_MAX 5
/* Jobs waiting per plugin; past it a call or event is refused, so a plugin
 * stuck in a slow HTTP call cannot pile up progress events. */
#define QUEUE_MAX 64
#define WORKER_STACK    (1024u * 1024u)

typedef struct job {
    struct job           *next;
    char                 *fn;
    char                 *args;
    evo_plugin_result_cb  cb;
    void                 *user;
    int                   ok;
    char                 *out;
    char                  err[160];
} job_t;

typedef struct worker {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    job_t          *head, *tail;
    int             depth;        /* jobs in head..tail, under mu */
    int             stop;
    int             rec;
    unsigned        gen;
    job_t          *current;      /* under g_mu */
    long long       busy_since;   /* under g_mu; 0 = idle */
} worker_t;

typedef struct rec {
    evo_plugin_info_t      info;
    evo_plugin_manifest_t  m;
    char                   dir[256];        /* "" for a built-in */
    const char            *builtin_main;
    worker_t              *w;               /* main thread */
    unsigned               gen;
    int                    call_errors;
    int                    logged_failure;
    int                    removed;         /* #400: uninstalled; hidden, its slot reused on reinstall */
    int                    bi;              /* #401: g_builtins index + 1; 0 = not a built-in */
    char                   bversion[24];    /* #401: the built-in copy's version */
    int                    native;          /* #401: a C feature listed with a switch; no worker */
    int                    data_only;       /* #399: a theme with no main.lua: nothing to run */
} rec_t;

static evo_plugin_builtin_reader g_builtin_reader;
static unsigned g_revision = 1;                 /* #399: bumped when the running set may have changed */

/* #399: a plugin that only declares `theme` may come without main.lua. */
static int theme_only(const evo_plugin_manifest_t *m)
{
    return m->kind_count == 1 && strcmp(m->kinds[0], "theme") == 0;
}

typedef struct native_def {
    char id[EVO_PLUGIN_ID_MAX];
    char name[64];
    char description[256];
    char icon[256];
} native_def_t;
#define NATIVE_MAX 16
static native_def_t g_natives[NATIVE_MAX];
static int g_native_count;

typedef struct builtin {
    const char *manifest;
    const char *main_lua;
    const char *icon_path;
} builtin_t;

typedef struct toast_msg {
    struct toast_msg *next;
    char title[64];
    char msg[192];
} toast_msg_t;

static pthread_mutex_t  g_mu = PTHREAD_MUTEX_INITIALIZER;
static rec_t            g_recs[EVO_PLUGIN_MAX];
static int              g_count;
static builtin_t        g_builtins[EVO_PLUGIN_MAX];
static int              g_builtin_count;
static evo_plugin_ops_t g_ops;
static job_t           *g_done_head, *g_done_tail;
static toast_msg_t     *g_toast_head, *g_toast_tail;
static char             g_root[256];
static char             g_version[24] = "0.0.0";
static int              g_root_set_for_test;
static int              g_inited;

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void plog(const char *id, int level, const char *fmt, const char *a, const char *b)
{
    char line[512];
    snprintf(line, sizeof line, fmt, a ? a : "", b ? b : "");
    if (g_ops.log) g_ops.log(id, level, line);
}

/* ------------------------------------------------------------------ */
/* files                                                               */

static char *read_file(const char *path, size_t max, size_t *len_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *buf = (char *)malloc(max + 1);
    if (!buf) { fclose(f); return NULL; }
    const size_t n = fread(buf, 1, max + 1, f);
    fclose(f);
    if (n > max) { free(buf); return NULL; }
    buf[n] = 0;
    if (len_out) *len_out = n;
    return buf;
}

/* 256x256 PNG: the 8-byte signature, then the IHDR chunk's width and height. */
static int icon_ok(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    unsigned char h[24];
    const size_t n = fread(h, 1, sizeof h, f);
    fclose(f);
    static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    if (n < sizeof h || memcmp(h, sig, 8) != 0 || memcmp(h + 12, "IHDR", 4) != 0) return 0;
    const uint32_t w = (uint32_t)h[16] << 24 | (uint32_t)h[17] << 16 | (uint32_t)h[18] << 8 | h[19];
    const uint32_t ht = (uint32_t)h[20] << 24 | (uint32_t)h[21] << 16 | (uint32_t)h[22] << 8 | h[23];
    return w == 256 && ht == 256;
}

static void state_path(char *out, size_t cap) { snprintf(out, cap, "%s/state.conf", g_root); }

/* state.conf: one "id=0" line per plugin the user switched off. A plugin not
 * listed is on. */
static int state_enabled(const char *id)
{
    char path[300];
    state_path(path, sizeof path);
    char *s = read_file(path, 64 * 1024, NULL);
    if (!s) return 1;
    int on = 1;
    const size_t il = strlen(id);
    for (char *line = s; line && *line;) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        if (strncmp(line, id, il) == 0 && line[il] == '=') on = line[il + 1] != '0';
        line = nl ? nl + 1 : NULL;
    }
    free(s);
    return on;
}

/* state.conf is written on a saver thread: a write to /data takes ~12 ms on
 * the PS5, a missed frame if the main thread did it. state_save() snapshots
 * the switches; the saver writes the newest snapshot until none is pending.
 * state_flush() waits for it (shutdown). */
static pthread_mutex_t g_save_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_save_cv = PTHREAD_COND_INITIALIZER;
static char g_save_buf[EVO_PLUGIN_MAX * (EVO_PLUGIN_ID_MAX + 4)];
static char g_save_path[300];
static int g_save_dirty, g_save_running;

static void state_write(const char *path, const char *text)
{
    char tmp[310];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    evo_mkdir(g_root);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    fputs(text, f);
    if (fclose(f) == 0) {
        remove(path);
        rename(tmp, path);
    }
}

static void *state_saver(void *arg)
{
    (void)arg;
    static char text[sizeof g_save_buf], path[sizeof g_save_path];
    pthread_mutex_lock(&g_save_mu);
    while (g_save_dirty) {
        memcpy(text, g_save_buf, sizeof text);
        memcpy(path, g_save_path, sizeof path);
        g_save_dirty = 0;
        pthread_mutex_unlock(&g_save_mu);
        state_write(path, text);
        pthread_mutex_lock(&g_save_mu);
    }
    g_save_running = 0;
    pthread_cond_broadcast(&g_save_cv);
    pthread_mutex_unlock(&g_save_mu);
    return NULL;
}

static void state_save(void)
{
    char text[sizeof g_save_buf];
    size_t len = 0;
    text[0] = 0;
    for (int i = 0; i < g_count; ++i) {
        if (!g_recs[i].info.id[0] || len >= sizeof text) continue;
        int n = snprintf(text + len, sizeof text - len, "%s=%d\n", g_recs[i].info.id,
                         g_recs[i].info.enabled ? 1 : 0);
        if (n > 0) len += (size_t)n;
    }
    pthread_mutex_lock(&g_save_mu);
    memcpy(g_save_buf, text, sizeof text);
    state_path(g_save_path, sizeof g_save_path);
    g_save_dirty = 1;
    int spawn = !g_save_running;
    if (spawn) g_save_running = 1;
    pthread_mutex_unlock(&g_save_mu);
    if (!spawn) return;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t t;
    const int rc = pthread_create(&t, &attr, state_saver, NULL);
    pthread_attr_destroy(&attr);
    if (rc != 0) state_saver(NULL);    /* no thread: write it here */
}

static void state_flush(void)
{
    pthread_mutex_lock(&g_save_mu);
    while (g_save_running) pthread_cond_wait(&g_save_cv, &g_save_mu);
    pthread_mutex_unlock(&g_save_mu);
}

/* ------------------------------------------------------------------ */
/* worker                                                              */

static void set_state_locked(worker_t *w, int state, const char *err)
{
    ++g_revision;
    rec_t *r = &g_recs[w->rec];
    if (r->gen != w->gen) return;      /* stale worker */
    r->info.state = state;
    if (err) snprintf(r->info.error, sizeof r->info.error, "%s", err);
}

static void finish_job(job_t *j)
{
    pthread_mutex_lock(&g_mu);
    if (j->cb) {
        j->next = NULL;
        if (g_done_tail) g_done_tail->next = j; else g_done_head = j;
        g_done_tail = j;
        j = NULL;
    }
    pthread_mutex_unlock(&g_mu);
    if (j) {    /* the watchdog already answered this one */
        free(j->fn); free(j->args); free(j->out); free(j);
    }
}

static void fail_pending(worker_t *w, const char *why)
{
    pthread_mutex_lock(&w->mu);
    job_t *j = w->head;
    w->head = w->tail = NULL;
    w->depth = 0;
    pthread_mutex_unlock(&w->mu);
    while (j) {
        job_t *next = j->next;
        j->ok = 0;
        snprintf(j->err, sizeof j->err, "%s", why);
        finish_job(j);
        j = next;
    }
}

static void forward_toasts(evo_plugin_vm_t *vm)
{
    char title[64], msg[192];
    while (evo_plugin_vm_take_toast(vm, title, sizeof title, msg, sizeof msg)) {
        toast_msg_t *t = (toast_msg_t *)calloc(1, sizeof *t);
        if (!t) return;
        memcpy(t->title, title, sizeof t->title);
        memcpy(t->msg, msg, sizeof t->msg);
        pthread_mutex_lock(&g_mu);
        if (g_toast_tail) g_toast_tail->next = t; else g_toast_head = t;
        g_toast_tail = t;
        pthread_mutex_unlock(&g_mu);
    }
}

/* Logged once per plugin per session. */
static void report_failure(worker_t *w, const char *id, const char *what, const char *err)
{
    pthread_mutex_lock(&g_mu);
    rec_t *r = &g_recs[w->rec];
    const int first = r->gen == w->gen && !r->logged_failure;
    if (first) r->logged_failure = 1;
    char msg[160];
    snprintf(msg, sizeof msg, "%s%s", what, err);
    set_state_locked(w, EVO_PLUGIN_STATE_FAILED, msg);
    pthread_mutex_unlock(&g_mu);
    if (first) plog(id, 2, "disabled for this session: %s%s", what, err);
}

static void *worker_main(void *arg)
{
    worker_t *w = (worker_t *)arg;

    /* Copy what we need from the rec while the main thread cannot change it. */
    pthread_mutex_lock(&g_mu);
    rec_t *r = &g_recs[w->rec];
    evo_plugin_manifest_t m = r->m;
    char dir[256], settings[320];
    snprintf(dir, sizeof dir, "%s", r->dir);
    const char *builtin_main = r->builtin_main;
    pthread_mutex_unlock(&g_mu);

    char plugdir[300];
    snprintf(plugdir, sizeof plugdir, "%s/%s", g_root, m.id);
    evo_mkdir(g_root);
    evo_mkdir(plugdir);
    snprintf(settings, sizeof settings, "%s/settings.json", plugdir);

    char err[192] = "";
    size_t len = 0;
    char *code = NULL;
    if (builtin_main) {
        len = strlen(builtin_main);
    } else {
        char path[320];
        snprintf(path, sizeof path, "%s/main.lua", dir);
        code = read_file(path, MAIN_MAX, &len);
    }
    evo_plugin_vm_t *vm = NULL;
    if (!builtin_main && !code) {
        report_failure(w, m.id, "cannot read main.lua", "");
    } else if (!(vm = evo_plugin_vm_new(&m, dir[0] ? dir : NULL, settings, NULL, &g_ops))) {
        report_failure(w, m.id, "out of memory", "");
    } else {
        const int rc = evo_plugin_vm_load(vm, builtin_main ? builtin_main : code, len, err, sizeof err);
        forward_toasts(vm);
        if (rc != EVO_PLUGIN_OK) {
            report_failure(w, m.id, "load failed: ", err);
            evo_plugin_vm_free(vm);
            vm = NULL;
        }
    }
    free(code);

    if (vm) {
        pthread_mutex_lock(&g_mu);
        set_state_locked(w, EVO_PLUGIN_STATE_RUNNING, "");
        pthread_mutex_unlock(&g_mu);
        plog(m.id, 0, "running (%s%s)", m.version, builtin_main ? ", built-in" : "");
    }

    while (vm) {
        pthread_mutex_lock(&w->mu);
        while (!w->head && !w->stop) pthread_cond_wait(&w->cv, &w->mu);
        if (w->stop) { pthread_mutex_unlock(&w->mu); break; }
        job_t *j = w->head;
        w->head = j->next;
        if (!w->head) w->tail = NULL;
        --w->depth;
        pthread_mutex_unlock(&w->mu);

        pthread_mutex_lock(&g_mu);
        w->current = j;
        w->busy_since = now_ms();
        pthread_mutex_unlock(&g_mu);

        const int rc = evo_plugin_vm_call(vm, j->fn, j->args, &j->out, j->err, sizeof j->err);
        forward_toasts(vm);

        pthread_mutex_lock(&g_mu);
        w->current = NULL;
        w->busy_since = 0;
        pthread_mutex_unlock(&g_mu);

        j->ok = rc == EVO_PLUGIN_OK;
        char jerr[160];
        snprintf(jerr, sizeof jerr, "%s", j->err);
        char fn[64];
        snprintf(fn, sizeof fn, "%s", j->fn);
        finish_job(j);

        if (rc == EVO_PLUGIN_KILLED) {
            report_failure(w, m.id, "", jerr);
            break;
        }
        if (rc == EVO_PLUGIN_ERROR) {
            plog(m.id, 1, "%s() failed: %s", fn, jerr);
            pthread_mutex_lock(&g_mu);
            const int errors = g_recs[w->rec].gen == w->gen ? ++g_recs[w->rec].call_errors : 0;
            pthread_mutex_unlock(&g_mu);
            if (errors >= CALL_ERRORS_MAX) {
                report_failure(w, m.id, "too many errors, last: ", jerr);
                break;
            }
        }
    }

    /* Unhook from the rec before freeing: the main thread only touches a
     * worker while it holds g_mu, so after this nothing can reach w. */
    pthread_mutex_lock(&g_mu);
    if (g_recs[w->rec].w == w) g_recs[w->rec].w = NULL;
    pthread_mutex_unlock(&g_mu);
    fail_pending(w, "plugin stopped");
    evo_plugin_vm_free(vm);
    pthread_mutex_destroy(&w->mu);
    pthread_cond_destroy(&w->cv);
    free(w);
    return NULL;
}

/* Main thread. */
static void start_worker(int idx)
{
    rec_t *r = &g_recs[idx];
    pthread_mutex_lock(&g_mu);
    const int busy = r->w != NULL;
    pthread_mutex_unlock(&g_mu);
    if (busy || r->info.state == EVO_PLUGIN_STATE_INVALID) return;
    if (r->native || r->data_only) {   /* #401 / #399: nothing to run: on is on */
        pthread_mutex_lock(&g_mu);
        r->info.state = EVO_PLUGIN_STATE_RUNNING;
        r->info.error[0] = 0;
        ++g_revision;
        pthread_mutex_unlock(&g_mu);
        return;
    }
    worker_t *w = (worker_t *)calloc(1, sizeof *w);
    if (!w) return;
    pthread_mutex_init(&w->mu, NULL);
    pthread_cond_init(&w->cv, NULL);
    w->rec = idx;
    pthread_mutex_lock(&g_mu);
    r->w = w;                          /* before the thread can exit and unhook */
    w->gen = ++r->gen;
    r->info.state = EVO_PLUGIN_STATE_LOADING;
    r->info.error[0] = 0;
    r->call_errors = 0;
    r->logged_failure = 0;
    pthread_mutex_unlock(&g_mu);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, WORKER_STACK);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t t;
    const int rc = pthread_create(&t, &attr, worker_main, w);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        pthread_mutex_destroy(&w->mu);
        pthread_cond_destroy(&w->cv);
        free(w);
        pthread_mutex_lock(&g_mu);
        r->w = NULL;
        r->info.state = EVO_PLUGIN_STATE_FAILED;
        snprintf(r->info.error, sizeof r->info.error, "cannot start a thread");
        pthread_mutex_unlock(&g_mu);
    }
}

/* Main thread. The worker finishes its current call, fails the rest and exits.
 * w is signalled with g_mu held, so it cannot unhook and free itself between. */
static void stop_worker(int idx, int new_state)
{
    rec_t *r = &g_recs[idx];
    pthread_mutex_lock(&g_mu);
    worker_t *w = r->w;
    r->w = NULL;
    ++r->gen;                          /* the old worker is stale from here */
    if (new_state >= 0) r->info.state = new_state;
    ++g_revision;
    if (w) {
        pthread_mutex_lock(&w->mu);
        w->stop = 1;
        pthread_cond_signal(&w->cv);
        pthread_mutex_unlock(&w->mu);
    }
    pthread_mutex_unlock(&g_mu);
}

/* ------------------------------------------------------------------ */
/* registry                                                            */

static rec_t *new_rec(void)
{
    if (g_count >= EVO_PLUGIN_MAX) return NULL;
    rec_t *r = &g_recs[g_count++];
    memset(r, 0, sizeof *r);
    return r;
}

static int find_any_id(const char *id)      /* removed ones too */
{
    for (int i = 0; i < g_count; ++i)
        if (strcmp(g_recs[i].info.id, id) == 0) return i;
    return -1;
}

static int find_id(const char *id)
{
    const int i = find_any_id(id);
    return i >= 0 && !g_recs[i].removed ? i : -1;
}

static void fill_info(rec_t *r)
{
    snprintf(r->info.id, sizeof r->info.id, "%s", r->m.id);
    snprintf(r->info.name, sizeof r->info.name, "%s", r->m.name);
    snprintf(r->info.version, sizeof r->info.version, "%s", r->m.version);
    snprintf(r->info.author, sizeof r->info.author, "%s", r->m.author);
    snprintf(r->info.description, sizeof r->info.description, "%s", r->m.description);
}

/* #401: point a rec at its embedded copy (bi = g_builtins index + 1). */
static void rec_use_builtin(rec_t *r, const evo_plugin_manifest_t *m, int bi)
{
    r->m = *m;
    fill_info(r);
    r->bi = bi;
    snprintf(r->bversion, sizeof r->bversion, "%s", m->version);
    r->info.builtin = 1;
    r->info.updated = 0;
    r->dir[0] = 0;
    r->builtin_main = g_builtins[bi - 1].main_lua;
    r->data_only = !r->builtin_main;
    r->info.icon_path[0] = 0;
    if (g_builtins[bi - 1].icon_path)
        snprintf(r->info.icon_path, sizeof r->info.icon_path, "%s", g_builtins[bi - 1].icon_path);
}

/* Point a rec at an installed folder; a built-in rec becomes "updated". */
static void rec_use_folder(rec_t *r, const evo_plugin_manifest_t *m, const char *dir)
{
    char path[320];
    r->m = *m;
    fill_info(r);
    r->info.builtin = r->bi != 0;
    r->info.updated = r->bi != 0;
    snprintf(r->dir, sizeof r->dir, "%s", dir);
    r->builtin_main = NULL;
    snprintf(path, sizeof path, "%s/main.lua", dir);
    FILE *lf = fopen(path, "rb");
    r->data_only = !lf && theme_only(m);
    if (lf) fclose(lf);
    snprintf(path, sizeof path, "%s/icon.png", dir);
    if (icon_ok(path)) {
        snprintf(r->info.icon_path, sizeof r->info.icon_path, "%s", path);
    } else {
        if (!r->bi) r->info.icon_path[0] = 0;     /* a built-in keeps its own icon */
        plog(m->id, 1, "icon.png missing or not 256x256%s%s", "", "");
    }
}

static void add_invalid(const char *folder, const char *err)
{
    rec_t *r = new_rec();
    if (!r) return;
    snprintf(r->info.name, sizeof r->info.name, "%s", folder);
    snprintf(r->info.error, sizeof r->info.error, "%s", err);
    r->info.state = EVO_PLUGIN_STATE_INVALID;
    plog(folder, 1, "not loaded: %s%s", err, "");
}

static void scan_installed(void)
{
    evo_dir_t *d = evo_opendir(g_root);
    if (!d) return;
    struct dirent *e;
    while ((e = evo_readdir(d)) != NULL) {
        const char *name = e->d_name;
        if (name[0] == '.' ) continue;
        char dir[256], path[320];
        snprintf(dir, sizeof dir, "%s/%s", g_root, name);
        snprintf(path, sizeof path, "%s/plugin.json", dir);
        char *json = read_file(path, MANIFEST_MAX, NULL);
        if (!json) continue;          /* not a plugin folder (or a built-in's data) */
        evo_plugin_manifest_t m;
        char err[160];
        const int rc = evo_plugin_manifest_parse(json, g_version, &m, err, sizeof err);
        free(json);
        if (rc != 0) { add_invalid(name, err); continue; }
        if (strcmp(m.id, name) != 0) { add_invalid(name, "folder name is not the plugin id"); continue; }
        const int have = find_id(m.id);
        if (have >= 0) {
            rec_t *b = &g_recs[have];
            if (b->bi && evo_semver_cmp(m.version, b->bversion) > 0) {
                rec_use_folder(b, &m, dir);
                plog(m.id, 0, "installed %s replaces the built-in %s", m.version, b->bversion);
            } else {
                plog(m.id, 1, "installed copy ignored: the built-in %s is as new%s", b->bversion, "");
            }
            continue;
        }
        rec_t *r = new_rec();
        if (!r) { plog(m.id, 1, "not loaded: more than %s plugins%s", "64", ""); break; }
        rec_use_folder(r, &m, dir);
    }
    evo_closedir(d);
}

int evo_plugins_add_builtin(const char *manifest_json, const char *main_lua, const char *icon_path)
{
    if (g_inited || g_builtin_count >= EVO_PLUGIN_MAX || !manifest_json) return -1;   /* main_lua NULL: a theme (#399) */
    g_builtins[g_builtin_count].manifest = manifest_json;
    g_builtins[g_builtin_count].main_lua = main_lua;
    g_builtins[g_builtin_count].icon_path = icon_path;
    ++g_builtin_count;
    return 0;
}

int evo_plugins_add_native(const char *provider_id, const char *name, const char *description,
                           const char *icon_path)
{
    if (g_inited || g_native_count >= NATIVE_MAX || !provider_id || !provider_id[0] || !name) return -1;
    native_def_t *d = &g_natives[g_native_count];
    snprintf(d->id, sizeof d->id, "org.evo.provider.%s", provider_id);
    for (int i = 0; i < g_native_count; ++i)
        if (strcmp(g_natives[i].id, d->id) == 0) return -1;
    snprintf(d->name, sizeof d->name, "%s", name);
    snprintf(d->description, sizeof d->description, "%s", description ? description : "");
    snprintf(d->icon, sizeof d->icon, "%s", icon_path ? icon_path : "");
    ++g_native_count;
    return 0;
}

void evo_plugins_set_builtin_reader(evo_plugin_builtin_reader fn) { g_builtin_reader = fn; }
unsigned evo_plugins_revision(void) { return g_revision; }

int evo_plugins_read_file(const char *id, const char *name, char **out, size_t *len, size_t max)
{
    if (!id || !name || !out || !name[0] || name[0] == '/' || strstr(name, "..") || strchr(name, '\\')) return -1;
    *out = NULL;
    if (len) *len = 0;
    const int i = find_id(id);
    if (i < 0) return -1;
    char dir[256];
    pthread_mutex_lock(&g_mu);
    snprintf(dir, sizeof dir, "%s", g_recs[i].dir);
    const int bi = g_recs[i].bi;
    pthread_mutex_unlock(&g_mu);
    if (dir[0]) {
        char path[512];
        snprintf(path, sizeof path, "%s/%s", dir, name);
        *out = read_file(path, max, len);
        return *out ? 0 : -1;
    }
    if (bi && g_builtin_reader) return g_builtin_reader(id, name, out, len);
    return -1;
}

int evo_plugins_native_on(const char *provider_id)
{
    if (!g_inited || !provider_id) return 1;
    char id[EVO_PLUGIN_ID_MAX];
    snprintf(id, sizeof id, "org.evo.provider.%s", provider_id);
    const int i = find_id(id);
    return i < 0 || !g_recs[i].native || g_recs[i].info.enabled;
}

void evo_plugins_set_root_for_test(const char *root, const char *evo_version)
{
    snprintf(g_root, sizeof g_root, "%s", root ? root : "");
    if (evo_version) snprintf(g_version, sizeof g_version, "%s", evo_version);
    g_root_set_for_test = root != NULL;
}

int evo_plugins_init(const evo_plugin_ops_t *ops)
{
    if (g_inited) return 0;
    if (ops) g_ops = *ops;
    if (g_ops.evo_version && !g_root_set_for_test)
        snprintf(g_version, sizeof g_version, "%s", g_ops.evo_version);
    g_ops.evo_version = g_version;
    if (!g_root_set_for_test) snprintf(g_root, sizeof g_root, "%s", evo_data_path("plugins"));
    g_inited = 1;
    g_count = 0;
    ++g_revision;

    for (int i = 0; i < g_builtin_count; ++i) {
        evo_plugin_manifest_t m;
        char err[160];
        if (evo_plugin_manifest_parse(g_builtins[i].manifest, g_version, &m, err, sizeof err) != 0) {
            add_invalid("built-in", err);
            continue;
        }
        if (find_id(m.id) >= 0) { plog(m.id, 1, "built-in registered twice%s%s", "", ""); continue; }
        if (!g_builtins[i].main_lua && !theme_only(&m)) { add_invalid(m.id, "main.lua missing"); continue; }
        rec_t *r = new_rec();
        if (!r) break;
        rec_use_builtin(r, &m, i + 1);
    }
    for (int i = 0; i < g_native_count; ++i) {
        if (find_id(g_natives[i].id) >= 0) continue;
        rec_t *r = new_rec();
        if (!r) break;
        snprintf(r->m.id, sizeof r->m.id, "%s", g_natives[i].id);
        snprintf(r->m.name, sizeof r->m.name, "%s", g_natives[i].name);
        snprintf(r->m.version, sizeof r->m.version, "%s", g_version);
        snprintf(r->m.author, sizeof r->m.author, "EVO Player");
        snprintf(r->m.description, sizeof r->m.description, "%s", g_natives[i].description);
        r->m.api = EVO_PLUGIN_API_VERSION;
        fill_info(r);
        r->native = 1;
        r->info.native = 1;
        r->info.builtin = 1;
        snprintf(r->info.icon_path, sizeof r->info.icon_path, "%s", g_natives[i].icon);
    }
    scan_installed();

    for (int i = 0; i < g_count; ++i) {
        rec_t *r = &g_recs[i];
        if (r->info.state == EVO_PLUGIN_STATE_INVALID) continue;
        r->info.enabled = state_enabled(r->info.id);
        if (r->info.enabled) start_worker(i);
        else r->info.state = EVO_PLUGIN_STATE_OFF;
    }
    return g_count;
}

void evo_plugins_shutdown(void)
{
    if (!g_inited) return;
    for (int i = 0; i < g_count; ++i) stop_worker(i, -1);
    state_flush();
    /* Results still queued are dropped without their callbacks: the callers
     * are going away with the registry. */
    pthread_mutex_lock(&g_mu);
    job_t *j = g_done_head;
    g_done_head = g_done_tail = NULL;
    toast_msg_t *t = g_toast_head;
    g_toast_head = g_toast_tail = NULL;
    pthread_mutex_unlock(&g_mu);
    while (j) { job_t *n = j->next; free(j->fn); free(j->args); free(j->out); free(j); j = n; }
    while (t) { toast_msg_t *n = t->next; free(t); t = n; }
    g_inited = 0;
}

void evo_plugins_poll(void)
{
    if (!g_inited) return;
    const long long now = now_ms();
    job_t *late = NULL;

    pthread_mutex_lock(&g_mu);
    job_t *j = g_done_head;
    g_done_head = g_done_tail = NULL;
    toast_msg_t *t = g_toast_head;
    g_toast_head = g_toast_tail = NULL;
    int stuck = -1;
    for (int i = 0; i < g_count && stuck < 0; ++i) {
        worker_t *w = g_recs[i].w;
        if (w && w->busy_since && now - w->busy_since > WATCHDOG_MS && w->current && w->current->cb) {
            /* answer the caller now; the worker's own answer will be dropped */
            late = (job_t *)calloc(1, sizeof *late);
            if (late) {
                late->cb = w->current->cb;
                late->user = w->current->user;
                snprintf(late->err, sizeof late->err, "plugin did not answer in %d s", WATCHDOG_MS / 1000);
            }
            w->current->cb = NULL;
            stuck = i;
        }
    }
    pthread_mutex_unlock(&g_mu);

    if (stuck >= 0) {
        rec_t *r = &g_recs[stuck];
        plog(r->info.id, 2, "disabled for this session: no answer in 60 s (stuck inside a call)%s%s", "", "");
        r->logged_failure = 1;
        stop_worker(stuck, EVO_PLUGIN_STATE_FAILED);
        snprintf(r->info.error, sizeof r->info.error, "did not answer in 60 s");
        if (late) { late->next = j; j = late; }
    }

    while (j) {
        job_t *n = j->next;
        if (j->cb) j->cb(j->ok, j->ok ? (j->out ? j->out : "null") : NULL, j->ok ? NULL : j->err, j->user);
        free(j->fn); free(j->args); free(j->out); free(j);
        j = n;
    }
    while (t) {
        toast_msg_t *n = t->next;
        if (g_ops.toast) g_ops.toast(t->title, t->msg);
        free(t);
        t = n;
    }
}

/* The list the UI sees leaves out removed plugins (#400). */
int evo_plugins_count(void)
{
    int n = 0;
    for (int i = 0; i < g_count; ++i) n += !g_recs[i].removed;
    return n;
}

int evo_plugins_info(int index, evo_plugin_info_t *out)
{
    if (index < 0 || !out) return -1;
    for (int i = 0; i < g_count; ++i) {
        if (g_recs[i].removed) continue;
        if (index-- > 0) continue;
        pthread_mutex_lock(&g_mu);
        *out = g_recs[i].info;
        pthread_mutex_unlock(&g_mu);
        return 0;
    }
    return -1;
}

/* #400: (re)load <root>/<id>/ after the Marketplace installed or updated it. */
int evo_plugins_reload(const char *id, char *err, size_t errcap)
{
    if (!g_inited || !id || !id[0]) return -1;
    char dir[256], path[320];
    snprintf(dir, sizeof dir, "%s/%s", g_root, id);
    snprintf(path, sizeof path, "%s/plugin.json", dir);
    char *json = read_file(path, MANIFEST_MAX, NULL);
    if (!json) {
        if (err && errcap) snprintf(err, errcap, "plugin.json missing");
        return -1;
    }
    evo_plugin_manifest_t m;
    char why[160];
    const int rc = evo_plugin_manifest_parse(json, g_version, &m, why, sizeof why);
    free(json);
    if (rc != 0 || strcmp(m.id, id) != 0) {
        if (err && errcap) snprintf(err, errcap, "%s", rc != 0 ? why : "folder name is not the plugin id");
        return -1;
    }
    int i = find_any_id(id);
    if (i >= 0 && g_recs[i].bi && evo_semver_cmp(m.version, g_recs[i].bversion) <= 0) {
        if (err && errcap) snprintf(err, errcap, "the built-in copy (%s) is as new", g_recs[i].bversion);
        return -1;
    }
    if (i >= 0) {
        stop_worker(i, -1);
    } else {
        if (!new_rec()) {
            if (err && errcap) snprintf(err, errcap, "too many plugins");
            return -1;
        }
        i = g_count - 1;
    }
    rec_t *r = &g_recs[i];
    pthread_mutex_lock(&g_mu);
    rec_use_folder(r, &m, dir);
    r->info.error[0] = 0;
    r->info.state = EVO_PLUGIN_STATE_OFF;
    r->removed = 0;
    r->info.enabled = state_enabled(id);
    pthread_mutex_unlock(&g_mu);
    if (r->info.enabled) start_worker(i);
    plog(id, 0, "loaded %s from the Marketplace%s", m.version, "");
    return 0;
}

/* #400: the Marketplace deleted <root>/<id>/: stop it and hide it. */
int evo_plugins_forget(const char *id)
{
    const int i = find_id(id ? id : "");
    if (i < 0 || g_recs[i].native) return -1;   /* a native is part of EVO */
    rec_t *r = &g_recs[i];
    if (r->bi) {
        /* #401: drop the installed copy, run the built-in one again */
        if (!r->info.updated) return -1;
        evo_plugin_manifest_t m;
        char err[160];
        if (evo_plugin_manifest_parse(g_builtins[r->bi - 1].manifest, g_version, &m, err, sizeof err) != 0)
            return -1;
        stop_worker(i, EVO_PLUGIN_STATE_OFF);
        pthread_mutex_lock(&g_mu);
        rec_use_builtin(r, &m, r->bi);
        r->info.error[0] = 0;
        pthread_mutex_unlock(&g_mu);
        if (r->info.enabled) start_worker(i);
        plog(id, 0, "back to the built-in %s%s", m.version, "");
        return 0;
    }
    stop_worker(i, EVO_PLUGIN_STATE_OFF);
    pthread_mutex_lock(&g_mu);
    g_recs[i].removed = 1;
    pthread_mutex_unlock(&g_mu);
    return 0;
}

const char *evo_plugins_root(void) { return g_root; }
const char *evo_plugins_evo_version(void) { return g_version; }

int evo_plugins_set_enabled(const char *id, int on)
{
    const int i = find_id(id ? id : "");
    if (i < 0 || g_recs[i].info.state == EVO_PLUGIN_STATE_INVALID) return -1;
    rec_t *r = &g_recs[i];
    r->info.enabled = on ? 1 : 0;
    ++g_revision;
    state_save();
    if (on) {
        stop_worker(i, -1);            /* a failed one gets a fresh start */
        start_worker(i);
    } else {
        stop_worker(i, EVO_PLUGIN_STATE_OFF);
        pthread_mutex_lock(&g_mu);
        r->info.error[0] = 0;
        pthread_mutex_unlock(&g_mu);
    }
    return 0;
}

static int enqueue(int i, const char *fn, const char *args_json, evo_plugin_result_cb cb, void *user)
{
    job_t *j = (job_t *)calloc(1, sizeof *j);
    if (!j) return -1;
    j->fn = strdup(fn);
    j->args = args_json ? strdup(args_json) : NULL;
    if (!j->fn || (args_json && !j->args)) { free(j->fn); free(j->args); free(j); return -1; }
    j->cb = cb;
    j->user = user;
    /* g_mu keeps the worker from unhooking and freeing itself meanwhile; if
     * it is on its way out, its exit path fails this job like the others. */
    pthread_mutex_lock(&g_mu);
    worker_t *w = g_recs[i].w;
    const int st = g_recs[i].info.state;
    int ok = w && (st == EVO_PLUGIN_STATE_RUNNING || st == EVO_PLUGIN_STATE_LOADING);
    if (ok) {
        pthread_mutex_lock(&w->mu);
        ok = w->depth < QUEUE_MAX;
        if (ok) {
            if (w->tail) w->tail->next = j; else w->head = j;
            w->tail = j;
            ++w->depth;
            pthread_cond_signal(&w->cv);
        }
        pthread_mutex_unlock(&w->mu);
    }
    pthread_mutex_unlock(&g_mu);
    if (!ok) { free(j->fn); free(j->args); free(j); return -1; }
    return 0;
}

int evo_plugins_call(const char *id, const char *fn, const char *args_json,
                     evo_plugin_result_cb cb, void *user)
{
    const int i = find_id(id ? id : "");
    if (i < 0 || !fn) return -1;
    return enqueue(i, fn, args_json, cb, user);
}

static int rec_has_kind(const rec_t *r, const char *kind)
{
    for (int k = 0; k < r->m.kind_count; ++k)
        if (strcmp(r->m.kinds[k], kind) == 0) return 1;
    return 0;
}

static int rec_takes_calls(const rec_t *r)    /* under g_mu */
{
    const int st = r->info.state;
    return r->w && (st == EVO_PLUGIN_STATE_RUNNING || st == EVO_PLUGIN_STATE_LOADING);
}

int evo_plugins_has_kind(const char *kind)
{
    if (!g_inited || !kind) return 0;
    int any = 0;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_count && !any; ++i)
        any = rec_takes_calls(&g_recs[i]) && rec_has_kind(&g_recs[i], kind);
    pthread_mutex_unlock(&g_mu);
    return any;
}

int evo_plugins_notify(const char *kind, const char *fn, const char *args_json)
{
    if (!g_inited || !kind || !fn) return 0;
    int n = 0;
    for (int i = 0; i < g_count; ++i)
        if (rec_has_kind(&g_recs[i], kind) && enqueue(i, fn, args_json, NULL, NULL) == 0) ++n;
    return n;
}

int evo_plugins_url_allowed(const char *id, const char *url)
{
    const int i = find_id(id ? id : "");
    return i >= 0 && evo_plugin_url_allowed(&g_recs[i].m, url);
}

int evo_plugins_list_kind(const char *kind, char ids[][EVO_PLUGIN_ID_MAX], char names[][64], int max)
{
    if (!g_inited || !kind || max <= 0) return 0;
    int n = 0;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_count && n < max; ++i) {
        /* a data-only theme (#399) has no worker but is running all the same */
        const int up = rec_takes_calls(&g_recs[i]) ||
                       (g_recs[i].data_only && g_recs[i].info.state == EVO_PLUGIN_STATE_RUNNING);
        if (!up || !rec_has_kind(&g_recs[i], kind)) continue;
        if (ids) snprintf(ids[n], EVO_PLUGIN_ID_MAX, "%s", g_recs[i].info.id);
        if (names) snprintf(names[n], 64, "%s", g_recs[i].info.name);
        ++n;
    }
    pthread_mutex_unlock(&g_mu);
    return n;
}

/* A call a worker thread waits for. Two owners, the waiter and the result
 * callback; whoever lets go last frees it, so a waiter that gave up early
 * never leaves the callback writing into freed memory. */
struct evo_plugin_pending {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    int   refs, done, ok;
    char *json;
    char  err[160];
};

static void pending_release(evo_plugin_pending_t *p)   /* p->mu held; unlocks */
{
    const int last = --p->refs == 0;
    pthread_mutex_unlock(&p->mu);
    if (!last) return;
    pthread_mutex_destroy(&p->mu);
    pthread_cond_destroy(&p->cv);
    free(p->json);
    free(p);
}

static void pending_cb(int ok, const char *json, const char *err, void *user)
{
    evo_plugin_pending_t *p = (evo_plugin_pending_t *)user;
    pthread_mutex_lock(&p->mu);
    p->done = 1;
    p->ok = ok;
    p->json = ok && json ? strdup(json) : NULL;
    snprintf(p->err, sizeof p->err, "%s", err ? err : "");
    pthread_cond_signal(&p->cv);
    pending_release(p);
}

evo_plugin_pending_t *evo_plugins_call_async(const char *id, const char *fn, const char *args_json)
{
    evo_plugin_pending_t *p = (evo_plugin_pending_t *)calloc(1, sizeof *p);
    if (!p) return NULL;
    pthread_mutex_init(&p->mu, NULL);
    pthread_cond_init(&p->cv, NULL);
    p->refs = 2;
    if (evo_plugins_call(id, fn, args_json, pending_cb, p) != 0) {
        pthread_mutex_destroy(&p->mu);
        pthread_cond_destroy(&p->cv);
        free(p);
        return NULL;
    }
    return p;
}

int evo_plugins_pending_wait(evo_plugin_pending_t *p, int timeout_ms, char **out_json, char *err, int errcap)
{
    if (out_json) *out_json = NULL;
    if (!p) {
        if (err && errcap > 0) snprintf(err, (size_t)errcap, "not running");
        return 0;
    }
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);   /* the clock pthread_cond_timedwait uses */
    until.tv_sec += timeout_ms / 1000;
    until.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) { until.tv_sec += 1; until.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&p->mu);
    while (!p->done)
        if (pthread_cond_timedwait(&p->cv, &p->mu, &until) != 0) break;
    const int ok = p->done && p->ok;
    if (ok && out_json) { *out_json = p->json; p->json = NULL; }
    if (err && errcap > 0)
        snprintf(err, (size_t)errcap, "%s", !p->done ? "timed out" : p->err);
    pending_release(p);
    return ok;
}

int evo_plugins_call_kind(const char *kind, const char *fn, const char *args_json,
                          evo_plugin_result_cb cb, void *user)
{
    if (!g_inited || !kind || !fn) return 0;
    int n = 0;
    for (int i = 0; i < g_count; ++i)
        if (rec_has_kind(&g_recs[i], kind) && enqueue(i, fn, args_json, cb, user) == 0) ++n;
    return n;
}
