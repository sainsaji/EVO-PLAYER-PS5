/*
 * tests/test_cov_stremio_account.c - the Stremio account (evo_stremio_account.c):
 * link-code sign-in, getUser, the add-on collection and library pulls,
 * progress pushes, the files under the data root, and sign-out.
 *
 * The account talks to fixed https hosts (api.strem.io, link.stremio.com).
 * Here its one network call, evo_net_request_async, is renamed to a shim
 * that sends the same request to the local stub server (tests/test_http_stub.c)
 * while a test runs, and to the real function otherwise. The source is
 * included for that, and is not in run_tests.sh's SRCS on its own.
 */
#include "evo_net.h"

int sa_shim_request(const char *method, const char *url, const char *post_data,
                    const char **headers, int header_count, evo_net_cb callback, void *user_data);

#define evo_net_request_async sa_shim_request
#include "../projects/evoplayer/addons/src/evo_stremio_account.c"
#undef evo_net_request_async

#include "test_http_stub.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

static int s_port;   /* 0 = no stub: the shim passes requests through untouched */

int sa_shim_request(const char *method, const char *url, const char *post_data,
                    const char **headers, int header_count, evo_net_cb callback, void *user_data)
{
    char local[512];
    if (s_port > 0) {
        if (!strncmp(url, SA_API, strlen(SA_API))) {
            snprintf(local, sizeof local, "http://127.0.0.1:%d/api/%s", s_port, url + strlen(SA_API));
            url = local;
        } else if (!strncmp(url, SA_LINK, strlen(SA_LINK))) {
            snprintf(local, sizeof local, "http://127.0.0.1:%d/link/%s", s_port, url + strlen(SA_LINK));
            url = local;
        }
    }
    return evo_net_request_async(method, url, post_data, headers, header_count, callback, user_data);
}

/* ---- server ---- */

static char s_bodies[16][2048];
static stub_route s_routes[16];
static int s_nroutes;

static int route(const char *path, const char *json)
{
    int i = s_nroutes++;
    snprintf(s_bodies[i], sizeof s_bodies[i],
             "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n\r\n%s", strlen(json), json);
    s_routes[i] = (stub_route){ NULL, path, s_bodies[i], 0, 0 };
    return i;
}

static void reroute(int i, const char *json)
{
    snprintf(s_bodies[i], sizeof s_bodies[i],
             "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n\r\n%s", strlen(json), json);
}

/* ---- callbacks ---- */

static int  s_done, s_ok, s_state, s_changed;
static char s_msg[128];

static void reset(void) { s_done = s_ok = s_state = s_changed = 0; s_msg[0] = '\0'; }
static void on_code(int ok, const char *code, void *ud) { (void)ud; s_done = 1; s_ok = ok; snprintf(s_msg, sizeof s_msg, "%s", code); }
static void on_poll(int state, const char *msg, void *ud) { (void)ud; s_done = 1; s_state = state; snprintf(s_msg, sizeof s_msg, "%s", msg); }
static void on_pull(int ok, int changed, void *ud) { (void)ud; s_done = 1; s_ok = ok; s_changed = changed; }
static void on_lib(int ok, void *ud) { (void)ud; s_done = 1; s_ok = ok; }

static int pump(void)
{
    for (int t = 0; t < 500 && !s_done; t++) {
        evo_net_poll();
        if (!s_done) usleep(5 * 1000);
    }
    return s_done;
}

/* Waits until the stub has answered `n` requests in all, then lets the replies land. */
static int wait_requests(int n)
{
    for (int t = 0; t < 400 && stub_requests() < n; t++) usleep(5 * 1000);
    for (int t = 0; t < 10; t++) { evo_net_poll(); usleep(5 * 1000); }
    return stub_requests() >= n;
}

static int last_has(const char *needle)
{
    static char req[8192];
    stub_last_request(req, sizeof req);
    return strstr(req, needle) != NULL;
}

