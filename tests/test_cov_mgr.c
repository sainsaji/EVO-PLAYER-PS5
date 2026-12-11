/*
 * tests/test_cov_mgr.c - the provider registry (evo_provider_mgr.c): the
 * vtable checks a provider must pass at start-up, the enable flags file,
 * init / rebind / shutdown over the real table, and the resolver chain that
 * hands a link a provider cannot play to the next enabled resolver. Also
 * Nuvio's source handling through its vtable (provider_nuvio.c).
 *
 * The registry source is included here to reach vtable_ok, load_state and the
 * chain steps, so it is not in run_tests.sh's SRCS on its own. Nothing goes
 * over the network: the chain's resolver is Xtream, which builds its stream
 * URLs without a request.
 */

#include "../projects/evoplayer/addons/src/evo_provider_mgr.c"

#include "provider_stremio.h"

#include <stdio.h>
#include <string.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

static int  mg_noop_i(void) { return 0; }
static void mg_noop_v(void) { }
static int  mg_auth(evo_provider_auth_cb cb, void *ud) { (void)cb; (void)ud; return 0; }
static int  mg_list(const char *p, int pg, evo_provider_items_cb cb, void *ud) { (void)p; (void)pg; (void)cb; (void)ud; return 0; }
static int  mg_resolve(const char *id, evo_provider_resolve_cb cb, void *ud) { (void)id; (void)cb; (void)ud; return 0; }
static void mg_progress(const char *id, int64_t a, int64_t b, evo_provider_play_state_t s) { (void)id; (void)a; (void)b; (void)s; }
static const char *mg_str(void) { return ""; }
static int  mg_set(const char *v) { (void)v; return 0; }

static const char *mg_why(const evo_provider_t *p)
{
    const char *why = "";
    return vtable_ok(p, &why) ? "ok" : why;
}

static void mg_vtables(void)
{
    TEST_START("Providers: vtable checks at start-up");
    evo_provider_t p;
    memset(&p, 0, sizeof p);
    p.id = "fake"; p.name = "Fake"; p.api_version = EVO_PROVIDER_API_VERSION;
    p.init = mg_noop_i; p.shutdown = mg_noop_v; p.is_configured = mg_noop_i;
    p.caps = EVO_PROVIDER_CAP_CATALOG; p.list_catalog = mg_list;
    TEST_ASSERT(!strcmp(mg_why(&p), "ok"), "complete");

    TEST_ASSERT(!strcmp(mg_why(NULL), "null vtable"), "null");
    evo_provider_t q = p; q.id = "Bad Id";
    TEST_ASSERT(!strcmp(mg_why(&q), "invalid id"), "id");
    q = p; q.name = "";
    TEST_ASSERT(!strcmp(mg_why(&q), "no name"), "name");
    q = p; q.api_version = 99;
    TEST_ASSERT(!strcmp(mg_why(&q), "api_version"), "api");
    q = p; q.shutdown = NULL;
    TEST_ASSERT(!strcmp(mg_why(&q), "missing lifecycle"), "lifecycle");

    static const struct { unsigned cap; const char *why; } caps[] = {
        { EVO_PROVIDER_CAP_AUTH, "CAP_AUTH no auth" },
        { EVO_PROVIDER_CAP_CATALOG, "CAP_CATALOG no list_catalog" },
        { EVO_PROVIDER_CAP_SEARCH, "CAP_SEARCH no search" },
        { EVO_PROVIDER_CAP_RESOLVE, "CAP_RESOLVE no resolve" },
        { EVO_PROVIDER_CAP_PROGRESS, "CAP_PROGRESS no report_progress" },
        { EVO_PROVIDER_CAP_UI, "CAP_UI no ui_bundle_url" },
        { EVO_PROVIDER_CAP_WEBUI, "CAP_WEBUI no web_ui_url" },
        { EVO_PROVIDER_CAP_CONFIG, "CAP_CONFIG no get/set_source" },
    };
    for (size_t i = 0; i < sizeof caps / sizeof caps[0]; ++i) {
        memset(&q, 0, sizeof q);
        q.id = "fake"; q.name = "Fake"; q.api_version = EVO_PROVIDER_API_VERSION;
        q.init = mg_noop_i; q.shutdown = mg_noop_v; q.is_configured = mg_noop_i;
        q.caps = caps[i].cap;
        TEST_ASSERT(!strcmp(mg_why(&q), caps[i].why), caps[i].why);
    }
    /* Every slot filled for every bit passes. */
    q.caps = EVO_PROVIDER_CAP_AUTH | EVO_PROVIDER_CAP_CATALOG | EVO_PROVIDER_CAP_SEARCH |
             EVO_PROVIDER_CAP_RESOLVE | EVO_PROVIDER_CAP_PROGRESS | EVO_PROVIDER_CAP_UI |
             EVO_PROVIDER_CAP_WEBUI | EVO_PROVIDER_CAP_CONFIG;
    q.auth = mg_auth; q.list_catalog = mg_list; q.search = mg_list; q.resolve = mg_resolve;
    q.report_progress = mg_progress; q.ui_bundle_url = mg_str; q.web_ui_url = mg_str;
    q.get_source = mg_str; q.set_source = mg_set;
    TEST_ASSERT(!strcmp(mg_why(&q), "ok"), "all caps");
    q.caps = 0;
    TEST_ASSERT(!strcmp(mg_why(&q), "no capabilities"), "no caps");

    /* The real table passes, with unique ids. */
    for (int i = 0; i < evo_provider_count(); ++i) {
        const evo_provider_t *r = evo_provider_at(i);
        TEST_ASSERT(r && !strcmp(mg_why(r), "ok"), r ? r->id : "null");
        TEST_ASSERT(evo_provider_find(r->id) == r, "find by id");
    }
    TEST_ASSERT(evo_provider_at(-1) == NULL && evo_provider_at(evo_provider_count()) == NULL, "at bounds");
    TEST_ASSERT(evo_provider_find("nope") == NULL && evo_provider_find(NULL) == NULL, "unknown id");
    TEST_PASS();
}

