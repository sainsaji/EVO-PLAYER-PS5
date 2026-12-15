/*
 * tests/test_cov_yt_link.c - the full-length YouTube resolver, without a network.
 *
 * evo_yt_link.c is included here (and is not in run_tests.sh's SRCS on its
 * own) so that:
 *   - its two HTTP calls go to a canned route table (yt_shim_get / _post);
 *   - the yt-dlp-ejs blobs are swapped for a tiny fake `jsc()`, so the C side
 *     (request building, result parsing, the player cache, every failure path)
 *     runs in real QuickJS without YouTube's real player script.
 * The fake solver reverses the challenge; markers in the player text make it
 * throw (THROW), answer an error (SOLVER_ERR) or fail the n request (N_ERR).
 */

#include "evo_net.h"

int yt_shim_get(const char *url, const char **h, int nh, char **body, size_t *len, int *status);
int yt_shim_post(const char *url, const char *data, const char **h, int nh, char **body, size_t *len, int *status);
#define evo_net_http_get_sync  yt_shim_get
#define evo_net_http_post_sync yt_shim_post
#define evo_ytjs_lib      yt_fake_lib
#define evo_ytjs_lib_len  yt_fake_lib_len
#define evo_ytjs_core     yt_fake_core
#define evo_ytjs_core_len yt_fake_core_len
#include "../projects/evoplayer/addons/src/evo_yt_link.c"
#undef evo_net_http_get_sync
#undef evo_net_http_post_sync

#include <stdio.h>
#include <string.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

/* ---- the fake solver --------------------------------------------------- */

const unsigned char yt_fake_lib[] = "var lib = { marker: 1 };";
const unsigned long yt_fake_lib_len = sizeof(yt_fake_lib) - 1;

const unsigned char yt_fake_core[] =
    "function jsc(input) {\n"
    "  var p = input.player !== undefined ? input.player : input.preprocessed_player;\n"
    "  if (p.indexOf('THROW') >= 0) throw new Error('boom');\n"
    "  if (p.indexOf('SOLVER_ERR') >= 0) return { type: 'error', error: 'bad player' };\n"
    "  if (p.indexOf('N_ERR') >= 0) return { type: 'result', responses: [{ type: 'error', error: 'no n' }] };\n"
    "  var ch = input.requests[0].challenges[0];\n"
    "  var data = {}; data[ch] = ch.split('').reverse().join('');\n"
    "  var out = { type: 'result', responses: [{ type: 'result', data: data }] };\n"
    "  if (input.output_preprocessed) out.preprocessed_player = 'PRE:' + p;\n"
    "  return out;\n"
    "}\n";
const unsigned long yt_fake_core_len = sizeof(yt_fake_core) - 1;

/* ---- canned network ---------------------------------------------------- */

static const char *r_api, *r_player, *r_page, *r_resp;  /* NULL = the request fails */
static int r_resp_status;
static int n_player_gets, n_posts, last_post_nh;
static char last_post[4096];

static int give(const char *text, int status, char **body, size_t *len, int *st)
{
    *body = NULL;
    *len = 0;
    *st = 0;
    if (!text) return EVO_NET_ERR_CONNECT;
    *body = strdup(text);
    *len = strlen(text);
    *st = status;
    return EVO_NET_OK;
}

int yt_shim_get(const char *url, const char **h, int nh, char **body, size_t *len, int *status)
{
    (void)h; (void)nh;
    if (strstr(url, "/iframe_api")) return give(r_api, 200, body, len, status);
    if (strstr(url, "/s/player/")) { n_player_gets++; return give(r_player, 200, body, len, status); }
    if (strstr(url, "/embed/")) return give(r_page, 200, body, len, status);
    return give(NULL, 0, body, len, status);
}

int yt_shim_post(const char *url, const char *data, const char **h, int nh, char **body, size_t *len, int *status)
{
    (void)url; (void)h;
    n_posts++;
    last_post_nh = nh;
    snprintf(last_post, sizeof last_post, "%s", data ? data : "");
    return give(r_resp, r_resp_status, body, len, status);
}

/* ---- fixtures ---------------------------------------------------------- */

static const char API_OK[] = "var a='https://www.youtube.com/s/player\\/zz/x'; var b='/s/player\\/0123abcd\\/www-widgetapi.vflset';";
static const char PLAYER_OK[] = "var cfg={sts:1, signatureTimestamp : 20123};";
static const char PAGE_OK[] =
    "<script>ytcfg.set ('x'); ytcfg.set(\"y\"); ytcfg.set({\"a\":\"}{\"});"
    "ytcfg.set({\"INNERTUBE_CONTEXT\":{\"client\":{\"clientName\":\"WEB_EMBEDDED_PLAYER\"},"
    "\"thirdParty\":{\"embedUrl\":\"https://old/\",\"embeddedPlayerContext\":\"enc\"}},"
    "\"INNERTUBE_CONTEXT_CLIENT_VERSION\":\"1.20261201.00.00\",\"VISITOR_DATA\":\"Cgt2aXM\","
    "\"WEB_PLAYER_CONTEXT_CONFIGS\":{\"WEB_PLAYER_CONTEXT_CONFIG_ID_EMBEDDED_PLAYER\":"
    "{\"encryptedHostFlags\":\"Zmxh_Z3M=\"}}});</script>";