static int file_exists(const char *leaf)
{
    FILE *f = fopen(evo_data_path(leaf), "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

static void write_file(const char *leaf, const char *text)
{
    FILE *f = fopen(evo_data_path(leaf), "wb");
    if (!f) return;
    fputs(text, f);
    fclose(f);
}

/* ---- tests ---- */

static void sa_link_and_pull(int read_route, int addons_route)
{
    int n;

    TEST_START("Stremio account: link code, user, add-ons, library");

    evo_sa_sign_out();
    TEST_ASSERT(!evo_sa_signed_in() && evo_sa_link_poll(on_poll, NULL) == -1, "nothing to poll");
    TEST_ASSERT(evo_sa_link_start(NULL, NULL) == -1, "no callback");
    TEST_ASSERT(evo_sa_addons_pull(on_pull, NULL) == -1 && evo_sa_library_pull(on_lib, NULL) == -1, "signed out pulls nothing");

    reset();
    TEST_ASSERT(evo_sa_link_start(on_code, NULL) == 0, "start");
    TEST_ASSERT(evo_sa_link_start(on_code, NULL) == -1, "one at a time");
    TEST_ASSERT(pump() && s_ok && !strcmp(s_msg, "ABCD"), "code issued");
    TEST_ASSERT(last_has("GET /link/create?type=Create "), "create request");

    reset();
    TEST_ASSERT(evo_sa_link_poll(on_poll, NULL) == 0 && evo_sa_link_poll(on_poll, NULL) == -1, "poll once at a time");
    TEST_ASSERT(pump() && s_state == 0 && strstr(s_msg, "Waiting"), "not linked yet");
    TEST_ASSERT(last_has("GET /link/read?type=Read&code=ABCD "), "read request");

    reroute(read_route, "{\"result\":{\"authKey\":\"bad\\\"key\"}}");
    reset();
    TEST_ASSERT(evo_sa_link_poll(on_poll, NULL) == 0 && pump() && s_state == 0 && !evo_sa_signed_in(), "unsafe key refused");

    reroute(read_route, "{\"result\":{\"authKey\":\"KEY1\"}}");
    reset();
    n = stub_requests();
    TEST_ASSERT(evo_sa_link_poll(on_poll, NULL) == 0 && pump() && s_state == 1 && evo_sa_signed_in(), "linked");
    TEST_ASSERT(file_exists(SA_FILE_ACCOUNT), "account saved");
    TEST_ASSERT(wait_requests(n + 2) && !strcmp(evo_sa_email(), "me@example.test"), "getUser filled the email");
    TEST_ASSERT(last_has("{\"type\":\"GetUser\",\"authKey\":\"KEY1\"}"), "getUser body");

    evo_sa_link_cancel();
    TEST_ASSERT(evo_sa_link_poll(on_poll, NULL) == -1, "cancelled");

    reset();
    TEST_ASSERT(evo_sa_addons_pull(on_pull, NULL) == 0 && evo_sa_busy(), "pull out");
    TEST_ASSERT(pump() && s_ok && s_changed && !evo_sa_busy(), "add-ons pulled, changed");
    TEST_ASSERT(cJSON_GetArraySize(evo_sa_addons_cached()) == 2 && file_exists(SA_FILE_ADDONS), "two add-ons cached");
    TEST_ASSERT(last_has("\"type\":\"AddonCollectionGet\",\"authKey\":\"KEY1\",\"update\":true"), "pull body");
    reset();
    TEST_ASSERT(evo_sa_addons_pull(on_pull, NULL) == 0 && pump() && s_ok && !s_changed, "same add-ons");
    reroute(addons_route, "{\"result\":{\"addons\":[{\"transportUrl\":\"https://a/manifest.json\"},{\"transportUrl\":\"https://c/manifest.json\"}]}}");
    reset();
    TEST_ASSERT(evo_sa_addons_pull(on_pull, NULL) == 0 && pump() && s_ok && s_changed, "one add-on swapped");
    reroute(addons_route, "{\"error\":{\"message\":\"Session does not exist\"}}");
    reset();
    TEST_ASSERT(evo_sa_addons_pull(on_pull, NULL) == 0 && pump() && !s_ok, "refused");
    TEST_ASSERT(cJSON_GetArraySize(evo_sa_addons_cached()) == 2, "cache kept");
    reroute(addons_route, "{\"result\":{\"addons\":[{\"transportUrl\":\"https://a/manifest.json\"}]}}");

    reset();
    TEST_ASSERT(evo_sa_library_pull(on_lib, NULL) == 0 && pump() && s_ok, "library pulled");
    TEST_ASSERT(cJSON_GetArraySize(evo_sa_library_cached()) == 2 && file_exists(SA_FILE_LIBRARY), "library cached");
    TEST_ASSERT(last_has("\"collection\":\"libraryItem\",\"ids\":[],\"all\":true"), "library body");

    /* Everything comes back from the files. */
    evo_sa_init();
    TEST_ASSERT(evo_sa_signed_in() && !strcmp(evo_sa_email(), "me@example.test"), "account from file");
    TEST_ASSERT(cJSON_GetArraySize(evo_sa_addons_cached()) == 2 && cJSON_GetArraySize(evo_sa_library_cached()) == 2, "caches from files");
    TEST_PASS();
}

static void sa_progress(void)
{
    int n;
    const cJSON *it;

    TEST_START("Stremio account: progress pushes and finishing");

    /* A title already in the library. */
    n = stub_requests();
    evo_sa_progress("tt0000001", "movie", NULL, "Known", NULL, 600, 6000, 0);
    TEST_ASSERT(wait_requests(n + 1) && last_has("POST /api/datastorePut ") && last_has("\"timeOffset\":600000"), "first push");
    n = stub_requests();
    evo_sa_progress("tt0000001", "movie", NULL, "Known", NULL, 630, 6000, 0);
    usleep(50 * 1000);
    TEST_ASSERT(stub_requests() == n, "within a minute: no push");
    evo_sa_progress("tt0000001", "movie", NULL, "Known", NULL, 660, 6000, 1);
    TEST_ASSERT(wait_requests(n + 1) && last_has("\"timeOffset\":660000") && last_has("\"timeWatched\":60000"), "stop pushes at once");

    /* Finishing counts once and leaves Continue Watching. */
    n = stub_requests();
    evo_sa_progress("tt0000001", "movie", NULL, "Known", NULL, 5500, 6000, 1);
    TEST_ASSERT(wait_requests(n + 1) && last_has("\"timeOffset\":0") && last_has("\"timesWatched\":1") &&
                last_has("\"flaggedWatched\":1"), "finished movie");
    n = stub_requests();
    evo_sa_progress("tt0000001", "movie", NULL, "Known", NULL, 5600, 6000, 1);
    TEST_ASSERT(wait_requests(n + 1) && last_has("\"timesWatched\":1,"), "counted once");

    /* A new title: made in the library, an episode with its video id. */
    n = stub_requests();
    evo_sa_progress("tt0000009", "series", "tt0000009:1:2", "New Show", "https://img/p.jpg", 30, 0, 0);
    TEST_ASSERT(wait_requests(n + 1) && last_has("\"_id\":\"tt0000009\"") && last_has("\"video_id\":\"tt0000009:1:2\"") &&
                last_has("\"poster\":\"https://img/p.jpg\"") && last_has("\"temp\":true"), "new library item");
    it = NULL;
    for (int i = 0; i < cJSON_GetArraySize(evo_sa_library_cached()); i++) {
        const cJSON *x = cJSON_GetArrayItem(evo_sa_library_cached(), i);
        if (!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(x, "_id")), "tt0000009")) it = x;
    }
    TEST_ASSERT(it && evo_sa_in_continue_watching(it), "in Continue Watching");
    n = stub_requests();
    evo_sa_progress("kitsu:7", NULL, NULL, NULL, "not-a-url", 0, 0, 1);
    TEST_ASSERT(wait_requests(n + 1) && last_has("\"name\":\"kitsu:7\"") && last_has("\"type\":\"movie\"") &&
                last_has("\"poster\":null") && last_has("\"timeOffset\":1000"), "defaults for a bare id");

    n = stub_requests();
    evo_sa_progress("", "movie", NULL, NULL, NULL, 1, 2, 1);
    evo_sa_progress(NULL, "movie", NULL, NULL, NULL, 1, 2, 1);
    usleep(50 * 1000);
    TEST_ASSERT(stub_requests() == n, "no id, no push");
    TEST_PASS();
}

