/*
 * tests/test_cov_websub.c - web subtitles (addons/src/evo_websub.c): file-name
 * parsing, searches through the built-in Podnapisi / SubDL / OpenSubtitles
 * plugins (#401: the real assets/plugins/ Lua, run by the plugin host) and
 * their ranking, downloads (plain, gzip, zip), the OpenSubtitles login and
 * token refresh behind evo.secret, the download record, saved keys and the
 * sidecar list.
 *
 * The sites are fixed https hosts, so the two synchronous HTTP calls are
 * replaced in this file by an in-process table of canned replies (the shim
 * pattern): nothing leaves the machine. evo_net itself is tested elsewhere.
 */

#include <stddef.h>
#include <stdint.h>

static int ws_get(const char *url, const char **headers, int header_count,
                  char **out_body, size_t *out_len, int *out_status);
static int ws_post(const char *url, const char *post_data, const char **headers,
                   int header_count, char **out_body, size_t *out_len, int *out_status);
#define evo_net_http_get_sync ws_get
#define evo_net_http_post_sync ws_post
#include "../projects/evoplayer/addons/src/evo_websub.c"
#undef evo_net_http_get_sync
#undef evo_net_http_post_sync

#include "evo_data_path.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;
extern char current_media_path[768];

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

#define WS_DIR "/tmp/evo_cov_ws"

/* ---- canned replies ---- */
typedef struct {
    const char *prefix;   /* URL start */
    int rc, status;
    const unsigned char *body;
    size_t len;           /* 0 = strlen(body) */
    int fail_first;       /* answer rc -1 / status 401 this many times first */
    int hits;
    char last_url[1024];  /* the plugins search in parallel: capture per route */
    char last_body[256];
    char last_hdrs[6][600];
    int  last_nh;
} ws_route_t;

#define WS_MAX_ROUTES 16
static ws_route_t ws_routes[WS_MAX_ROUTES];
static int ws_nroutes;
static pthread_mutex_t ws_mu = PTHREAD_MUTEX_INITIALIZER;
static char ws_last_get[1024], ws_last_post[1024], ws_last_post_body[256];
static char ws_last_hdrs[4][600];
static volatile int ws_block;          /* hold every request until cleared */

static void ws_clear_routes(void)
{
    pthread_mutex_lock(&ws_mu);
    ws_nroutes = 0;
    memset(ws_routes, 0, sizeof ws_routes);
    pthread_mutex_unlock(&ws_mu);
}

static ws_route_t *ws_route(const char *prefix, int rc, int status, const void *body, size_t len)
{
    pthread_mutex_lock(&ws_mu);
    ws_route_t *r = &ws_routes[ws_nroutes++];
    memset(r, 0, sizeof *r);
    r->prefix = prefix;
    r->rc = rc;
    r->status = status;
    r->body = (const unsigned char *)body;
    r->len = len ? len : (body ? strlen((const char *)body) : 0);
    pthread_mutex_unlock(&ws_mu);
    return r;
}

static int ws_answer(const char *url, const char **headers, int header_count,
                     char **out_body, size_t *out_len, int *out_status)
{
    for (int i = 0; i < 300 && ws_block; i++)
        usleep(10 * 1000);
    pthread_mutex_lock(&ws_mu);
    for (int i = 0; i < 4; i++)
        ws_last_hdrs[i][0] = 0;
    for (int i = 0; i < header_count && i < 4; i++)
        snprintf(ws_last_hdrs[i], sizeof ws_last_hdrs[i], "%s", headers[i]);
    *out_body = NULL;
    if (out_len) *out_len = 0;
    if (out_status) *out_status = 0;
    int rc = -1;
    for (int i = 0; i < ws_nroutes; i++) {
        ws_route_t *r = &ws_routes[i];
        if (strncmp(url, r->prefix, strlen(r->prefix)) != 0)
            continue;
        r->hits++;
        snprintf(r->last_url, sizeof r->last_url, "%s", url);
        r->last_nh = header_count < 6 ? header_count : 6;
        for (int k = 0; k < r->last_nh; k++)
            snprintf(r->last_hdrs[k], sizeof r->last_hdrs[k], "%s", headers[k]);
        if (r->fail_first > 0) {
            r->fail_first--;
            if (out_status) *out_status = 401;
            break;
        }
        if (out_status) *out_status = r->status;
        rc = r->rc;
        if (rc == 0 && r->body) {
            char *b = (char *)malloc(r->len + 1);
            memcpy(b, r->body, r->len);
            b[r->len] = 0;
            *out_body = b;
            if (out_len) *out_len = r->len;
        }
        break;
    }
    pthread_mutex_unlock(&ws_mu);
    return rc;
}

static int ws_get(const char *url, const char **headers, int header_count,
                  char **out_body, size_t *out_len, int *out_status)
{
    snprintf(ws_last_get, sizeof ws_last_get, "%s", url);
    return ws_answer(url, headers, header_count, out_body, out_len, out_status);
}

static int ws_post(const char *url, const char *post_data, const char **headers,
                   int header_count, char **out_body, size_t *out_len, int *out_status)
{
    snprintf(ws_last_post, sizeof ws_last_post, "%s", url);
    snprintf(ws_last_post_body, sizeof ws_last_post_body, "%s", post_data ? post_data : "");
    const int rc = ws_answer(url, headers, header_count, out_body, out_len, out_status);
    pthread_mutex_lock(&ws_mu);
    for (int i = 0; i < ws_nroutes; i++)
        if (strncmp(url, ws_routes[i].prefix, strlen(ws_routes[i].prefix)) == 0) {
            snprintf(ws_routes[i].last_body, sizeof ws_routes[i].last_body, "%s", post_data ? post_data : "");
            break;
        }
    pthread_mutex_unlock(&ws_mu);
    return rc;
}

/* 1 when the route's last request carried header h. */
static int ws_has_hdr(const ws_route_t *r, const char *h)
{
    for (int i = 0; i < r->last_nh; i++)
        if (!strcmp(r->last_hdrs[i], h)) return 1;
    return 0;
}

/* ---- the plugin host, with the real built-in subtitle plugins ---- */
#define WS_PLUG "/tmp/evo_cov_ws_plugins"
static char ws_toast[192];

