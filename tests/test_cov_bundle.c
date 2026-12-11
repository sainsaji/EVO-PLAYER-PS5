/*
 * tests/test_cov_bundle.c - a provider's downloaded UI bundle
 * (evo_provider_bundle.c): the SHA-256 it checks files with, the manifest
 * rules (ids, api version, paths, limits, the entry document), the cache
 * (load, incomplete, clear) and both fetch paths - blocking and the async
 * refresh driven by evo_net callbacks - against the local stub server.
 *
 * The source is included here to reach sha256_buf and parse_manifest, so it
 * is not in run_tests.sh's SRCS on its own.
 */

#include "../projects/evoplayer/addons/src/evo_provider_bundle.c"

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

#define BP_ID "covbundle"

static void bp_sha256(void)
{
    char h[65];
    TEST_START("Bundle: SHA-256 known answers");
    sha256_buf("", 0, h);
    TEST_ASSERT(!strcmp(h, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"), "empty");
    sha256_buf("abc", 3, h);
    TEST_ASSERT(!strcmp(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "abc");
    const char *two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha256_buf(two, strlen(two), h);
    TEST_ASSERT(!strcmp(h, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"), "two blocks");

    /* Fed in odd-sized pieces it must give the one-shot answer. */
    static char big[1000];
    memset(big, 'a', sizeof big);
    char one[65], pieces[65];
    sha256_buf(big, sizeof big, one);
    sha256_t s;
    sha256_init(&s);
    for (size_t off = 0, step = 1; off < sizeof big; off += step, step = step * 3 % 97 + 1)
        sha256_update(&s, big + off, (off + step > sizeof big) ? sizeof big - off : step);
    sha256_hex(&s, pieces);
    TEST_ASSERT(!strcmp(one, pieces) &&
                !strcmp(one, "41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3"), "1000 x 'a' in pieces");
    TEST_PASS();
}

static void bp_status_strings(void)
{
    TEST_START("Bundle: status strings");
    static const struct { evo_bundle_status_t st; const char *s; } k[] = {
        { EVO_BUNDLE_OK, "ok" }, { EVO_BUNDLE_ERR_NO_URL, "no bundle URL configured" },
        { EVO_BUNDLE_ERR_FETCH, "download failed" }, { EVO_BUNDLE_ERR_MANIFEST, "manifest.json is not valid" },
        { EVO_BUNDLE_ERR_API_VERSION, "bundle needs a newer EVO" },
        { EVO_BUNDLE_ERR_ID_MISMATCH, "manifest is for another provider" },
        { EVO_BUNDLE_ERR_PATH, "unsafe path in manifest" }, { EVO_BUNDLE_ERR_TOO_MANY, "too many files in bundle" },
        { EVO_BUNDLE_ERR_TOO_BIG, "bundle is too large" }, { EVO_BUNDLE_ERR_HASH, "file hash did not match" },
        { EVO_BUNDLE_ERR_WRITE, "could not write cache" }, { EVO_BUNDLE_ERR_INCOMPLETE, "cached bundle is incomplete" },
    };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i)
        TEST_ASSERT(!strcmp(evo_bundle_status_str(k[i].st), k[i].s), k[i].s);
    TEST_ASSERT(!strcmp(evo_bundle_status_str((evo_bundle_status_t)99), "unknown"), "unknown");
    TEST_PASS();
}

static evo_bundle_status_t bp_parse(const char *json, evo_bundle_manifest_t *m)
{
    return parse_manifest(json, json ? strlen(json) : 0, BP_ID, m);
}

static void bp_manifest_rules(void)
{
    static evo_bundle_manifest_t m;
    TEST_START("Bundle: manifest rules");
    const char *good =
        "{\"id\":\"" BP_ID "\",\"name\":\"Cov\",\"version\":\"1.2\",\"api_version\":1,\"entry\":\"main.rml\","
        "\"assets\":[{\"path\":\"main.rml\",\"bytes\":10,"
        "\"sha256\":\"BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD\"},"
        "{\"path\":\"img/a.png\",\"bytes\":-4,\"sha256\":\"short\"}]}";
    TEST_ASSERT(bp_parse(good, &m) == EVO_BUNDLE_OK, "good");
    TEST_ASSERT(!strcmp(m.name, "Cov") && !strcmp(m.version, "1.2") && m.api_version == 1 && m.entry_count == 2, "fields");
    TEST_ASSERT(!strcmp(m.data_model, BP_ID), "data model defaults to the id");
    TEST_ASSERT(!strcmp(m.entries[0].sha256, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "hash lowercased");
    TEST_ASSERT(m.entries[1].bytes == 0 && m.entries[1].sha256[0] == 0 && m.total_bytes == 10, "no size, no hash");

    TEST_ASSERT(bp_parse("{\"id\":\"" BP_ID "\",\"api_version\":1,\"entry\":\"a.rml\",\"data_model\":\"dm\","
                         "\"assets\":[{\"path\":\"a.rml\"}]}", &m) == EVO_BUNDLE_OK && !strcmp(m.data_model, "dm"), "own model");

    static const struct { const char *json; evo_bundle_status_t st; const char *why; } bad[] = {
        { "not json", EVO_BUNDLE_ERR_MANIFEST, "not json" },
        { "{\"entry\":\"a\",\"api_version\":1,\"assets\":[]}", EVO_BUNDLE_ERR_MANIFEST, "no id" },
        { "{\"id\":\"" BP_ID "\",\"api_version\":1,\"assets\":[]}", EVO_BUNDLE_ERR_MANIFEST, "no entry" },
        { "{\"id\":\"" BP_ID "\",\"entry\":\"a\",\"api_version\":\"1\",\"assets\":[]}", EVO_BUNDLE_ERR_MANIFEST, "api not a number" },
        { "{\"id\":\"" BP_ID "\",\"entry\":\"a\",\"api_version\":1,\"assets\":{}}", EVO_BUNDLE_ERR_MANIFEST, "assets not a list" },
        { "{\"id\":\"other\",\"entry\":\"a\",\"api_version\":1,\"assets\":[]}", EVO_BUNDLE_ERR_ID_MISMATCH, "other id" },
        { "{\"id\":\"" BP_ID "\",\"entry\":\"a\",\"api_version\":99,\"assets\":[]}", EVO_BUNDLE_ERR_API_VERSION, "newer api" },
        { "{\"id\":\"" BP_ID "\",\"entry\":\"a\",\"api_version\":0,\"assets\":[]}", EVO_BUNDLE_ERR_MANIFEST, "api 0" },
        { "{\"id\":\"" BP_ID "\",\"entry\":\"../a\",\"api_version\":1,\"assets\":[]}", EVO_BUNDLE_ERR_PATH, "unsafe entry" },
        { "{\"id\":\"" BP_ID "\",\"entry\":\"a\",\"api_version\":1,\"assets\":[]}", EVO_BUNDLE_ERR_MANIFEST, "no assets" },
        { "{\"id\":\"" BP_ID "\",\"entry\":\"a\",\"api_version\":1,\"assets\":[{\"bytes\":1}]}", EVO_BUNDLE_ERR_MANIFEST, "asset without path" },
        { "{\"id\":\"" BP_ID "\",\"entry\":\"a\",\"api_version\":1,\"assets\":[{\"path\":\"/etc/x\"}]}", EVO_BUNDLE_ERR_PATH, "absolute asset" },
        { "{\"id\":\"" BP_ID "\",\"entry\":\"a\",\"api_version\":1,\"assets\":[{\"path\":\"a\",\"bytes\":3000000}]}", EVO_BUNDLE_ERR_TOO_BIG, "file too big" },
        { "{\"id\":\"" BP_ID "\",\"entry\":\"a\",\"api_version\":1,\"assets\":[{\"path\":\"b\"}]}", EVO_BUNDLE_ERR_MANIFEST, "entry not shipped" },
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i)
        TEST_ASSERT(bp_parse(bad[i].json, &m) == bad[i].st, bad[i].why);
    TEST_ASSERT(bp_parse(NULL, &m) == EVO_BUNDLE_ERR_MANIFEST, "null");

    /* Five 2 MiB files are over the 8 MiB bundle cap; 65 files over the count cap. */
    static char json[16384];
    int n = snprintf(json, sizeof json, "{\"id\":\"" BP_ID "\",\"entry\":\"f0\",\"api_version\":1,\"assets\":[");
    for (int i = 0; i < 5; ++i)
        n += snprintf(json + n, sizeof json - (size_t)n, "%s{\"path\":\"f%d\",\"bytes\":2097152}", i ? "," : "", i);
    snprintf(json + n, sizeof json - (size_t)n, "]}");
    TEST_ASSERT(bp_parse(json, &m) == EVO_BUNDLE_ERR_TOO_BIG, "bundle too big");
    n = snprintf(json, sizeof json, "{\"id\":\"" BP_ID "\",\"entry\":\"f0\",\"api_version\":1,\"assets\":[");
    for (int i = 0; i < EVO_BUNDLE_MAX_ENTRIES + 1; ++i)
        n += snprintf(json + n, sizeof json - (size_t)n, "%s{\"path\":\"f%d\"}", i ? "," : "", i);
    snprintf(json + n, sizeof json - (size_t)n, "]}");
    TEST_ASSERT(bp_parse(json, &m) == EVO_BUNDLE_ERR_TOO_MANY, "too many files");
    TEST_PASS();
}

/* ---- fetch through the stub --------------------------------------------- */

static const char *BP_MAIN = "<rml><body>cov</body></rml>";
static const char *BP_IMG  = "PNG-ish bytes";

static char bp_bodies[12][4096];
static stub_route bp_routes[12];
static int bp_nroutes, bp_port;

static void bp_route(const char *path, int status, const char *body)
{
    int i = bp_nroutes++;
    snprintf(bp_bodies[i], sizeof bp_bodies[i],
             "HTTP/1.1 %d X\r\nContent-Length: %zu\r\n\r\n%s", status, strlen(body), body);
    bp_routes[i] = (stub_route){ "GET", path, bp_bodies[i], 0, 0 };
}

/* A manifest for main.rml + img/a.png; `img_hash`/`img_bytes` can lie. */
static void bp_manifest(char *out, size_t cap, const char *version, const char *img_hash, long img_bytes)
{
    char hm[65], hi[65];
    sha256_buf(BP_MAIN, strlen(BP_MAIN), hm);
    sha256_buf(BP_IMG, strlen(BP_IMG), hi);
    snprintf(out, cap,
             "{\"id\":\"" BP_ID "\",\"version\":\"%s\",\"api_version\":1,\"entry\":\"main.rml\",\"assets\":["
             "{\"path\":\"main.rml\",\"bytes\":%zu,\"sha256\":\"%s\"},"
             "{\"path\":\"img/a.png\",\"bytes\":%ld,\"sha256\":\"%s\"}]}",
             version, strlen(BP_MAIN), hm, img_bytes, img_hash ? img_hash : hi);
}

static void bp_url(char *out, size_t cap, const char *dir)
{
    snprintf(out, cap, "http://127.0.0.1:%d/%s", bp_port, dir);
}

static void bp_fetch_sync(void)
{
    static evo_bundle_manifest_t m;
    char url[128], p[512];
    TEST_START("Bundle: blocking fetch, cache, clear");
    evo_bundle_clear(BP_ID);
    TEST_ASSERT(evo_bundle_load_cached(BP_ID, &m) == EVO_BUNDLE_ERR_INCOMPLETE, "nothing cached");

    bp_url(url, sizeof url, "good");             /* no trailing slash: joined with one */
    TEST_ASSERT(evo_bundle_fetch_sync(BP_ID, url, &m) == EVO_BUNDLE_OK, "fetched");
    TEST_ASSERT(m.entry_count == 2 && !strcmp(m.version, "1"), "manifest out");
    TEST_ASSERT(evo_bundle_path(BP_ID, "img/a.png", p, sizeof p) == 0, "path");
    FILE *f = fopen(p, "rb");
    char got[64] = "";
    if (f) { size_t r = fread(got, 1, sizeof got - 1, f); got[r] = 0; fclose(f); }
    TEST_ASSERT(!strcmp(got, BP_IMG), "file written in its sub-directory");

    static evo_bundle_manifest_t c;
    TEST_ASSERT(evo_bundle_load_cached(BP_ID, &c) == EVO_BUNDLE_OK && c.entry_count == 2, "cached bundle loads");

    /* A file shrunk behind EVO's back, then removed: incomplete. */
    f = fopen(p, "wb");
    fputs("x", f);
    fclose(f);
    TEST_ASSERT(evo_bundle_load_cached(BP_ID, &c) == EVO_BUNDLE_ERR_INCOMPLETE, "wrong size");
    remove(p);
    TEST_ASSERT(evo_bundle_load_cached(BP_ID, &c) == EVO_BUNDLE_ERR_INCOMPLETE, "missing file");

    /* Failures leave the previous manifest alone: it is written last. */
    bp_url(url, sizeof url, "good/");
    TEST_ASSERT(evo_bundle_fetch_sync(BP_ID, url, &m) == EVO_BUNDLE_OK, "trailing slash");
    static const struct { const char *dir; evo_bundle_status_t st; } bad[] = {
        { "badhash", EVO_BUNDLE_ERR_HASH }, { "badsize", EVO_BUNDLE_ERR_TOO_BIG },
        { "missing", EVO_BUNDLE_ERR_FETCH }, { "nomanifest", EVO_BUNDLE_ERR_FETCH },
        { "badjson", EVO_BUNDLE_ERR_MANIFEST },
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        bp_url(url, sizeof url, bad[i].dir);
        TEST_ASSERT(evo_bundle_fetch_sync(BP_ID, url, &m) == bad[i].st, bad[i].dir);
        TEST_ASSERT(evo_bundle_load_cached(BP_ID, &c) == EVO_BUNDLE_OK && !strcmp(c.version, "1"), "old bundle kept");
    }
    TEST_ASSERT(evo_bundle_fetch_sync(BP_ID, "", &m) == EVO_BUNDLE_ERR_NO_URL &&
                evo_bundle_fetch_sync(BP_ID, NULL, &m) == EVO_BUNDLE_ERR_NO_URL, "no url");
    TEST_ASSERT(evo_bundle_fetch_sync("Bad/Id", url, &m) == EVO_BUNDLE_ERR_PATH &&
                evo_bundle_fetch_sync(NULL, url, &m) == EVO_BUNDLE_ERR_PATH, "bad provider id");
    TEST_ASSERT(evo_bundle_load_cached(NULL, &c) == EVO_BUNDLE_ERR_MANIFEST &&
                evo_bundle_load_cached("Bad/Id", &c) == EVO_BUNDLE_ERR_PATH, "load args");

    TEST_ASSERT(evo_bundle_clear(BP_ID) == 0 && evo_bundle_load_cached(BP_ID, &c) == EVO_BUNDLE_ERR_INCOMPLETE &&
                access(p, F_OK) != 0, "cleared");
    TEST_PASS();
}

static int bp_done, bp_st;
static evo_bundle_manifest_t bp_m;
static void bp_cb(evo_bundle_status_t st, const evo_bundle_manifest_t *m, void *ud)
{
    (void)ud;
    bp_done++;
    bp_st = st;
    if (m) bp_m = *m;
}

static int bp_pump(void)
{
    for (int t = 0; t < 600 && !bp_done; t++) {
        evo_net_poll();
        evo_bundle_poll();
        if (!bp_done) usleep(5 * 1000);
    }
    return bp_done;
}

static void bp_refresh_async(void)
{
    char url[128];
    static evo_bundle_manifest_t c;
    TEST_START("Bundle: async refresh, up-to-date check, failures");
    evo_bundle_clear(BP_ID);
    bp_url(url, sizeof url, "good");
    bp_done = 0;
    TEST_ASSERT(evo_bundle_refresh_async(BP_ID, url, bp_cb, NULL) == 0, "queued");
    TEST_ASSERT(evo_bundle_refresh_async(BP_ID, url, bp_cb, NULL) == -2, "one refresh per provider");
    TEST_ASSERT(bp_pump() && bp_st == EVO_BUNDLE_OK && bp_m.entry_count == 2, "refreshed");
    TEST_ASSERT(evo_bundle_load_cached(BP_ID, &c) == EVO_BUNDLE_OK, "cache complete");

    /* Same version already cached: only the manifest is fetched. */
    int before = stub_requests();
    bp_done = 0;
    TEST_ASSERT(evo_bundle_refresh_async(BP_ID, url, bp_cb, NULL) == 0 && bp_pump() && bp_st == EVO_BUNDLE_OK, "current");
    TEST_ASSERT(stub_requests() == before + 1, "no asset downloads");

    static const struct { const char *dir; evo_bundle_status_t st; } bad[] = {
        { "badhash", EVO_BUNDLE_ERR_HASH }, { "missing", EVO_BUNDLE_ERR_FETCH },
        { "nomanifest", EVO_BUNDLE_ERR_FETCH }, { "badjson", EVO_BUNDLE_ERR_MANIFEST },
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        bp_url(url, sizeof url, bad[i].dir);
        bp_done = 0;
        TEST_ASSERT(evo_bundle_refresh_async(BP_ID, url, bp_cb, NULL) == 0, bad[i].dir);
        TEST_ASSERT(bp_pump() && bp_st == bad[i].st, bad[i].dir);
    }
    TEST_ASSERT(evo_bundle_refresh_async("Bad/Id", url, bp_cb, NULL) == -1 &&
                evo_bundle_refresh_async(BP_ID, "", bp_cb, NULL) == -1 &&
                evo_bundle_refresh_async(BP_ID, NULL, bp_cb, NULL) == -1, "bad args");

    /* Four providers at once fill the slots; a fifth waits. */
    char ids[5][16];
    bp_url(url, sizeof url, "good");
    for (int i = 0; i < 4; ++i) {
        snprintf(ids[i], sizeof ids[i], "cov%d", i);
        TEST_ASSERT(evo_bundle_refresh_async(ids[i], url, NULL, NULL) == 0, "slot");
    }
    TEST_ASSERT(evo_bundle_refresh_async("cov4", url, NULL, NULL) == -2, "no free slot");
    for (int t = 0; t < 400; t++) {       /* the four fail on the id check; no callback to wait on */
        int busy = 0;
        for (int i = 0; i < REFRESH_SLOTS; ++i) busy |= g_refresh[i].in_use;
        if (!busy) break;
        evo_net_poll();
        usleep(5 * 1000);
    }
    evo_bundle_poll();
    for (int i = 0; i < REFRESH_SLOTS; ++i)
        TEST_ASSERT(!g_refresh[i].in_use && !g_done[i].pending, "slots released");
    evo_bundle_clear(BP_ID);
    TEST_PASS();
}

void test_cov_bundle(void)
{
    bp_sha256();
    bp_status_strings();
    bp_manifest_rules();

    char hi[65], good[1024], badhash[1024], badsize[1024], missing[1024], badjson[64];
    bp_manifest(good, sizeof good, "1", NULL, (long)strlen(BP_IMG));
    bp_manifest(missing, sizeof missing, "4", NULL, (long)strlen(BP_IMG));   /* new version: not "current" */
    memset(hi, 'a', 64);
    hi[64] = 0;
    bp_manifest(badhash, sizeof badhash, "2", hi, (long)strlen(BP_IMG));
    bp_manifest(badsize, sizeof badsize, "3", NULL, (long)strlen(BP_IMG) + 5);
    snprintf(badjson, sizeof badjson, "{\"id\":\"" BP_ID "\"");

    bp_nroutes = 0;
    static const char *const dirs[] = { "good", "badhash", "badsize", "missing" };
    const char *mans[] = { good, badhash, badsize, missing };
    for (int i = 0; i < 4; ++i) {
        static char paths[4][3][48];
        snprintf(paths[i][0], sizeof paths[i][0], "/%s/manifest.json", dirs[i]);
        snprintf(paths[i][1], sizeof paths[i][1], "/%s/main.rml", dirs[i]);
        snprintf(paths[i][2], sizeof paths[i][2], "/%s/img/a.png", dirs[i]);
        bp_route(paths[i][0], 200, mans[i]);
        bp_route(paths[i][1], 200, BP_MAIN);
        if (i != 3) bp_route(paths[i][2], 200, BP_IMG);   /* "missing" has no image */
    }
    bp_route("/badjson/manifest.json", 200, badjson);

    bp_port = stub_start(bp_routes, bp_nroutes);
    if (bp_port <= 0) {
        TEST_START("Bundle net: stub server");
        TEST_FAIL("could not start the stub server");
        return;
    }
    bp_fetch_sync();
    bp_refresh_async();
    evo_net_shutdown();
    stub_stop();
    bp_port = 0;
}