static void mg_state_and_lifecycle(void)
{
    TEST_START("Providers: enable flags file, init, rebind, shutdown");
    int saved[PROVIDER_COUNT];
    memcpy(saved, g_enabled, sizeof saved);

    FILE *f = fopen(evo_data_path(STATE_FILE), "w");
    fprintf(f, "iptv \t=1\nnoequals\nbogus=1\nxtream=0\njellyfin=7\n");
    fclose(f);
    load_state();
    TEST_ASSERT(evo_provider_is_enabled("iptv") && !evo_provider_is_enabled("xtream") &&
                evo_provider_is_enabled("jellyfin"), "flags read, key trimmed");
    TEST_ASSERT(!evo_provider_is_enabled("bogus") && !evo_provider_is_enabled(NULL), "unknown ids off");

    evo_provider_set_enabled("xtream", 1);
    evo_provider_set_enabled("bogus", 1);          /* ignored */
    memset(g_enabled, 0, sizeof g_enabled);
    load_state();
    TEST_ASSERT(evo_provider_is_enabled("xtream") && evo_provider_is_enabled("iptv"), "saved and read back");

    /* Without the file, a provider is enabled when it is configured. */
    remove(evo_data_path(STATE_FILE));
    load_state();
    for (int i = 0; i < PROVIDER_COUNT; ++i)
        TEST_ASSERT(g_enabled[i] == PROVIDERS[i]->is_configured(), PROVIDERS[i]->id);

    g_initialised = 0;
    int n = evo_provider_mgr_init();
    TEST_ASSERT(n == PROVIDER_COUNT && g_initialised, "every provider registered");
    TEST_ASSERT(evo_provider_mgr_init() == n, "second init is a no-op");
    evo_provider_mgr_rebind();
    TEST_ASSERT(g_initialised, "rebind keeps it up");
    evo_provider_mgr_shutdown();
    TEST_ASSERT(!g_initialised, "shut down");
    evo_provider_mgr_shutdown();                   /* twice is fine */
    evo_provider_mgr_rebind();                     /* not up: rebind inits */
    TEST_ASSERT(g_initialised, "rebind when down inits");

    evo_provider_set_paused(5);
    TEST_ASSERT(evo_provider_is_paused() == 1, "paused");
    evo_provider_set_paused(0);
    evo_provider_set_row_limit(-3);
    TEST_ASSERT(evo_provider_row_limit() == 0, "row limit floor");

    char host[16];
    int port = 0, tls = 0;
    TEST_ASSERT(evo_provider_parse_web_source("http://bad_host", host, sizeof host, &port, &tls, 80) == -1, "bad character");
    TEST_ASSERT(evo_provider_parse_web_source("http://h:99999", host, sizeof host, &port, &tls, 80) == -1, "bad port");
    TEST_ASSERT(evo_provider_parse_web_source(" https://h.lan/x", host, sizeof host, &port, &tls, 80) == 0 &&
                !strcmp(host, "h.lan") && port == 443 && tls == 1, "https default port");

    memcpy(g_enabled, saved, sizeof saved);
    remove(evo_data_path(STATE_FILE));
    TEST_PASS();
}