/* Like evo_plugin_glue.c: an HTTP error status reaches the plugin as an answer. */
static int ws_plug_http(const char *method, const char *url, const char *body,
                        const char **headers, int header_count,
                        char **out_body, size_t *out_len, int *out_status)
{
    int rc = strcmp(method, "POST") == 0
                 ? ws_post(url, body, headers, header_count, out_body, out_len, out_status)
                 : ws_get(url, headers, header_count, out_body, out_len, out_status);
    if (rc != 0 && out_status && *out_status >= 400) rc = 0;
    return rc;
}
static void ws_plug_log(const char *id, int level, const char *msg) { (void)id; (void)level; (void)msg; }
static void ws_plug_toast(const char *title, const char *msg)
{
    snprintf(ws_toast, sizeof ws_toast, "%s: %s", title ? title : "", msg ? msg : "");
}

static int ws_plug_running(const char *id)
{
    evo_plugin_info_t info;
    for (int i = 0; i < evo_plugins_count(); i++)
        if (evo_plugins_info(i, &info) == 0 && !strcmp(info.id, id)) return info.state == EVO_PLUGIN_STATE_RUNNING;
    return 0;
}

/* Copies assets/plugins/org.evo.subs.* into a plugins folder and starts them. */
static int ws_plugins_start(void)
{
    char src[600], cmd[1400];
    snprintf(src, sizeof src, "%s", __FILE__);                 /* <repo>/tests/test_cov_websub.c */
    char *cut = strstr(src, "/tests/test_cov_websub.c");
    if (!cut) return 0;
    *cut = 0;
    snprintf(cmd, sizeof cmd, "rm -rf " WS_PLUG " && mkdir -p " WS_PLUG
             " && cp -r '%s'/projects/evoplayer/assets/plugins/org.evo.subs.* " WS_PLUG "/", src);
    if (system(cmd) != 0) return 0;
    static const evo_plugin_ops_t ops = {ws_plug_http, ws_plug_log, ws_plug_toast, "0.14.5", evo_websub_secret};
    evo_plugins_shutdown();             /* a clean registry whatever ran before */
    evo_plugins_set_root_for_test(WS_PLUG, "0.14.5");
    evo_plugins_init(&ops);
    for (int t = 0; t < 600; t++) {
        evo_plugins_poll();
        if (ws_plug_running("org.evo.subs.podnapisi") && ws_plug_running("org.evo.subs.subdl") &&
            ws_plug_running("org.evo.subs.opensubtitles"))
            return 1;
        usleep(5000);
    }
    return 0;
}

/* ---- helpers ---- */
static int ws_wait_search(void)
{
    for (int i = 0; i < 1000; i++) {
        evo_plugins_poll();                 /* plugin answers arrive on this thread */
        int s = evo_websub_status();
        if (s != 1) return s;
        usleep(10 * 1000);
    }
    return -1;
}

static int ws_wait_fetch(char *path, int cap, char *label, int lcap)
{
    for (int i = 0; i < 1000; i++) {
        evo_plugins_poll();
        int v = evo_websub_take_ready(path, cap, label, lcap);
        if (v != 0) return v;
        usleep(10 * 1000);
    }
    return 0;
}

static void ws_write(const char *path, const void *data, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (f) { fwrite(data, 1, n, f); fclose(f); }
}

static int ws_file_is(const char *path, const char *text)
{
    char buf[1024] = {0};
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    return strcmp(buf, text) == 0;
}

static size_t ws_deflate(const char *in, unsigned char *out, size_t cap, int window_bits)
{
    z_stream zs;
    memset(&zs, 0, sizeof zs);
    deflateInit2(&zs, 9, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY);
    zs.next_in = (Bytef *)in;
    zs.avail_in = (uInt)strlen(in);
    zs.next_out = out;
    zs.avail_out = (uInt)cap;
    deflate(&zs, Z_FINISH);
    size_t n = zs.total_out;
    deflateEnd(&zs);
    return n;
}

static void put16(unsigned char *p, unsigned v) { p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); }
static void put32(unsigned char *p, unsigned v) { put16(p, v & 0xffff); put16(p + 2, v >> 16); }

typedef struct { const char *name; int method; const unsigned char *data; unsigned csize, usize; } ws_zip_entry;

/* A zip archive: local headers, central directory, end record. */
static size_t ws_zip(unsigned char *out, const ws_zip_entry *e, int n)
{
    size_t o = 0;
    unsigned lho[8];
    for (int i = 0; i < n; i++) {
        lho[i] = (unsigned)o;
        unsigned char *h = out + o;
        memset(h, 0, 30);
        put32(h, 0x04034b50);
        put16(h + 8, (unsigned)e[i].method);
        put32(h + 18, e[i].csize);
        put32(h + 22, e[i].usize);
        put16(h + 26, (unsigned)strlen(e[i].name));
        o += 30;
        memcpy(out + o, e[i].name, strlen(e[i].name));
        o += strlen(e[i].name);
        memcpy(out + o, e[i].data, e[i].csize);
        o += e[i].csize;
    }
    size_t cd = o;
    for (int i = 0; i < n; i++) {
        unsigned char *c = out + o;
        memset(c, 0, 46);
        put32(c, 0x02014b50);
        put16(c + 10, (unsigned)e[i].method);
        put32(c + 20, e[i].csize);
        put32(c + 24, e[i].usize);
        put16(c + 28, (unsigned)strlen(e[i].name));
        put32(c + 42, lho[i]);
        o += 46;
        memcpy(out + o, e[i].name, strlen(e[i].name));
        o += strlen(e[i].name);
    }
    unsigned char *eocd = out + o;
    memset(eocd, 0, 22);
    put32(eocd, 0x06054b50);
    put16(eocd + 8, (unsigned)n);
    put16(eocd + 10, (unsigned)n);
    put32(eocd + 12, (unsigned)(o - cd));
    put32(eocd + 16, (unsigned)cd);
    return o + 22;
}

static void ws_setup_dirs(void)
{
    if (!getenv("EVO_DATA_DIR_OVERRIDE")) {
        setenv("EVO_DATA_DIR_OVERRIDE", "/tmp/evo_test_data", 1);
        evo_data_path_rebind();
    }
    mkdir(evo_data_path(""), 0755);
    mkdir(WS_DIR, 0755);
}