static const char RESP_OK[] =
    "{\"playabilityStatus\":{\"status\":\"OK\"},\"videoDetails\":{\"title\":\"Big Buck Bunny\"},"
    "\"streamingData\":{\"hlsManifestUrl\":\"https://manifest.example/api/n/abcDEF_-9/file/index.m3u8\"}}";

static void reset(void)
{
    remove(evo_data_path(YT_CACHE_LEAF));
    remove(evo_data_path(YT_CACHE_LEAF ".tmp"));
    r_api = API_OK;
    r_player = PLAYER_OK;
    r_page = PAGE_OK;
    r_resp = RESP_OK;
    r_resp_status = 200;
    n_player_gets = n_posts = last_post_nh = 0;
    last_post[0] = 0;
}

static void write_cache(const char *head, const char *script)
{
    FILE *f = fopen(evo_data_path(YT_CACHE_LEAF), "wb");
    if (!f) return;
    fputs(head, f);
    fputs(script, f);
    fclose(f);
}

static int resolve(char *url, size_t cap, char *title, size_t tcap)
{
    return evo_yt_resolve_full("aqz-KE-bpKQ", url, cap, title, tcap);
}

/* ---- tests ------------------------------------------------------------- */

static void test_full_then_cached(void)
{
    TEST_START("yt resolve: full player, n solved, cache filled");
    reset();
    char url[512], title[64];
    TEST_ASSERT(resolve(url, sizeof url, title, sizeof title) == 0, "resolve");
    TEST_ASSERT(strcmp(url, "https://manifest.example/api/n/9-_FEDcba/file/index.m3u8") == 0, "n swapped");
    TEST_ASSERT(strcmp(title, "Big Buck Bunny") == 0, "title");
    TEST_ASSERT(n_player_gets == 1, "one player fetch");
    TEST_ASSERT(strstr(last_post, "\"signatureTimestamp\":20123") != NULL, "sts in body");
    TEST_ASSERT(strstr(last_post, "\"encryptedHostFlags\":\"Zmxh_Z3M=\"") != NULL, "flags in body");
    TEST_ASSERT(strstr(last_post, "https://www.reddit.com/") != NULL, "embedUrl replaced");
    TEST_ASSERT(strstr(last_post, "\"embeddedPlayerContext\":\"enc\"") != NULL, "encctx kept");
    TEST_ASSERT(last_post_nh == 6, "visitor header sent");
    long sts = 0;
    char *pre = cache_load("0123abcd", &sts);
    TEST_ASSERT(pre && sts == 20123 && strncmp(pre, "PRE:", 4) == 0, "cache written");
    free(pre);
    TEST_ASSERT(cache_load("ffffffff", &sts) == NULL, "other player id misses");

    /* Second run: sts and the solve both come from the cache. */
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) == 0, "cached resolve");
    TEST_ASSERT(n_player_gets == 1, "no second player fetch");
    TEST_ASSERT(strstr(url, "/n/9-_FEDcba/") != NULL, "cached n");
    TEST_PASS();
}

static void test_no_n_plain_context(void)
{
    TEST_START("yt resolve: no /n/, bare context, no extras");
    reset();
    r_page = "ytcfg.set({\"INNERTUBE_CONTEXT\":{\"thirdParty\":\"junk\"},"
             "\"WEB_PLAYER_CONTEXT_CONFIGS\":{\"WEB_PLAYER_CONTEXT_CONFIG_ID_EMBEDDED_PLAYER\":"
             "{\"encryptedHostFlags\":\"bad flag!\"}}})";
    r_resp = "{\"playabilityStatus\":{\"status\":\"OK\"},"
             "\"streamingData\":{\"hlsManifestUrl\":\"https://m.example/plain.m3u8\"}}";
    char url[256], title[32] = "stale";
    TEST_ASSERT(resolve(url, sizeof url, title, sizeof title) == 0, "resolve");
    TEST_ASSERT(strcmp(url, "https://m.example/plain.m3u8") == 0, "manifest as is");
    TEST_ASSERT(title[0] == 0, "no title");
    TEST_ASSERT(strstr(last_post, "encryptedHostFlags") == NULL, "bad flags dropped");
    TEST_ASSERT(strstr(last_post, "\"thirdParty\":{\"embedUrl\"") != NULL, "thirdParty rebuilt");
    TEST_ASSERT(last_post_nh == 5, "no visitor header");
    TEST_PASS();
}