/* ---- the resolver chain ---- */

static int mg_done, mg_ok, mg_count;
static char mg_url[512];
static void mg_cb(int ok, const evo_stream_choice_t *c, int n, void *ud)
{
    (void)ud;
    mg_done++; mg_ok = ok; mg_count = n;
    snprintf(mg_url, sizeof mg_url, "%s", (c && n > 0) ? c[0].url : "");
}

static void mg_only(const char *id)
{
    for (int i = 0; i < PROVIDER_COUNT; ++i)
        g_enabled[i] = id && !strcmp(PROVIDERS[i]->id, id);
}

static chain_t *mg_chain(const char *origin, const char *pending)
{
    chain_t *st = (chain_t *)calloc(1, sizeof *st);
    snprintf(st->origin, sizeof st->origin, "%s", origin);
    snprintf(st->pending_url, sizeof st->pending_url, "%s", pending ? pending : "");
    st->cb = mg_cb;
    return st;
}

static void mg_chain_tests(void)
{
    TEST_START("Providers: resolver chain");
    int saved[PROVIDER_COUNT];
    memcpy(saved, g_enabled, sizeof saved);
    const evo_provider_t *xt = evo_provider_find("xtream");
    TEST_ASSERT(xt && xt->set_source("127.0.0.1:9:u:p") == 0, "xtream account (no request is made)");

    /* Its own provider plays it: one step. */
    mg_only("xtream");
    mg_done = 0;
    TEST_ASSERT(evo_provider_resolve_chain("xtream", "vod_stream:5:mkv", mg_cb, NULL) == 0, "chain started");
    TEST_ASSERT(mg_done == 1 && mg_ok && mg_count == 1 && !strcmp(mg_url, "http://127.0.0.1:9/movie/u/p/5.mkv"), "played");
    TEST_ASSERT(evo_provider_resolve_chain("xtream", "nonsense", mg_cb, NULL) == -3, "refused by its provider");
    TEST_ASSERT(evo_provider_resolve_chain("nope", "x", mg_cb, NULL) == -1 &&
                evo_provider_resolve_chain("xtream", "", mg_cb, NULL) == -1 &&
                evo_provider_resolve_chain("xtream", NULL, mg_cb, NULL) == -1, "bad args");
    mg_only(NULL);
    TEST_ASSERT(evo_provider_resolve_chain("xtream", "vod_stream:5", mg_cb, NULL) == -1, "disabled");

    /* A choice that needs a resolver goes to the next enabled one (not the origin). */
    mg_only("xtream");
    evo_stream_choice_t ch[2];
    memset(ch, 0, sizeof ch);
    snprintf(ch[0].url, sizeof ch[0].url, "vod_stream:7:mp4");
    ch[0].needs_resolver = 1;
    snprintf(ch[1].url, sizeof ch[1].url, "vod_stream:8:mp4");
    ch[1].needs_resolver = 1;
    mg_done = 0;
    on_resolved(1, ch, 2, mg_chain("iptv", NULL));
    TEST_ASSERT(mg_done == 1 && mg_ok && !strcmp(mg_url, "http://127.0.0.1:9/movie/u/p/7.mp4"), "handed to xtream");

    /* A playable choice anywhere in the list wins over ones that need resolving. */
    ch[1].needs_resolver = 0;
    mg_done = 0;
    on_resolved(1, ch, 2, mg_chain("iptv", NULL));
    TEST_ASSERT(mg_done == 1 && mg_ok && mg_count == 2 && !strcmp(mg_url, "vod_stream:7:mp4"), "playable: whole list back");

    /* The origin is never asked again; no other resolver: failure. */
    ch[1].needs_resolver = 1;
    mg_done = 0;
    on_resolved(1, ch, 2, mg_chain("xtream", NULL));
    TEST_ASSERT(mg_done == 1 && !mg_ok && mg_count == 0, "origin skipped");

    /* A resolver that has nothing: the next one is tried, then failure. */
    mg_done = 0;
    on_resolved(0, NULL, 0, mg_chain("iptv", "unknown-link"));
    TEST_ASSERT(mg_done == 1 && !mg_ok, "nothing anywhere");
    mg_done = 0;
    on_resolved(0, NULL, 0, mg_chain("iptv", NULL));
    TEST_ASSERT(mg_done == 1 && !mg_ok, "first step had nothing");

    /* Hop limit: a resolver that keeps answering with links stops the chain. */
    chain_t *st = mg_chain("iptv", NULL);
    st->hops = CHAIN_MAX_HOPS;
    mg_done = 0;
    on_resolved(1, ch, 1, st);
    TEST_ASSERT(mg_done == 1 && !mg_ok, "hop limit");

    int needs = -1;
    TEST_ASSERT(pick(ch, 0, &needs) == -1 && needs == 1, "empty list");

    xt->set_source("");
    memcpy(g_enabled, saved, sizeof saved);
    remove(evo_data_path(STATE_FILE));
    TEST_PASS();
}