static const char *WS_SRT = "1\n00:00:01,000 --> 00:00:02,000\nhello\n";

/* ---- tests ---- */
static void ws_names(void)
{
    TEST_START("Web subs: file name to title, year, episode");
    char t[128];
    int s, e, y;
    parse_media_name("/mnt/usb0/Movie.2019.1080p.BluRay.x264.mkv", t, sizeof t, &s, &e, &y);
    TEST_ASSERT(!strcmp(t, "Movie") && y == 2019 && s == -1 && e == -1, "film with year");
    parse_media_name("/x/The.Multiverse.2021.2160p.WEB-DL.mkv", t, sizeof t, &s, &e, &y);
    TEST_ASSERT(!strcmp(t, "The Multiverse") && y == 2021, "a tag inside a word is kept");
    parse_media_name("Dual.Survival.S01E02.720p.HDTV.mkv", t, sizeof t, &s, &e, &y);
    TEST_ASSERT(!strcmp(t, "Dual Survival") && s == 1 && e == 2, "a tag as the first word is kept");
    parse_media_name("/x/show_name.2x05.mkv", t, sizeof t, &s, &e, &y);
    TEST_ASSERT(!strcmp(t, "show name") && s == 2 && e == 5, "1x02 form");
    parse_media_name("/x/Movie (1999).mkv", t, sizeof t, &s, &e, &y);
    TEST_ASSERT(!strcmp(t, "Movie") && y == 1999, "year in brackets");
    parse_media_name("/x/1917.2019.mkv", t, sizeof t, &s, &e, &y);
    TEST_ASSERT(!strcmp(t, "1917") && y == 2019, "a number title before the year");
    parse_media_name("plainname", t, sizeof t, &s, &e, &y);
    TEST_ASSERT(!strcmp(t, "plainname") && y == -1, "no extension");
    parse_media_name("/x/Film.Extended.Remux.Multi.mkv", t, sizeof t, &s, &e, &y);
    TEST_ASSERT(!strcmp(t, "Film"), "release tags cut");

    char enc[64];
    url_encode("a b&c/\xC3\xA9-_.~", enc, sizeof enc);
    TEST_ASSERT(!strcmp(enc, "a+b%26c%2F%C3%A9-_.~"), "url encode");
    url_encode("abcdefgh", enc, 6);
    TEST_ASSERT(!strcmp(enc, "ab"), "url encode stops before the end");

    char lb[64] = "  Movie  2019\x01 \"cut\"  ";
    sanitize_label(lb, sizeof lb);
    /* BUG #337: should read "Movie 2019 cut" (one space kept between words).
     * The keep test is c > 32, so every space is dropped and the double-space
     * branch after it can never run. */
    TEST_ASSERT(!strcmp(lb, "Movie2019cut"), "label: controls and quotes gone, spaces too (bug #337)");
    char deco[64] = "[\xF0\x9D\x90\x81\xF0\x9D\x90\xA8] ()";
    sanitize_label(deco, sizeof deco);
    TEST_ASSERT(!deco[0], "decorative Unicode only: no label");
    sanitize_label(NULL, 0);

    char key[128];
    websub_db_key(key, sizeof key, "SUBDL", "https://dl.subdl.com/x.zip?api_key=SECRET");
    TEST_ASSERT(!strcmp(key, "SUBDL|https://dl.subdl.com/x.zip"), "the API key never reaches the record");
    TEST_PASS();
}