static void test_stale_cache(void)
{
    TEST_START("yt resolve: broken caches fall back to the player");
    char url[512];
    reset();
    write_cache("garbage line\n", "x");
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) == 0, "bad header ignored");
    TEST_ASSERT(n_player_gets == 1, "fetched player");

    reset();
    write_cache("id=0123abcd sts=0\n", "x");
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) == 0, "sts 0 ignored");

    reset();
    write_cache("id=0123abcd sts=20123\n", "");
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) == 0, "empty script ignored");

    /* The cached script no longer solves: the full player takes over. */
    reset();
    write_cache("id=0123abcd sts=20123\n", "N_ERR");
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) == 0, "stale cache");
    TEST_ASSERT(n_player_gets == 1, "player fetched for the solve");
    TEST_ASSERT(strstr(url, "/n/9-_FEDcba/") != NULL, "solved by full player");
    TEST_PASS();
}

static void test_early_failures(void)
{
    TEST_START("yt resolve: id, iframe_api, player failures");
    char url[256];
    reset();
    TEST_ASSERT(evo_yt_resolve_full("not an id at all", url, sizeof url, NULL, 0) != 0, "bad id");
    TEST_ASSERT(evo_yt_resolve_full("aqz-KE-bpKQ", NULL, 0, NULL, 0) != 0, "no out");
    r_api = NULL;
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) != 0, "iframe_api down");
    reset();
    r_api = "no version here: player/12/ player\\/0123abcz\\/ player/0123abcd!";
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) != 0, "no player id");
    reset();
    r_player = NULL;
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) != 0, "player down");
    reset();
    r_player = "var a={sts:123456, signatureTimestamp:x};";
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) != 0, "no sts");
    reset();
    r_player = "var a={sts:20123}; SOLVER_ERR";
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) != 0, "solver error");
    reset();
    r_player = "var a={sts:20123}; THROW";
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) != 0, "solver throws");
    TEST_ASSERT(n_posts == 0, "never reached the player API");
    TEST_PASS();
}

static void test_api_failures(void)
{
    TEST_START("yt resolve: embed page and player API failures");
    char url[256];
    reset();
    r_page = NULL;
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) != 0, "embed down");
    reset();
    r_page = "ytcfg.set({\"PLAYER\":1}); ytcfg.set({\"open\":";
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) != 0, "no INNERTUBE_CONTEXT");
    reset();
    r_resp = NULL;
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) != 0, "API down");
    reset();
    r_resp_status = 403;
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) != 0, "API 403");
    reset();
    r_resp = "not json";
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) != 0, "API not JSON");
    reset();
    r_resp = "{\"playabilityStatus\":{\"status\":\"LOGIN_REQUIRED\",\"reason\":\"Sign in\"}}";
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) != 0, "not playable");
    reset();
    r_resp = "{}";
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) != 0, "no status");
    reset();
    r_resp = "{\"playabilityStatus\":{\"status\":\"OK\"},\"streamingData\":{\"hlsManifestUrl\":\"\"}}";
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) != 0, "no manifest");
    TEST_PASS();
}

static void test_manifest_failures(void)
{
    TEST_START("yt resolve: manifest and n failures");
    char url[256];
    static char long_resp[EVO_NET_MAX_URL + 256];
    reset();
    int n = snprintf(long_resp, sizeof long_resp,
                     "{\"playabilityStatus\":{\"status\":\"OK\"},\"streamingData\":{\"hlsManifestUrl\":\"https://m/");
    for (int i = 0; i < EVO_NET_MAX_URL; ++i) long_resp[n++] = 'a';
    snprintf(long_resp + n, sizeof long_resp - (size_t)n, "\"}}");
    r_resp = long_resp;
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) != 0, "manifest too long");
    reset();
    r_resp = "{\"playabilityStatus\":{\"status\":\"OK\"},\"streamingData\":{\"hlsManifestUrl\":\"https://m/n//x\"}}";
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) != 0, "empty challenge");
    reset();
    r_resp = "{\"playabilityStatus\":{\"status\":\"OK\"},\"streamingData\":{\"hlsManifestUrl\":\"https://m/n/ab.c/x\"}}";
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) != 0, "bad challenge char");
    reset();
    TEST_ASSERT(resolve(url, 20, NULL, 0) != 0, "out_url too small");
    /* sts comes from the cache, but the n solve fails both ways. */
    reset();
    write_cache("id=0123abcd sts=20123\n", "N_ERR");
    r_player = "var a={sts:20123}; N_ERR";
    TEST_ASSERT(resolve(url, sizeof url, NULL, 0) != 0, "n unsolved");
    reset();
    TEST_PASS();
}

void test_cov_yt_link(void)
{
    printf("\n[yt link resolver]\n");
    test_full_then_cached();
    test_no_n_plain_context();
    test_stale_cache();
    test_early_failures();
    test_api_failures();
    test_manifest_failures();
}