static void mg_nuvio(void)
{
    TEST_START("Nuvio: source, config file, web address");
    const evo_provider_t *nv = evo_provider_find("nuvio");
    TEST_ASSERT(nv && nv->set_source("") == 0, "cleared");
    TEST_ASSERT(!nv->get_source()[0] && !nv->is_configured() && !nv->web_ui_url()[0], "nothing set, nothing bundled");
    TEST_ASSERT(!strcmp(evo_nuvio_store_file(), "webui/local_8686.json"), "built-in page store");

    TEST_ASSERT(nv->set_source("https://nuvio.example/") == 0, "https");
    TEST_ASSERT(!strcmp(nv->get_source(), "https://nuvio.example:443") && !strcmp(nv->web_ui_url(), nv->get_source()) &&
                nv->is_configured(), "https address");
    TEST_ASSERT(!strcmp(evo_nuvio_store_file(), "webui/nuvio.example_443.json"), "site store");
    TEST_ASSERT(nv->set_source("http://10.0.0.2:8080") == 0 && !strcmp(nv->get_source(), "http://10.0.0.2:8080"), "port");
    TEST_ASSERT(nv->set_source("bad_host!") == -1 && !strcmp(nv->get_source(), "http://10.0.0.2:8080"), "junk refused");

    TEST_ASSERT(nv->init() == 0 && !strcmp(nv->get_source(), "http://10.0.0.2:8080"), "read back");
    FILE *f = fopen(evo_data_path("nuvio.conf"), "w");
    fprintf(f, "host=box.lan\r\nport=99999\nhttps=1\nother=x\n");
    fclose(f);
    TEST_ASSERT(nv->init() == 0 && !strcmp(nv->get_source(), "https://box.lan:80"), "bad port kept at default");
    nv->shutdown();
    TEST_ASSERT(nv->set_source("") == 0 && nv->init() == 0 && !nv->get_source()[0], "cleared again");
    TEST_PASS();
}

void test_cov_mgr(void)
{
    mg_vtables();
    mg_state_and_lifecycle();
    mg_chain_tests();
    mg_nuvio();
}