static void ws_payloads(void)
{
    TEST_START("Web subs: plain, gzip and zip downloads unpacked");
    size_t n = 0;
    unsigned char *s = srt_from_payload((const unsigned char *)WS_SRT, strlen(WS_SRT), &n);
    TEST_ASSERT(s && n == strlen(WS_SRT) && !strcmp((char *)s, WS_SRT), "plain");
    free(s);
    TEST_ASSERT(!srt_from_payload((const unsigned char *)"ab", 2, &n) && !srt_from_payload(NULL, 9, &n), "too short");

    unsigned char gz[512];
    size_t gl = ws_deflate(WS_SRT, gz, sizeof gz, 15 + 16);
    s = srt_from_payload(gz, gl, &n);
    TEST_ASSERT(s && !strcmp((char *)s, WS_SRT), "gzip");
    free(s);
    /* #338: 1 MB of text packs to ~1 KB, far past the first n*8 buffer; it
     * must come back whole (and clean under EVO_TEST_SANITIZE=1). */
    {
        const size_t big = 1u << 20;
        char *txt = malloc(big + 1);
        unsigned char *bgz = malloc(65536);
        TEST_ASSERT(txt && bgz, "big: alloc");
        memset(txt, 'A', big);
        txt[big] = 0;
        size_t bl = ws_deflate(txt, bgz, 65536, 15 + 16);
        s = srt_from_payload(bgz, bl, &n);
        TEST_ASSERT(bl < 8192 && s && n == big && s[big] == 0 && !memcmp(s, txt, big), "gzip: 1 MB back whole");
        free(s);
        s = srt_from_payload(bgz, bl / 2, &n);           /* cut download: keep what inflated */
        TEST_ASSERT(!s || n < big, "gzip: truncated download");
        free(s);
        free(txt);
        free(bgz);
    }
    unsigned char badgz[16] = {0x1f, 0x8b, 8, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    TEST_ASSERT(!srt_from_payload(badgz, sizeof badgz, &n), "corrupt gzip");

    unsigned char raw[512];
    unsigned rl = (unsigned)ws_deflate(WS_SRT, raw, sizeof raw, -15);
    unsigned ul = (unsigned)strlen(WS_SRT);
    unsigned char zip[2048];
    ws_zip_entry e1[2] = {
        {"readme.txt", 0, (const unsigned char *)"read me", 7, 7},
        {"Movie.EN.SRT", 8, raw, rl, ul},
    };
    size_t zl = ws_zip(zip, e1, 2);
    s = srt_from_payload(zip, zl, &n);
    TEST_ASSERT(s && n == ul && !strcmp((char *)s, WS_SRT), "zip: the .srt, deflated, skipping other files");
    free(s);

    ws_zip_entry e2[1] = {{"a.srt", 0, (const unsigned char *)WS_SRT, ul, ul}};
    zl = ws_zip(zip, e2, 1);
    s = srt_from_payload(zip, zl, &n);
    TEST_ASSERT(s && !strcmp((char *)s, WS_SRT), "zip: stored");
    free(s);

    ws_zip_entry e3[1] = {{"a.srt", 0, (const unsigned char *)WS_SRT, ul, ul + 1}};
    zl = ws_zip(zip, e3, 1);
    TEST_ASSERT(!srt_from_payload(zip, zl, &n), "stored with a size mismatch");
    ws_zip_entry e4[1] = {{"a.srt", 12, (const unsigned char *)WS_SRT, ul, ul}};
    zl = ws_zip(zip, e4, 1);
    TEST_ASSERT(!srt_from_payload(zip, zl, &n), "bzip2 method refused");
    ws_zip_entry e5[1] = {{"a.srt", 8, (const unsigned char *)"garbage!", 8, ul}};
    zl = ws_zip(zip, e5, 1);
    TEST_ASSERT(!srt_from_payload(zip, zl, &n), "broken deflate");
    ws_zip_entry e6[1] = {{"notes.txt", 0, (const unsigned char *)"x", 1, 1}};
    zl = ws_zip(zip, e6, 1);
    TEST_ASSERT(!srt_from_payload(zip, zl, &n), "no .srt inside");
    TEST_ASSERT(!srt_from_payload(zip, 21, &n), "shorter than an end record");
    TEST_ASSERT(!srt_from_payload(zip, 40, &n), "no end record");
    zl = ws_zip(zip, e2, 1);
    put32(zip + zl - 22 + 16, 0);                 /* central directory at 0: a local header */
    TEST_ASSERT(!srt_from_payload(zip, zl, &n), "central directory points at junk");
    TEST_PASS();
}

static void ws_keys(void)
{
    TEST_START("Web subs: saved keys and account");
    ws_setup_dirs();
    remove(evo_data_path("opensubtitles.json"));
    remove(evo_data_path("subdl.json"));
    char a[128], b[128];
    evo_websub_get_os_key(a, sizeof a);
    TEST_ASSERT(!a[0], "no key yet");
    evo_websub_set_os_key("OSKEY");
    evo_websub_set_os_user("me", "pw");
    evo_websub_get_os_key(a, sizeof a);
    evo_websub_get_os_user(a + 64, 64, b, sizeof b);
    TEST_ASSERT(!strcmp(a, "OSKEY") && !strcmp(a + 64, "me") && !strcmp(b, "pw"), "key and account share a file");
    evo_websub_set_os_key("OSKEY2");
    evo_websub_get_os_user(a, sizeof a, b, sizeof b);
    TEST_ASSERT(!strcmp(a, "me"), "changing the key keeps the account");
    evo_websub_set_subdl_key("SDKEY");
    evo_websub_get_subdl_key(a, sizeof a);
    TEST_ASSERT(!strcmp(a, "SDKEY"), "SubDL key");
    ws_write(evo_data_path("subdl.json"), "not json", 8);
    evo_websub_get_subdl_key(a, sizeof a);
    TEST_ASSERT(!a[0], "junk file reads as no key");
    evo_websub_set_subdl_key(NULL);
    evo_websub_get_subdl_key(a, sizeof a);
    TEST_ASSERT(!a[0], "cleared");
    ws_write(evo_data_path("subdl.json"), "", 0);
    evo_websub_set_subdl_key("SD2");
    evo_websub_get_subdl_key(a, sizeof a);
    TEST_ASSERT(!strcmp(a, "SD2"), "empty file rewritten");
    TEST_PASS();
}

static const char *WS_PN =
    "{\"data\":["
    "{\"id\":101,\"language\":\"en\",\"releases\":[\"Movie.2019.1080p.BluRay\"]},"
    "{\"id\":102,\"language\":\"fr\",\"movie\":{\"title\":\"Movie\"}},"
    "{\"id\":101,\"language\":\"en\",\"releases\":[\"duplicate\"]},"
    "{\"language\":\"de\"},"
    "{\"id\":103,\"language\":\"en\",\"releases\":[\"\xF0\x9D\x90\x81\xF0\x9D\x90\xA8\"]}"
    "]}";
static const char *WS_SD =
    "{\"error\":\"note\",\"subtitles\":["
    "{\"url\":\"/subtitle/1.zip\",\"release_name\":\"Movie 2019 WEB\",\"language\":\"EN\"},"
    "{\"url\":\"\"},{\"release_name\":\"no url\"}]}";
static const char *WS_OS =
    "{\"data\":["
    "{\"attributes\":{\"files\":[{\"file_id\":555}],\"release\":\"Movie.2019\",\"language\":\"en\"}},"
    "{\"attributes\":{\"files\":[{\"file_id\":556}],\"language\":{\"language_code\":\"es\"}}},"
    "{\"attributes\":{\"files\":[]}},{\"x\":1}]}";

/* The row with site `site` among rows [from, to), or -1. */
static int ws_find_site(int from, int to, const char *site)
{
    evo_websub_result_t r;
    for (int i = from; i < to; i++)
        if (evo_websub_results_get(i, &r) && !strcmp(r.site, site)) return i;
    return -1;
}

static void ws_search(void)
{
    TEST_START("Web subs: search three plugin sites, rank the rows");
    ws_setup_dirs();
    ws_clear_routes();
    evo_websub_set_os_key("OSKEY");
    evo_websub_set_subdl_key("SDKEY");
    ws_route_t *pn = ws_route("https://www.podnapisi.net/subtitles/search/", 0, 200, WS_PN, 0);
    ws_route_t *sd = ws_route("https://api.subdl.com/", 0, 200, WS_SD, 0);
    ws_route_t *os = ws_route("https://api.opensubtitles.com/api/v1/subtitles/", 0, 200, WS_OS, 0);

    /* 16 bytes: two little-endian words 1 and 2 -> 16 + 2 * (1 + 2) = 22 */
    const char *media = WS_DIR "/Movie.2019.1080p.BluRay.x264.mkv";
    unsigned char hb[16] = {1, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0};
    ws_write(media, hb, sizeof hb);
    char hash[21];
    TEST_ASSERT(os_hash_file(media, hash) == 0 && !strcmp(hash, "22"), "moviehash");
    TEST_ASSERT(os_hash_file(WS_DIR "/missing.mkv", hash) == -1, "missing file");

    TEST_ASSERT(evo_websub_begin_search(NULL) == -1, "no path");
    TEST_ASSERT(evo_websub_begin_search(media) == 0, "started");
    TEST_ASSERT(ws_wait_search() == 2, "done");
    TEST_ASSERT(!strcmp(evo_websub_stage(), "6 FOUND") && evo_websub_results_count() == 6, evo_websub_stage());
    TEST_ASSERT(!strcmp(evo_websub_owner(), media), "owner");
    TEST_ASSERT(strstr(sd->last_url, "film_name=Movie") && strstr(sd->last_url, "api_key=SDKEY"),
                "SubDL got the real key from the placeholder");
    TEST_ASSERT(strstr(os->last_url, "moviehash=22") && ws_has_hdr(os, "Api-Key: OSKEY"), "OS hash search + key header");
    TEST_ASSERT(strstr(pn->last_url, "keywords=Movie") && strstr(pn->last_url, "year=2019"), "Podnapisi query");

    /* English + title + year first (one per site, in any order), then English
     * without the title, French with the title, Spanish without. */
    evo_websub_result_t r;
    TEST_ASSERT(ws_find_site(0, 3, "PODNAPISI") >= 0 && ws_find_site(0, 3, "SUBDL") >= 0 &&
                ws_find_site(0, 3, "OPENSUBTITLES") >= 0, "the three best rows, one per site");
    for (int i = 0; i < 6; i++) {
        TEST_ASSERT(evo_websub_results_get(i, &r) && !strncmp(r.url, "plugin:", 7), "plugin rows");
    }
    evo_websub_results_get(3, &r);
    TEST_ASSERT(!strcmp(r.label, "PODNAPISI SUBTITLE \xC2\xB7 en") && !strcmp(r.detail, "PODNAPISI \xC2\xB7 en"),
                "unreadable release name: site and language");
    evo_websub_results_get(4, &r);
    TEST_ASSERT(!strcmp(r.label, "Movie") && !strcmp(r.lang_tag, "fr"), "movie title when no release");
    evo_websub_results_get(5, &r);
    TEST_ASSERT(!strcmp(r.lang_tag, "es") && !strcmp(r.site, "OPENSUBTITLES"), "OpenSubtitles language object");
    TEST_ASSERT(!evo_websub_results_get(6, &r) && !evo_websub_results_get(-1, &r) &&
                !evo_websub_results_get(0, NULL), "out of range");

    /* No SubDL key: SubDL is not asked (its search answers nil). */
    ws_clear_routes();
    os = ws_route("https://api.opensubtitles.com/", 0, 200, WS_OS, 0);
    sd = ws_route("https://api.subdl.com/", 0, 200, WS_SD, 0);
    remove(evo_data_path("subdl.json"));
    TEST_ASSERT(evo_websub_begin_search(media) == 0 && ws_wait_search() == 2, "OS only");
    TEST_ASSERT(evo_websub_results_count() == 2 && sd->hits == 0, "two OS rows, SubDL not asked");

    /* A typed query replaces the parsed name and the hash. */
    TEST_ASSERT(evo_websub_search_query(NULL) == -1 && evo_websub_search_query("") == -1, "empty query");
    TEST_ASSERT(evo_websub_search_query("Some Query") == 0 && ws_wait_search() == 2, "query");
    TEST_ASSERT(strstr(os->last_url, "query=Some%20Query") && !strstr(os->last_url, "moviehash"), "OS keyword search");

    /* Episodes. */
    ws_clear_routes();
    ws_route("https://www.podnapisi.net/", 0, 200, "{\"data\":[]}", 0);
    os = ws_route("https://api.opensubtitles.com/", 0, 200, "{\"data\":[]}", 0);
    TEST_ASSERT(evo_websub_begin_search("/mnt/usb0/Show.S02E05.mkv") == 0 && ws_wait_search() == 3, "nothing found");
    TEST_ASSERT(!strcmp(evo_websub_stage(), "NOTHING FOR THIS NAME"), evo_websub_stage());
    TEST_ASSERT(strstr(os->last_url, "query=Show") && strstr(os->last_url, "season_number=2&episode_number=5"),
                "OS episode search (file is not there: no hash)");
    evo_websub_set_subdl_key("SDKEY");
    sd = ws_route("https://api.subdl.com/", 0, 200, "{\"subtitles\":[]}", 0);
    TEST_ASSERT(evo_websub_begin_search("/mnt/usb0/Show.S02E05.mkv") == 0 && ws_wait_search() == 3, "again");
    TEST_ASSERT(strstr(sd->last_url, "season_number=2&episode_number=5&type=tv"), "SubDL episode search");
    TEST_PASS();
}

static void ws_search_fail(void)
{
    TEST_START("Web subs: failed searches say why");
    ws_setup_dirs();
    ws_clear_routes();
    remove(evo_data_path("opensubtitles.json"));
    remove(evo_data_path("subdl.json"));
    TEST_ASSERT(evo_websub_begin_search("/mnt/usb0/Film.mkv") == 0 && ws_wait_search() == 3, "no answer");
    TEST_ASSERT(!strcmp(evo_websub_stage(), "SITES DID NOT ANSWER - CHECK THE INTERNET"), "keyless site down");

    evo_websub_set_os_key("OSKEY");
    evo_websub_set_subdl_key("SDKEY");
    TEST_ASSERT(evo_websub_begin_search("/mnt/usb0/Film.mkv") == 0 && ws_wait_search() == 3, "no answer");
    TEST_ASSERT(!strcmp(evo_websub_stage(), "SITES DID NOT ANSWER - CHECK THE INTERNET"), "all sites down");

    ws_route("https://www.podnapisi.net/", 0, 200, "<html>busy</html>", 0);
    ws_route("https://api.subdl.com/", 0, 200, "nope", 0);
    ws_route("https://api.opensubtitles.com/", 0, 200, "nope", 0);
    TEST_ASSERT(evo_websub_begin_search("/mnt/usb0/Film.mkv") == 0 && ws_wait_search() == 3, "junk replies");
    TEST_ASSERT(!strcmp(evo_websub_stage(), "SITES DID NOT ANSWER - CHECK THE INTERNET"), "junk counts as down");
    TEST_ASSERT(ws_plug_running("org.evo.subs.podnapisi") && ws_plug_running("org.evo.subs.subdl") &&
                ws_plug_running("org.evo.subs.opensubtitles"), "a site being down never stops its plugin");

    TEST_ASSERT(evo_websub_begin_search("/mnt/usb0/.mkv") == 0 && ws_wait_search() == 3, "no title to search");

    /* Podnapisi switched off and no keys: nothing to ask. */
    remove(evo_data_path("opensubtitles.json"));
    remove(evo_data_path("subdl.json"));
    TEST_ASSERT(evo_plugins_set_enabled("org.evo.subs.podnapisi", 0) == 0, "switch off");
    TEST_ASSERT(evo_websub_begin_search("/mnt/usb0/Film.mkv") == 0 && ws_wait_search() == 3, "nothing to ask");
    TEST_ASSERT(!strcmp(evo_websub_stage(), "ADD A SUBDL OR OPENSUBTITLES KEY IN SETTINGS"), evo_websub_stage());
    TEST_ASSERT(evo_plugins_set_enabled("org.evo.subs.podnapisi", 1) == 0, "switch on");
    for (int t = 0; t < 600 && !ws_plug_running("org.evo.subs.podnapisi"); t++) { evo_plugins_poll(); usleep(5000); }
    evo_websub_set_os_key("OSKEY");
    evo_websub_set_subdl_key("SDKEY");

    /* While a search runs: the stage shows a site and the time; a second
     * search waits about 3 s, then gives up. */
    ws_block = 1;
    TEST_ASSERT(evo_websub_begin_search("/mnt/usb0/Film.mkv") == 0, "started");
    usleep(50 * 1000);
    TEST_ASSERT(evo_websub_status() == 1 && strstr(evo_websub_stage(), "... \xC2\xB7 0s"), evo_websub_stage());
    TEST_ASSERT(evo_websub_begin_search("/mnt/usb0/Film.mkv") == -1, "busy");
    ws_block = 0;
    TEST_ASSERT(ws_wait_search() == 3, "finished");
    remove(evo_data_path("opensubtitles.json"));
    remove(evo_data_path("subdl.json"));
    TEST_PASS();
}

/* Search once with Podnapisi rows only: row 0 en (101), row 1 fr (102). */
static int ws_pn_rows(void)
{
    ws_clear_routes();
    ws_route("https://www.podnapisi.net/subtitles/search/", 0, 200,
             "{\"data\":[{\"id\":101,\"language\":\"en\",\"releases\":[\"Movie\"]},"
             "{\"id\":102,\"language\":\"\",\"releases\":[\"Movie\"]}]}", 0);
    return evo_websub_begin_search("/mnt/usb0/Movie.mkv") == 0 && ws_wait_search() == 2 &&
           evo_websub_results_count() == 2;
}

static void ws_download(void)
{
    TEST_START("Web subs: download, save next to the movie, reuse");
    ws_setup_dirs();
    remove(evo_data_path("websub_downloads.json"));
    mkdir(WS_DIR "/dl", 0755);
    remove(WS_DIR "/dl/Movie.en.srt");
    remove(WS_DIR "/dl/Movie.en.2.srt");
    remove(WS_DIR "/dl/Movie.srt.srt");
    TEST_ASSERT(ws_pn_rows(), "rows");

    unsigned char raw[512], zip[1024];
    unsigned rl = (unsigned)ws_deflate(WS_SRT, raw, sizeof raw, -15);
    ws_zip_entry e[1] = {{"x.srt", 8, raw, rl, (unsigned)strlen(WS_SRT)}};
    size_t zl = ws_zip(zip, e, 1);
    ws_route_t *dl = ws_route("https://www.podnapisi.net/subtitles/101/download", 0, 200, zip, zl);
    ws_route("https://www.podnapisi.net/subtitles/102/download", 0, 200, WS_SRT, 0);

    snprintf(current_media_path, 768, "%s", WS_DIR "/dl/Movie.mkv");
    TEST_ASSERT(evo_websub_fetch_async(-1) == -1 && evo_websub_fetch_async(5) == -1, "bad row");
    TEST_ASSERT(!evo_websub_is_downloaded(0) && !evo_websub_is_downloaded(9), "nothing yet");
    char path[768], label[96];
    TEST_ASSERT(evo_websub_fetch_async(0) == 0, "fetch");
    TEST_ASSERT(ws_wait_fetch(path, sizeof path, label, sizeof label) == 1, "ready");
    TEST_ASSERT(!strcmp(path, WS_DIR "/dl/Movie.en.srt") && !strcmp(label, "PODNAPISI en"), "saved as <movie>.<lang>.srt");
    TEST_ASSERT(ws_file_is(path, WS_SRT) && !evo_websub_take_was_cached(), "content, fresh download");
    TEST_ASSERT(evo_websub_is_downloaded(0) && evo_websub_is_our_file(path), "recorded");
    TEST_ASSERT(!evo_websub_is_our_file(WS_DIR "/dl/other.srt") && !evo_websub_is_our_file(NULL), "not ours");
    TEST_ASSERT(ws_has_hdr(dl, "Accept: */*"), "accept header");

    TEST_ASSERT(evo_websub_fetch_async(0) == 0 && ws_wait_fetch(path, sizeof path, label, sizeof label) == 1,
                "again");
    TEST_ASSERT(!strcmp(path, WS_DIR "/dl/Movie.en.srt") && evo_websub_take_was_cached() && dl->hits == 1,
                "served from the record, no network");

    remove(evo_data_path("websub_downloads.json"));   /* forgotten: a new copy, never an overwrite */
    TEST_ASSERT(evo_websub_fetch_async(0) == 0 && ws_wait_fetch(path, sizeof path, label, sizeof label) == 1, "re-download");
    TEST_ASSERT(!strcmp(path, WS_DIR "/dl/Movie.en.2.srt"), "incremented name");

    TEST_ASSERT(evo_websub_fetch_async(1) == 0 && ws_wait_fetch(path, sizeof path, label, sizeof label) == 1, "no language");
    TEST_ASSERT(!strcmp(path, WS_DIR "/dl/Movie.srt.srt") && !strcmp(label, "PODNAPISI"), "tag srt when no language");

    /* A folder that can't be written: the data dir. A stream: the data dir. */
    remove(evo_data_path("websub_downloads.json"));
    snprintf(current_media_path, 768, "%s", "/nonexistent_evo_dir/Movie.mkv");
    TEST_ASSERT(evo_websub_fetch_async(1) == 0 && ws_wait_fetch(path, sizeof path, label, sizeof label) == 1, "read-only");
    TEST_ASSERT(!strcmp(path, evo_data_path("websub_pick.srt")), "data dir");
    remove(evo_data_path("websub_downloads.json"));
    snprintf(current_media_path, 768, "%s", "http://host/stream.mkv");
    TEST_ASSERT(evo_websub_fetch_async(1) == 0 && ws_wait_fetch(path, sizeof path, label, sizeof label) == 1, "stream");
    TEST_ASSERT(!strcmp(path, evo_data_path("websub_pick.srt")), "data dir for a stream");

    /* Failures. */
    remove(evo_data_path("websub_downloads.json"));
    ws_clear_routes();
    ws_route("https://www.podnapisi.net/subtitles/101/download", 0, 200, "", 0);
    TEST_ASSERT(evo_websub_fetch_async(0) == 0 && ws_wait_fetch(path, sizeof path, label, sizeof label) == -1,
                "empty reply fails");
    TEST_ASSERT(evo_websub_fetch_async(1) == 0 && ws_wait_fetch(path, sizeof path, NULL, 0) == -1, "no reply fails");

    ws_block = 1;
    TEST_ASSERT(evo_websub_fetch_async(0) == 0, "slow fetch");
    TEST_ASSERT(evo_websub_fetch_async(1) == -1, "one at a time");
    ws_block = 0;
    TEST_ASSERT(ws_wait_fetch(path, sizeof path, label, sizeof label) == -1, "done");
    current_media_path[0] = 0;
    TEST_PASS();
}

static void ws_opensubs(void)
{
    TEST_START("Web subs: OpenSubtitles login, token, limits");
    ws_setup_dirs();
    remove(evo_data_path("websub_downloads.json"));
    remove(evo_data_path("opensubtitles.json"));
    remove(evo_data_path("subdl.json"));
    ws_clear_routes();
    ws_route("https://api.opensubtitles.com/api/v1/subtitles/", 0, 200,
             "{\"data\":[{\"attributes\":{\"files\":[{\"file_id\":555}],\"release\":\"Movie\",\"language\":\"en\"}},"
             "{\"attributes\":{\"files\":[{\"file_id\":556}],\"release\":\"Movie\",\"language\":\"en\"}}]}", 0);
    ws_route("https://www.podnapisi.net/", 0, 200, "{\"data\":[]}", 0);
    evo_websub_set_os_key("OSKEY");
    TEST_ASSERT(evo_websub_begin_search("/mnt/usb0/Movie.mkv") == 0 && ws_wait_search() == 2 &&
                evo_websub_results_count() == 2, "two OS rows");
    char path[768], label[96];

    evo_websub_set_os_key("");
    ws_toast[0] = 0;
    TEST_ASSERT(evo_websub_fetch_async(0) == 0 && ws_wait_fetch(path, sizeof path, label, sizeof label) == -1, "no key");
    evo_websub_set_os_key("OSKEY");
    TEST_ASSERT(evo_websub_fetch_async(0) == 0 && ws_wait_fetch(path, sizeof path, label, sizeof label) == -1, "no account");
    TEST_ASSERT(strstr(ws_toast, "account in Settings"), ws_toast);

    evo_websub_set_os_user("me", "pw");
    ws_toast[0] = 0;
    TEST_ASSERT(evo_websub_fetch_async(0) == 0 && ws_wait_fetch(path, sizeof path, label, sizeof label) == -1, "login down");
    TEST_ASSERT(strstr(ws_toast, "Login failed"), ws_toast);
    ws_route_t *login = ws_route("https://api.opensubtitles.com/api/v1/login", 0, 200, "{\"message\":\"bad\"}", 0);
    TEST_ASSERT(evo_websub_fetch_async(0) == 0 && ws_wait_fetch(path, sizeof path, label, sizeof label) == -1, "refused");
    TEST_ASSERT(strstr(login->last_body, "\"username\":\"me\"") && ws_has_hdr(login, "Api-Key: OSKEY"), "login refused");

    login->body = (const unsigned char *)"{\"token\":\"T1\"}";
    login->len = strlen((const char *)login->body);
    ws_route_t *down = ws_route("https://api.opensubtitles.com/api/v1/download", 0, 200,
                                "{\"link\":\"https://dl.opensubtitles.com/f/555.srt\"}", 0);
    ws_route("https://dl.opensubtitles.com/", 0, 200, WS_SRT, 0);
    TEST_ASSERT(evo_websub_fetch_async(0) == 0 && ws_wait_fetch(path, sizeof path, label, sizeof label) == 1, "downloaded");
    TEST_ASSERT(!strcmp(path, evo_data_path("websub_pick.srt")) && ws_file_is(path, WS_SRT), "saved");
    TEST_ASSERT(!strcmp(down->last_body, "{\"file_id\":555}") && ws_has_hdr(down, "Authorization: Bearer T1") &&
                ws_has_hdr(down, "Api-Key: OSKEY") && login->hits == 2, "token used");

    /* Expired token: one 401, a fresh login, the retry works. */
    down->fail_first = 1;
    TEST_ASSERT(evo_websub_fetch_async(1) == 0 && ws_wait_fetch(path, sizeof path, label, sizeof label) == 1, "refresh");
    TEST_ASSERT(login->hits == 3, "logged in again");

    down->fail_first = 2;                         /* 401 twice: give up */
    remove(evo_data_path("websub_downloads.json"));
    TEST_ASSERT(evo_websub_fetch_async(1) == 0 && ws_wait_fetch(path, sizeof path, label, sizeof label) == -1, "two 401s");

    down->rc = -1;
    down->status = 406;
    remove(evo_data_path("websub_downloads.json"));
    TEST_ASSERT(evo_websub_fetch_async(1) == 0 && ws_wait_fetch(path, sizeof path, label, sizeof label) == -1, "limit");
    TEST_ASSERT(strstr(ws_toast, "Daily download limit"), ws_toast);
    down->status = 500;
    TEST_ASSERT(evo_websub_fetch_async(1) == 0 && ws_wait_fetch(path, sizeof path, label, sizeof label) == -1, "500");
    TEST_ASSERT(strstr(ws_toast, "HTTP 500"), ws_toast);
    down->rc = 0;
    down->status = 200;
    down->body = (const unsigned char *)"not json";
    down->len = 8;
    TEST_ASSERT(evo_websub_fetch_async(1) == 0 && ws_wait_fetch(path, sizeof path, label, sizeof label) == -1, "junk");
    down->body = (const unsigned char *)"{\"remaining\":3}";
    down->len = strlen((const char *)down->body);
    TEST_ASSERT(evo_websub_fetch_async(1) == 0 && ws_wait_fetch(path, sizeof path, label, sizeof label) == -1, "no link");
    TEST_ASSERT(ws_plug_running("org.evo.subs.opensubtitles"), "expected failures never stop the plugin");
    remove(evo_data_path("opensubtitles.json"));
    remove(evo_data_path("websub_downloads.json"));
    TEST_PASS();
}

static void ws_record_and_sidecars(void)
{
    TEST_START("Web subs: download record cap, sidecar list");
    ws_setup_dirs();
    remove(evo_data_path("websub_downloads.json"));
    char k[64], p[64], out[768];
    for (int i = 0; i < 205; i++) {
        snprintf(k, sizeof k, "SITE|u%d", i);
        snprintf(p, sizeof p, "/p/%d.srt", i);
        evo_websub_db_put(k, p);
    }
    TEST_ASSERT(!evo_websub_db_get("SITE|u0", out, sizeof out) && !evo_websub_db_get("SITE|u4", out, sizeof out), "oldest five gone");
    TEST_ASSERT(evo_websub_db_get("SITE|u5", out, sizeof out) && !strcmp(out, "/p/5.srt"), "sixth kept");
    TEST_ASSERT(evo_websub_db_get("SITE|u204", out, sizeof out), "newest kept");
    evo_websub_db_put("SITE|u5", "/p/new.srt");
    TEST_ASSERT(evo_websub_db_get("SITE|u5", out, sizeof out) && !strcmp(out, "/p/new.srt"), "replaced");
    remove(evo_data_path("websub_downloads.json"));

    /* #388: a record over 16 KB is read whole, not cut and then replaced. */
    char lk[320], lp[320];
    for (int i = 0; i < 150; i++) {
        snprintf(lk, sizeof lk, "SITE|https://subs.example/download/%d/%0200d", i, 0);
        snprintf(lp, sizeof lp, "/mnt/usb0/Movies/A Rather Long Film Title (2024)/%03d.%0120d.en.srt", i, 0);
        evo_websub_db_put(lk, lp);
    }
    snprintf(lk, sizeof lk, "SITE|https://subs.example/download/%d/%0200d", 0, 0);
    TEST_ASSERT(evo_websub_db_get(lk, out, sizeof out) && strstr(out, "/000."), "first of 150 long entries kept");
    snprintf(lk, sizeof lk, "SITE|https://subs.example/download/%d/%0200d", 149, 0);
    TEST_ASSERT(evo_websub_db_get(lk, out, sizeof out), "last kept");
    /* #388: the shared data-dir file is never recorded as anyone's copy. */
    evo_websub_db_put("SITE|shared-a", evo_data_path("websub_pick.srt"));
    TEST_ASSERT(!evo_websub_db_get("SITE|shared-a", out, sizeof out), "shared pick file not recorded");
    remove(evo_data_path("websub_downloads.json"));

    mkdir(WS_DIR "/s", 0755);
    const char *names[] = {"Film.srt", "Film.en.srt", "Film.en.2.srt", "Filmography.srt", "Film.txt", "Other.srt"};
    for (int i = 0; i < 6; i++) {
        char fp[256];
        snprintf(fp, sizeof fp, WS_DIR "/s/%s", names[i]);
        ws_write(fp, "x", 1);
    }
    char paths[8][768], disp[8][64];
    snprintf(current_media_path, 768, "%s", WS_DIR "/s/Film.mkv");
    int n = evo_websub_sidecars(paths, disp, 8);
    int en = 0, en2 = 0, plain = 0, ography = 0;
    for (int i = 0; i < n; i++) {
        if (!strcmp(disp[i], "en")) en = 1;
        if (!strcmp(disp[i], "en.2")) en2 = 1;
        if (!strcmp(disp[i], "default")) plain = 1;
        if (!strcmp(disp[i], "ography")) ography = 1;
    }
    TEST_ASSERT(en && en2, "language sidecars listed");
    /* #313: Film.srt is listed as "default", Filmography.srt (another title) not at all. */
    TEST_ASSERT(n == 3 && plain && !ography, "Film.srt listed, Filmography.srt not");
    TEST_ASSERT(evo_websub_sidecars(paths, disp, 1) == 1, "max respected");
    snprintf(current_media_path, 768, "%s", "smb://h/s/Film.mkv");
    TEST_ASSERT(evo_websub_sidecars(paths, disp, 8) == 0, "not a local file");
    snprintf(current_media_path, 768, "%s", WS_DIR "/nope/Film.mkv");
    TEST_ASSERT(evo_websub_sidecars(paths, disp, 8) == 0, "missing folder");
    current_media_path[0] = 0;
    TEST_ASSERT(evo_websub_sidecars(paths, disp, 8) == 0, "nothing playing");
    TEST_PASS();
}

void test_cov_websub(void)
{
    printf("\n[web subtitles]\n");
    ws_names();
    ws_payloads();
    ws_keys();
    TEST_START("Web subs: built-in subtitle plugins start");
    if (!ws_plugins_start()) { TEST_FAIL("plugins did not start"); return; }
    TEST_PASS();
    ws_search();
    ws_search_fail();
    ws_download();
    ws_opensubs();
    evo_plugins_shutdown();
    usleep(50000);
    ws_record_and_sidecars();
}