static void sa_files_and_sign_out(void)
{
    int n;

    TEST_START("Stremio account: damaged files, sign-out");

    /* A key that would break the JSON bodies is not loaded. */
    write_file(SA_FILE_ACCOUNT, "{\"authKey\":\"a\\\"b\",\"email\":\"x\"}");
    evo_sa_init();
    TEST_ASSERT(!evo_sa_signed_in() && !evo_sa_addons_cached(), "unsafe key ignored");
    write_file(SA_FILE_ACCOUNT, "{\"authKey\":\"KEY2\"}");
    write_file(SA_FILE_ADDONS, "{\"not\":\"an array\"}");
    write_file(SA_FILE_LIBRARY, "garbage");
    evo_sa_init();
    TEST_ASSERT(evo_sa_signed_in() && !evo_sa_email()[0] && !evo_sa_addons_cached() && !evo_sa_library_cached(), "bad caches dropped");

    /* Pulled without an email: getUser goes along. */
    reset();
    n = stub_requests();
    TEST_ASSERT(evo_sa_addons_pull(on_pull, NULL) == 0 && pump() && s_ok, "pull");
    TEST_ASSERT(wait_requests(n + 2) && !strcmp(evo_sa_email(), "me@example.test"), "email fetched alongside");

    /* Signed out while a pull is out: its reply is dropped. */
    reset();
    TEST_ASSERT(evo_sa_library_pull(on_lib, NULL) == 0, "library pull out");
    snprintf(g_key, sizeof g_key, "OTHER");
    TEST_ASSERT(pump() && !s_ok, "reply for another key ignored");
    snprintf(g_key, sizeof g_key, "KEY2");

    n = stub_requests();
    evo_sa_sign_out();
    TEST_ASSERT(wait_requests(n + 1) && last_has("{\"type\":\"Logout\",\"authKey\":\"KEY2\"}"), "server told");
    TEST_ASSERT(!evo_sa_signed_in() && !file_exists(SA_FILE_ACCOUNT) && !file_exists(SA_FILE_ADDONS) &&
                !file_exists(SA_FILE_LIBRARY), "files removed");
    evo_sa_init();
    TEST_ASSERT(!evo_sa_signed_in(), "stays signed out");

    TEST_ASSERT(result_of(NULL) == NULL, "no root");
    TEST_ASSERT(!key_is_safe("") && !key_is_safe("a\x01") && key_is_safe("abc-123_=."), "key checks");
    TEST_PASS();
}

void test_cov_stremio_account(void)
{
    int read_route, addons_route;

    s_nroutes = 0;
    route("/link/create", "{\"result\":{\"code\":\"ABCD\"}}");
    read_route = route("/link/read", "{\"result\":null}");
    route("/api/getUser", "{\"result\":{\"email\":\"me@example.test\"}}");
    addons_route = route("/api/addonCollectionGet",
          "{\"result\":{\"addons\":[{\"transportUrl\":\"https://a/manifest.json\"},{\"transportUrl\":\"https://b/manifest.json\"}]}}");
    route("/api/datastoreGet",
          "{\"result\":[{\"_id\":\"tt0000001\",\"type\":\"movie\",\"name\":\"Known\",\"state\":{\"timeOffset\":5000}},"
          "{\"_id\":\"tt0000002\",\"type\":\"series\",\"name\":\"Other\"}]}");
    route("/api/datastorePut", "{\"result\":{\"success\":true}}");
    route("/api/logout", "{\"result\":{}}");

    s_port = stub_start(s_routes, s_nroutes);
    if (s_port <= 0) {
        s_port = 0;
        TEST_START("Stremio account: stub server");
        TEST_FAIL("could not start the stub server");
        return;
    }
    sa_link_and_pull(read_route, addons_route);
    sa_progress();
    sa_files_and_sign_out();

    evo_sa_sign_out();
    evo_net_shutdown();
    stub_stop();
    s_port = 0;
}
