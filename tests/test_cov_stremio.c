/*
 * tests/test_cov_stremio.c - the Stremio addon engine's pure parts: addon
 * addresses, manifests, catalog rows, library rows, seasons and episodes.
 *
 * Its helpers are static, so the provider source is included here (and is
 * not in run_tests.sh's SRCS on its own). No request is sent.
 */

#include "evo_net.h"

/* The engine's fixed hosts (the built-in Cinemeta, OpenSubtitles v3) are
 * sent to the local stub server while the network tests run; see st_shim. */
int st_shim_async(const char *m, const char *u, const char *p, const char **h, int n, evo_net_cb cb, void *ud);
int st_shim_slow(const char *m, const char *u, const char *p, const char **h, int n, evo_net_cb cb, void *ud);
int st_shim_avio(const char *m, const char *u, const char *p, const char **h, int n, evo_net_cb cb, void *ud);
#define evo_net_request_async      st_shim_async
#define evo_net_request_async_slow st_shim_slow
#define evo_net_request_async_avio st_shim_avio
#include "../projects/evoplayer/addons/src/provider_stremio.c"
#undef evo_net_request_async
#undef evo_net_request_async_slow
#undef evo_net_request_async_avio

#include <stdio.h>
#include <string.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

static int got_ok, got_count;
static evo_provider_item_t got[16];
static void items_cb(int ok, const evo_provider_item_t *items, int count, int has_more, void *ud)
{
    (void)has_more; (void)ud;
    got_ok = ok;
    got_count = count;
    for (int i = 0; i < count && i < 16; ++i)
        got[i] = items[i];
}

static const char *addr(const char *in)
{
    static char url[AD_URL];
    if (ad_parse_address(in, url, sizeof url) != 0) return "<err>";
    return url;
}

static void st_addresses(void)
{
    TEST_START("Stremio: addon addresses and labels");
    TEST_ASSERT(!strcmp(addr("stremio://torrentio.strem.fun/manifest.json"),
                        "https://torrentio.strem.fun/manifest.json"), "stremio scheme");
    TEST_ASSERT(!strcmp(addr("https://a.example/x/"), "https://a.example/x/manifest.json"), "trailing slash");
    TEST_ASSERT(!strcmp(addr("http://a.example/manifest.json"), "http://a.example/manifest.json"), "kept");
    TEST_ASSERT(!strcmp(addr("addon.example.com"), "https://addon.example.com/manifest.json"), "bare host https");
    TEST_ASSERT(!strcmp(addr("192.168.1.4:7000"), "http://192.168.1.4:7000/manifest.json"), "lan http");
    TEST_ASSERT(!strcmp(addr("10.0.0.2"), "http://10.0.0.2/manifest.json"), "10/8 http");
    TEST_ASSERT(!strcmp(addr("172.20.1.1"), "http://172.20.1.1/manifest.json"), "172.16/12 http");
    TEST_ASSERT(!strcmp(addr("172.40.1.1"), "https://172.40.1.1/manifest.json"), "172.40 is public");
    TEST_ASSERT(!strcmp(addr("not an address"), "<err>"), "spaces");
    TEST_ASSERT(!strcmp(addr("nodot"), "<err>"), "no dot");

    char buf[32] = "  \tpadded \r\n";
    TEST_ASSERT(!strcmp(ad_trim(buf), "padded"), "trim");

    addon_t a;
    memset(&a, 0, sizeof a);
    snprintf(a.url, sizeof a.url, "https://x.example/sub/manifest.json");
    ad_set_base(&a);
    TEST_ASSERT(!strcmp(a.base, "https://x.example/sub"), "base");
    snprintf(a.url, sizeof a.url, "https://x.example//");
    ad_set_base(&a);
    TEST_ASSERT(!strcmp(a.base, "https://x.example"), "base slashes");

    TEST_ASSERT(!strcmp(type_label("movie"), "Movies") && !strcmp(type_label("series"), "Series") &&
                !strcmp(type_label("tv"), "TV") && !strcmp(type_label("channel"), "Channels") &&
                !strcmp(type_label("other"), "other"), "type labels");
    TEST_PASS();
}

static void st_manifest(void)
{
    TEST_START("Stremio: manifest resources, prefixes, catalogs");
    const char *json =
        "{\"name\":\"Test Addon\",\"types\":[\"movie\",\"series\"],"
        " \"idPrefixes\":[\"tt\"],"
        " \"resources\":[\"catalog\",\"meta\","
        "   {\"name\":\"stream\",\"types\":[\"movie\"],\"idPrefixes\":[\"kitsu:\"]},"
        "   {\"name\":\"subtitles\"},{\"types\":[\"x\"]},7],"
        " \"catalogs\":["
        "   {\"type\":\"movie\",\"id\":\"top\",\"name\":\"Top\",\"extra\":[{\"name\":\"search\"}]},"
        "   {\"type\":\"series\",\"id\":\"genre\",\"extra\":[{\"name\":\"genre\",\"isRequired\":true}]},"
        "   {\"type\":\"movie\",\"id\":\"old\",\"extraRequired\":[\"skip\"],\"extraSupported\":[\"search\"]},"
        "   {\"type\":\"movie\"}]}";
    cJSON *m = cJSON_Parse(json);
    TEST_ASSERT(m != NULL, "json");
    addon_t a;
    memset(&a, 0, sizeof a);
    parse_manifest(&a, m);
    cJSON_Delete(m);
    TEST_ASSERT(!strcmp(a.name, "Test Addon"), "name");
    TEST_ASSERT(a.has_meta && a.has_stream && a.has_subs, "resources");
    TEST_ASSERT(!strcmp(a.meta_types, ",movie,series,"), "meta types from top level");
    TEST_ASSERT(!strcmp(a.stream_types, ",movie,"), "stream types from resource");
    TEST_ASSERT(!strcmp(a.prefixes, ",tt,kitsu:,"), "prefixes merged");
    TEST_ASSERT(prefix_ok(&a, "tt0111161") && prefix_ok(&a, "kitsu:1") && !prefix_ok(&a, "tmdb:1"), "prefix_ok");
    TEST_ASSERT(list_has(a.meta_types, "series") && !list_has(a.stream_types, "series"), "list_has");
    TEST_ASSERT(list_has("", "anything"), "empty list = any");
    TEST_ASSERT(a.ncats == 3, "catalogs");
    TEST_ASSERT(!strcmp(a.cats[0].name, "Top") && a.cats[0].searchable && !a.cats[0].needs_extra, "searchable");
    TEST_ASSERT(!strcmp(a.cats[1].name, "genre") && a.cats[1].needs_extra, "required extra");
    TEST_ASSERT(a.cats[2].needs_extra && a.cats[2].searchable, "old style extras");

    memset(&a, 0, sizeof a);
    m = cJSON_Parse("{}");
    parse_manifest(&a, m);
    cJSON_Delete(m);
    TEST_ASSERT(!strcmp(a.name, "Addon") && a.ncats == 0 && !a.has_meta, "empty manifest");
    addon_t none;
    memset(&none, 0, sizeof none);
    TEST_ASSERT(prefix_ok(&none, "anything"), "no prefixes = any");
    TEST_PASS();
}

static void st_map_meta(void)
{
    TEST_START("Stremio: catalog meta to row");
    S = &g_addons;
    cJSON *m = cJSON_Parse(
        "{\"id\":\"tmdb:5\",\"imdb_id\":\"tt0000005\",\"type\":\"series\",\"name\":\"Show\","
        " \"releaseInfo\":\"2019-\",\"imdbRating\":\"8.1\",\"description\":\"About.\","
        " \"runtime\":\"45 min\",\"genres\":[\"Drama\",\"Crime\",\"Mystery\",\"Extra\"],"
        " \"poster\":\"https://img/p.jpg\",\"background\":\"https://img/b.jpg\",\"logo\":\"https://img/l.png\"}");
    evo_provider_item_t it;
    map_meta(2, m, &it);
    cJSON_Delete(m);
    TEST_ASSERT(!strcmp(it.id, "s:2:series:tt0000005"), "imdb id preferred");
    TEST_ASSERT(!strcmp(it.title, "Show") && !strcmp(it.rating, "8.1"), "title, rating");
    TEST_ASSERT(strstr(it.subtitle, "2019-") == it.subtitle && strstr(it.subtitle, "8.1"), "subtitle");
    TEST_ASSERT(strstr(it.facts, "45 min") && strstr(it.facts, "Drama"), "facts");
    TEST_ASSERT(!strcmp(it.art_url, "https://img/p.jpg") && !strcmp(it.art_alt_url, "https://img/b.jpg") &&
                !strcmp(it.backdrop_url, "https://img/b.jpg") && !strcmp(it.logo_url, "https://img/l.png"), "art");
    TEST_ASSERT(it.is_folder && it.kind == EVO_MEDIA_FOLDER && it.detail == 2, "series is a folder");
    const seen_t *s = seen_get("tt0000005");
    TEST_ASSERT(s && !strcmp(s->name, "Show") && !strcmp(s->poster, "https://img/p.jpg"), "remembered");

    m = cJSON_Parse("{\"id\":\"tt9\",\"type\":\"movie\",\"name\":\"Film\",\"poster\":\"/rel.jpg\"}");
    map_meta(0, m, &it);
    cJSON_Delete(m);
    TEST_ASSERT(!strcmp(it.id, "m:0:movie:tt9") && !strcmp(it.subtitle, "Movies"), "movie");
    TEST_ASSERT(it.art_url[0] == 0 && it.kind == EVO_MEDIA_VIDEO && it.detail == 1, "relative poster dropped");
    TEST_ASSERT(seen_get("nope") == NULL, "unknown id");

    /* Text longer than the line is cut, and nothing is written behind it. */
    char lng[121], js[600];
    memset(lng, 'x', sizeof lng - 1);
    lng[sizeof lng - 1] = '\0';
    snprintf(js, sizeof js, "{\"id\":\"tt8\",\"type\":\"movie\",\"name\":\"Long\",\"releaseInfo\":\"%s\","
             "\"imdbRating\":\"%.60s\",\"runtime\":\"%.100s\",\"genres\":[\"Drama\"]}", lng, lng, lng);
    m = cJSON_Parse(js);
    map_meta(0, m, &it);
    TEST_ASSERT(strlen(it.facts) == sizeof it.facts - 1 && !it.is_live && !it.played && !it.favorite, "long facts cut");
    static evo_provider_row_t rows[8];
    int n = 0;
    build_details(m, rows, &n, 8);
    cJSON_Delete(m);
    TEST_ASSERT(n > 0 && !strcmp(rows[0].title, "Rating") && !strncmp(rows[0].detail, "xxx", 3), "long details line cut");
    TEST_PASS();
}

static void st_library_rows(void)
{
    TEST_START("Stremio: library and Continue Watching rows");
    S = &g_addons;
    cJSON *li = cJSON_Parse(
        "{\"_id\":\"tt100\",\"type\":\"series\",\"name\":\"Show\",\"poster\":\"https://p\","
        " \"state\":{\"video_id\":\"tt100:2:5\",\"timeOffset\":600000,\"duration\":3000000,"
        "            \"lastWatched\":\"2026-11-03T21:04:05.000Z\"},\"_mtime\":\"2026-01-01\"}");
    evo_provider_item_t it;
    lib_map(li, 1, &it);
    TEST_ASSERT(!strcmp(it.id, "e:0:series:tt100:2:5"), "episode id");
    TEST_ASSERT(!strcmp(it.subtitle, "S2 E5"), "season/episode");
    TEST_ASSERT(it.resume_pos_sec == 600 && it.duration_sec == 3000, "resume");
    TEST_ASSERT(strstr(it.facts, "40 min left") != NULL, "minutes left");
    TEST_ASSERT(!strcmp(lib_sort_key(li, 1), "2026-11-03T21:04:05.000Z") &&
                !strcmp(lib_sort_key(li, 0), "2026-01-01"), "sort keys");

    lib_map(li, 0, &it);                 /* the library shelf: the series itself */
    TEST_ASSERT(!strcmp(it.id, "s:0:series:tt100") && it.is_folder && !strcmp(it.subtitle, "Series"), "series row");
    cJSON_Delete(li);

    li = cJSON_Parse("{\"_id\":\"tt7\",\"type\":\"\",\"name\":\"\"}");
    lib_map(li, 0, &it);
    TEST_ASSERT(!strcmp(it.id, "m:0:movie:tt7") && !strcmp(it.title, "tt7") && !strcmp(it.subtitle, "Movies"), "untyped movie");
    cJSON_Delete(li);

    li = cJSON_Parse("{\"_id\":\"tt8\",\"type\":\"series\",\"state\":{\"video_id\":\"weird\"}}");
    lib_map(li, 1, &it);
    TEST_ASSERT(!strcmp(it.subtitle, "Series") && it.kind == EVO_MEDIA_VIDEO, "unparsed episode id");
    cJSON_Delete(li);
    TEST_ASSERT(lib_num(NULL, "x") == 0.0 && !strcmp(lib_str(NULL, "x"), ""), "null helpers");
    TEST_PASS();
}

static void st_seasons_episodes(void)
{
    TEST_START("Stremio: seasons and episodes from meta");
    S = &g_addons;
    cJSON_Delete(S->meta);
    S->meta = cJSON_Parse(
        "{\"meta\":{\"poster\":\"https://p.jpg\",\"background\":\"https://b.jpg\",\"videos\":["
        " {\"id\":\"tt1:2:2\",\"season\":2,\"episode\":2,\"title\":\"Two-Two\",\"released\":\"2020-05-02T00:00:00Z\"},"
        " {\"id\":\"tt1:1:1\",\"season\":1,\"episode\":1,\"name\":\"Pilot\",\"overview\":\"Start.\"},"
        " {\"id\":\"tt1:2:1\",\"season\":2,\"episode\":1,\"thumbnail\":\"https://t.jpg\"},"
        " {\"id\":\"tt1:0:1\",\"season\":0,\"episode\":1,\"title\":\"Special\"},"
        " {\"season\":2,\"episode\":3,\"title\":\"No id\"}]}}");
    emit_seasons(1, "series", "tt1", items_cb, NULL);
    TEST_ASSERT(got_ok && got_count == 3, "three seasons");
    TEST_ASSERT(!strcmp(got[0].title, "Season 1") && !strcmp(got[0].subtitle, "1 episode"), "season 1");
    TEST_ASSERT(!strcmp(got[1].title, "Season 2") && !strcmp(got[1].subtitle, "3 episodes"), "season 2");
    TEST_ASSERT(!strcmp(got[2].title, "Specials"), "specials last");
    TEST_ASSERT(!strcmp(got[1].id, "ss:1:series:tt1:2"), "season id");
    TEST_ASSERT(!strcmp(got[0].art_url, "https://p.jpg") && !strcmp(got[0].art_alt_url, "https://b.jpg"), "season art");

    emit_episodes(1, "series", 2, items_cb, NULL);
    TEST_ASSERT(got_ok && got_count == 2, "season 2 episodes with ids");
    TEST_ASSERT(!strcmp(got[0].id, "e:1:series:tt1:2:1") && !strcmp(got[0].title, "Episode 1"), "sorted, untitled");
    TEST_ASSERT(!strcmp(got[1].title, "Two-Two") && strstr(got[1].subtitle, "2020-05-02"), "release date");
    emit_episodes(1, "series", 1, items_cb, NULL);
    TEST_ASSERT(got_count == 1 && !strcmp(got[0].title, "Pilot") && !strcmp(got[0].overview, "Start."), "name/overview");

    cJSON_Delete(S->meta);
    S->meta = cJSON_Parse("{\"meta\":{\"videos\":[{\"season\":3},{\"id\":\"a\"},"
                          "{\"id\":\"b\",\"episode\":2},{\"id\":\"c\",\"episode\":1}]}}");
    emit_episodes(1, "series", 1, items_cb, NULL);
    TEST_ASSERT(got_count == 3 && !strcmp(got[0].title, "Episode 1") &&
                !strcmp(got[1].title, "Episode 2") && !strcmp(got[1].id, "e:1:series:a") &&
                !strcmp(got[2].id, "e:1:series:b"), "fallback index and duplicate order");
    emit_episodes(1, "series", 9, items_cb, NULL);
    TEST_ASSERT(got_ok && got_count == 0, "empty season");

    /* Art fallbacks without a series poster. */
    evo_provider_item_t it;
    evo_provider_item_clear(&it);
    cJSON *bg_only = cJSON_Parse("{\"background\":\"https://b.jpg\"}");
    level_art(&it, bg_only, "https://own.jpg");
    TEST_ASSERT(!strcmp(it.art_url, "https://b.jpg") && !strcmp(it.art_alt_url, "https://own.jpg"), "backdrop then own");
    cJSON_Delete(bg_only);
    evo_provider_item_clear(&it);
    level_art(&it, NULL, "https://own.jpg");
    TEST_ASSERT(!strcmp(it.art_url, "https://own.jpg") && it.art_alt_url[0] == 0, "own only");

    cJSON_Delete(S->meta);
    S->meta = NULL;
    emit_seasons(1, "series", "tt1", items_cb, NULL);
    TEST_ASSERT(got_ok && got_count == 0, "no meta");
    TEST_PASS();
}

/* ======================================================================== */
/* The engine against the stub server                                       */
/* ======================================================================== */

#include "test_http_stub.h"
#include "evo_error.h"
#include <unistd.h>

static int s_port;

static const char *st_shim(const char *url, char *buf, size_t cap)
{
    static const char *const from[] = { CINEMETA_BASE, OPENSUBS_BASE };
    static const char *const to[] = { "/cinemeta", "/opensubs" };
    for (int i = 0; s_port > 0 && i < 2; i++) {
        size_t n = strlen(from[i]);
        if (!strncmp(url, from[i], n)) {
            snprintf(buf, cap, "http://127.0.0.1:%d%s%s", s_port, to[i], url + n);
            return buf;
        }
    }
    return url;
}

int st_shim_async(const char *m, const char *u, const char *p, const char **h, int n, evo_net_cb cb, void *ud)
{
    char b[2048];
    return evo_net_request_async(m, st_shim(u, b, sizeof b), p, h, n, cb, ud);
}

int st_shim_slow(const char *m, const char *u, const char *p, const char **h, int n, evo_net_cb cb, void *ud)
{
    char b[2048];
    return evo_net_request_async_slow(m, st_shim(u, b, sizeof b), p, h, n, cb, ud);
}

int st_shim_avio(const char *m, const char *u, const char *p, const char **h, int n, evo_net_cb cb, void *ud)
{
    char b[2048];
    return evo_net_request_async_avio(m, st_shim(u, b, sizeof b), p, h, n, cb, ud);
}

static char s_bodies[24][4096];
static stub_route s_routes[24];
static int s_nroutes;

static int sroute(const char *path, int status, const char *json)
{
    int i = s_nroutes++;
    snprintf(s_bodies[i], sizeof s_bodies[i],
             "HTTP/1.1 %d X\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n\r\n%s",
             status, strlen(json), json);
    s_routes[i] = (stub_route){ "GET", path, s_bodies[i], 0, 0 };
    return i;
}

static int  n_done, n_ok, n_count, n_more;
static evo_provider_item_t n_items[24];
static evo_provider_row_t  n_rows[20];
static evo_stream_choice_t n_ch[8];

static void n_reset(void) { n_done = n_ok = n_count = n_more = 0; }

static void n_items_cb(int ok, const evo_provider_item_t *items, int count, int has_more, void *ud)
{
    (void)ud;
    n_done = 1; n_ok = ok; n_more = has_more;
    n_count = count > 24 ? 24 : count;
    if (items) memcpy(n_items, items, (size_t)n_count * sizeof *items);
}

static void n_rows_cb(int ok, const evo_provider_row_t *rows, int count, void *ud)
{
    (void)ud;
    n_done = 1; n_ok = ok;
    n_count = count > 20 ? 20 : count;
    if (rows) memcpy(n_rows, rows, (size_t)n_count * sizeof *rows);
}

static void n_resolve_cb(int ok, const evo_stream_choice_t *ch, int count, void *ud)
{
    (void)ud;
    n_done = 1; n_ok = ok;
    n_count = count > 8 ? 8 : count;
    if (ch) memcpy(n_ch, ch, (size_t)n_count * sizeof *ch);
}

static int n_pump(void)
{
    for (int t = 0; t < 600 && !n_done; t++) {
        evo_net_poll();
        if (!n_done) usleep(5 * 1000);
    }
    /* Let stragglers (subtitles) land too. */
    for (int t = 0; t < 6; t++) { evo_net_poll(); usleep(5 * 1000); }
    return n_done;
}

static int n_last_has(const char *needle)
{
    static char req[8192];
    stub_last_request(req, sizeof req);
    return strstr(req, needle) != NULL;
}

static void put_file(const char *leaf, const char *text)
{
    FILE *f = fopen(evo_data_path(leaf), "wb");
    if (!f) return;
    fputs(text, f);
    fclose(f);
}

static void st_net_browse(void)
{
    char src[128];

    TEST_START("Stremio net: addon list, home shelves, catalog pages");
    S = &g_addons;
    TEST_ASSERT(ad_set_source("") == 0 && evo_stremio_addon_count() == 0 && !ad_is_configured(), "cleared");
    snprintf(src, sizeof src, "http://127.0.0.1:%d/a1/manifest.json", s_port);
    TEST_ASSERT(ad_set_source(src) == 0 && ad_set_source(src) == 0, "added once");
    snprintf(src, sizeof src, "  127.0.0.1:%d/a2/ ", s_port);
    TEST_ASSERT(ad_set_source(src) == 0 && evo_stremio_addon_count() == 2 && ad_is_configured(), "second, typed without a scheme");
    TEST_ASSERT(ad_set_source("not an address") == -1, "junk refused");
    TEST_ASSERT(strstr(evo_stremio_addon_url(1), "/a2/manifest.json") && !evo_stremio_addon_url(5)[0], "addon urls");
    TEST_ASSERT(strstr(evo_stremio_addon_name(0), "127.0.0.1") && !evo_stremio_addon_name(-1)[0], "label before the manifest");
    TEST_ASSERT(S->ad[S->nad - 1].builtin && !ad_get_source()[0], "Cinemeta rides at the end");

    /* From the saved file, as at start-up. */
    TEST_ASSERT(ad_init_all() == 0 && evo_stremio_addon_count() == 2 && S->ad[0].loaded == 0, "reloaded");

    n_reset();
    TEST_ASSERT(ad_list_catalog("", 0, n_items_cb, NULL) == 0 && n_pump() && n_ok, "home");
    TEST_ASSERT(n_count == 3 && !strcmp(n_items[0].id, "c:0:movie:top") && !strcmp(n_items[0].title, "Top") &&
                !strcmp(n_items[0].subtitle, "Stub Addon \xC2\xB7 Movies"), "first shelf");
    TEST_ASSERT(!strcmp(n_items[1].id, "c:0:series:shows") && !strcmp(n_items[1].title, "shows"), "second shelf");
    TEST_ASSERT(!strcmp(n_items[2].id, "x:1") && strstr(n_items[2].subtitle, "Could not load"), "failed addon");
    TEST_ASSERT(S->ad[2].loaded == 1 && !strcmp(S->ad[2].name, "Cinemeta"), "Cinemeta loaded, catalogs not lent");
    TEST_ASSERT(!strcmp(evo_stremio_addon_name(0), "Stub Addon"), "named after its manifest");
    TEST_ASSERT(ad_list_catalog("", 1, n_items_cb, NULL) == -1, "home has one page");

    n_reset();
    TEST_ASSERT(ad_list_catalog("x:1", 0, n_items_cb, NULL) == 0 && n_done && n_ok && n_count == 0, "failed addon is empty");

    n_reset();
    TEST_ASSERT(ad_list_catalog("c:0:movie:top", 0, n_items_cb, NULL) == 0 && n_pump() && n_ok, "catalog");
    TEST_ASSERT(n_count == 20 && n_more && !strcmp(n_items[0].id, "m:0:movie:tt100") && n_last_has("GET /a1/catalog/movie/top.json "), "first page");
    n_reset();
    TEST_ASSERT(ad_list_catalog("c:0:movie:top", 1, n_items_cb, NULL) == 0 && n_pump() && n_ok && n_count == 1 && !n_more, "next page");
    TEST_ASSERT(n_last_has("GET /a1/catalog/movie/top/skip=20.json "), "skip paging");
    {
        /* #387: a catalog without "skip" sends its whole list each time: one page. */
        static char all[4096];
        size_t k = (size_t)snprintf(all, sizeof all, "{\"metas\":[");
        for (int i = 0; i < 30; ++i)
            k += (size_t)snprintf(all + k, sizeof all - k, "%s{\"id\":\"tt%d\",\"type\":\"series\",\"name\":\"S%d\"}",
                                  i ? "," : "", 700 + i, i);
        snprintf(all + k, sizeof all - k, "]}");
        TEST_ASSERT(S->ad[0].cats[1].pageable == 0 && S->ad[0].cats[0].pageable == 1, "skip read from the manifest");
        cat_ctx_t *x = (cat_ctx_t *)calloc(1, sizeof *x);
        x->set = S; x->a = 0; x->cb = n_items_cb;
        n_reset();
        on_catalog(1, 200, all, strlen(all), x);
        TEST_ASSERT(n_done && n_ok && n_count == 24 && !n_more, "no skip: no next page");   /* n_items keeps 24 */
    }
    n_reset();
    {
        int before = stub_requests();
        TEST_ASSERT(ad_list_catalog("c:0:movie:top", 0, n_items_cb, NULL) == 0 && n_done && n_count == 20, "page 0 from the disk cache");
        TEST_ASSERT(stub_requests() == before, "no request for a fresh cache");
    }
    n_reset();
    TEST_ASSERT(ad_list_catalog("c:0:series:gone", 0, n_items_cb, NULL) == 0 && n_pump() && !n_ok, "missing catalog");
    TEST_ASSERT(ad_list_catalog("c:9:movie:top", 0, n_items_cb, NULL) == -1 && ad_list_catalog("q:1", 0, n_items_cb, NULL) == -1, "bad ids");
    TEST_ASSERT(ad_list_catalog("s:0:series:tt1", 1, n_items_cb, NULL) == -1, "series in one page");
    TEST_PASS();
}

static void st_net_series_and_search(void)
{
    TEST_START("Stremio net: seasons, details, search");
    S = &g_addons;

    n_reset();
    TEST_ASSERT(ad_list_catalog("s:0:series:tt1", 0, n_items_cb, NULL) == 0 && n_pump() && n_ok && n_count == 1, "seasons");
    TEST_ASSERT(!strcmp(n_items[0].id, "ss:0:series:tt1:1") && n_last_has("GET /a1/meta/series/tt1.json "), "season row");
    n_reset();
    {
        int before = stub_requests();
        TEST_ASSERT(ad_list_catalog("ss:0:series:tt1:1", 0, n_items_cb, NULL) == 0 && n_done && n_count == 2, "episodes from the same meta");
        TEST_ASSERT(stub_requests() == before && !strcmp(n_items[1].id, "e:0:series:tt1:1:2"), "no second request");
    }
    TEST_ASSERT(ad_list_catalog("ss:0:series:nocolon", 0, n_items_cb, NULL) == -1, "season id without a number");

    n_reset();
    TEST_ASSERT(ad_panel("s:0:series:tt1", "details", n_rows_cb, NULL) == 0 && n_done && n_ok, "series details from the cached meta");
    TEST_ASSERT(!strcmp(n_rows[0].title, "Rating") && !strcmp(n_rows[0].detail, "8.1/10 IMDb \xC2\xB7 2010-2014 \xC2\xB7 45 min"), "rating row");
    TEST_ASSERT(!strcmp(n_rows[1].detail, "Drama, Crime") && !strcmp(n_rows[2].detail, "D1"), "genres and director");
    TEST_ASSERT(!strcmp(n_rows[3].title, "Actor A") && !strcmp(n_rows[3].group, "cast") &&
                !strcmp(n_rows[4].detail, "Role B") && !strcmp(n_rows[4].art_url, "https://ph/b.jpg"), "cast");

    n_reset();
    TEST_ASSERT(ad_panel("m:0:movie:tt5", "details", n_rows_cb, NULL) == 0 && n_pump() && n_ok, "movie details");
    TEST_ASSERT(!strcmp(n_rows[0].detail, "7.9/10 IMDb \xC2\xB7 1995") && !strcmp(n_rows[1].detail, "Action") &&
                !strcmp(n_rows[2].title, "Al") && !strcmp(n_rows[2].detail, "Vincent") && n_count == 3, "numeric rating, genre, links cast");
    n_reset();
    TEST_ASSERT(ad_panel("m:0:movie:tt404", "details", n_rows_cb, NULL) == 0 && n_pump() && !n_ok, "no details");
    TEST_ASSERT(ad_panel("m:0:movie:tt5", "cast", n_rows_cb, NULL) == -1 && ad_panel("e:0:x:y", "details", n_rows_cb, NULL) == -1, "panel edges");
    TEST_ASSERT(ad_panel("m:0:movie:kitsu:1", "details", n_rows_cb, NULL) == -1, "no addon for the prefix");
    TEST_ASSERT(ad_list_catalog("s:0:series:kitsu:9", 0, n_items_cb, NULL) == -1, "no meta addon");
    { char why[256]; TEST_ASSERT(evo_error_take(why, sizeof why) && strstr(why, "episode list"), "says why"); }

    n_reset();
    TEST_ASSERT(ad_search("heat wave", 0, n_items_cb, NULL) == 0 && n_pump() && n_ok, "search");
    TEST_ASSERT(n_count == 1 && !strcmp(n_items[0].title, "Heat"), "found once across catalogs");
    TEST_ASSERT(ad_search("", 0, n_items_cb, NULL) == -1 && ad_search("x", 1, n_items_cb, NULL) == -1, "search edges");
    TEST_PASS();
}

static void st_net_resolve(void)
{
    TEST_START("Stremio net: sources ranked, headers, subtitles");
    S = &g_addons;

    n_reset();
    TEST_ASSERT(ad_resolve("m:0:movie:tt5", n_resolve_cb, NULL) == 0 && n_pump() && n_ok, "resolve");
    TEST_ASSERT(n_count == 4, "four playable sources, torrents and magnets left out");
    TEST_ASSERT(!strcmp(n_ch[0].url, "http://cdn/remux.mkv") && !strcmp(n_ch[0].video_range, "Dolby Vision") &&
                n_ch[0].height == 2160 && !strcmp(n_ch[0].label, "Torrentio - Movie.2160p.DV.HDR10.REMUX"), "remux first");
    TEST_ASSERT(!strcmp(n_ch[0].headers, "User-Agent: X\r\nReferer: http://r\r\n"), "proxy headers, bad one dropped");
    TEST_ASSERT(!strcmp(n_ch[1].url, "https://cdn/web.mp4") && n_ch[1].height == 1080 && !strcmp(n_ch[1].video_codec, "h264"), "cached web-dl second");
    TEST_ASSERT(!strcmp(n_ch[2].label, "Stub Addon - Live") && !strcmp(n_ch[2].container, "hls"), "addon name, hls");
    TEST_ASSERT(!strcmp(n_ch[3].url, "http://cdn/cam.mp4"), "cam last");

    n_reset();
    TEST_ASSERT(ad_resolve("e:0:series:tt1:1:1", n_resolve_cb, NULL) == 0 && n_pump() && !n_ok, "torrents only");
    {
        char why[256] = "";
        TEST_ASSERT(evo_error_take(why, sizeof why) && strstr(why, "torrent"), "says why");
    }
    TEST_ASSERT(ad_resolve("s:0:series:tt1", n_resolve_cb, NULL) == -1 && ad_resolve(NULL, n_resolve_cb, NULL) == -1, "not playable");

    /* Before the manifests are in (resume from Home after a start): fetch, then resolve. */
    S->ad[0].loaded = 0;
    n_reset();
    TEST_ASSERT(ad_resolve("m:0:movie:tt5", n_resolve_cb, NULL) == 0 && n_pump() && n_ok && n_count == 4, "late resolve");
    TEST_PASS();
}

static void st_net_account_shelves(void)
{
    TEST_START("Stremio net: account add-ons and library shelves");
    S = &g_addons;

    put_file("stremio_account.json", "{\"authKey\":\"KEYX\",\"email\":\"\"}");
    put_file("stremio_addons.json",
             "[{\"transportUrl\":\"https://acc.example/manifest.json\",\"manifest\":{\"name\":\"Account Addon\","
             "  \"types\":[\"movie\"],\"resources\":[\"catalog\"],\"catalogs\":[{\"type\":\"movie\",\"id\":\"pop\",\"name\":\"Popular\"}]}},"
             " {\"transportUrl\":\"https://acc.example/manifest.json\"},"
             " {\"transportUrl\":\"http://127.0.0.1:11470/local/manifest.json\"},"
             " {\"transportUrl\":\"ftp://x\"}, {\"nope\":1},"
             " {\"transportUrl\":\"https://acc2.example/manifest.json\"}]");
    put_file("stremio_library.json",
             "[{\"_id\":\"tt1\",\"type\":\"series\",\"name\":\"Show\",\"removed\":false,\"temp\":false,\"_mtime\":\"2026-01-02\","
             "  \"state\":{\"timeOffset\":120000,\"duration\":2400000,\"video_id\":\"tt1:1:2\",\"lastWatched\":\"2026-11-01\"}},"
             " {\"_id\":\"tt5\",\"type\":\"movie\",\"name\":\"Heat\",\"removed\":false,\"temp\":false,\"_mtime\":\"2026-03-01\"},"
             " {\"_id\":\"tt6\",\"type\":\"movie\",\"name\":\"Gone\",\"removed\":true,\"temp\":false},"
             " {\"_id\":\"tt7\",\"type\":\"other\",\"name\":\"Other\"},"
             " {\"type\":\"movie\"}]");
    evo_sa_init();
    TEST_ASSERT(evo_sa_signed_in(), "account loaded from files");
    account_apply();
    TEST_ASSERT(acc_count() == 2 && S->ad[0].from_account && S->ad[0].loaded == 1 && S->ad[1].loaded == 0, "account addons first");
    TEST_ASSERT(evo_stremio_addon_count() == 2 && strstr(evo_stremio_addon_url(0), "/a1/"), "added ones still listed");
    account_apply();   /* same list: nothing moves */
    TEST_ASSERT(acc_count() == 2, "stable");

    n_reset();
    emit_root(n_items_cb, NULL);
    TEST_ASSERT(n_ok && !strcmp(n_items[0].id, "l:cw") && !strcmp(n_items[1].id, "l:lib") &&
                !strcmp(n_items[2].id, "c:0:movie:pop"), "account shelves lead Home");
    n_reset();
    TEST_ASSERT(ad_list_catalog("l:cw", 0, n_items_cb, NULL) == 0 && n_done && n_count == 1 &&
                !strcmp(n_items[0].subtitle, "S1 E2") && strstr(n_items[0].facts, "38 min left"), "Continue Watching");
    n_reset();
    TEST_ASSERT(ad_list_catalog("l:lib", 0, n_items_cb, NULL) == 0 && n_done && n_count == 2 &&
                !strcmp(n_items[0].title, "Heat") && !strcmp(n_items[1].title, "Show"), "library, newest first");

    /* Gone again: the files go, the account's addons leave the list. */
    remove(evo_data_path("stremio_account.json"));
    remove(evo_data_path("stremio_addons.json"));
    remove(evo_data_path("stremio_library.json"));
    evo_sa_init();
    account_apply();
    TEST_ASSERT(!evo_sa_signed_in() && acc_count() == 0 && evo_stremio_addon_count() == 2, "account gone");
    ad_report_progress("m:0:movie:tt5", 10, 100, EVO_PROVIDER_PLAY_STOP);   /* signed out: nothing */
    TEST_PASS();
}

static void st_net_nuvio(void)
{
    char src[128];

    TEST_START("Stremio net: Nuvio's addon list");

    remove(evo_data_path(evo_nuvio_store_file()));
    TEST_ASSERT(evo_nuvio_addon_count() == 0 && S->nad == 1, "nothing saved: Cinemeta only");
    snprintf(src, sizeof src, "http://127.0.0.1:%d/a1/manifest.json", s_port);
    TEST_ASSERT(evo_nuvio_addon_add(src) == 0, "add");
    TEST_ASSERT(evo_nuvio_addon_count() == 2, "Cinemeta kept, stub added");
    TEST_ASSERT(evo_nuvio_addon_add(src) == 0 && evo_nuvio_addon_count() == 2, "added once");
    TEST_ASSERT(evo_nuvio_addon_add("") == -1, "empty");

    n_reset();
    TEST_ASSERT(evo_nuvio_list_catalog("", 0, n_items_cb, NULL) == 0 && n_pump() && n_ok, "Nuvio home");
    TEST_ASSERT(n_count == 3 && !strcmp(n_items[0].id, "c:0:movie:popular") && !strcmp(n_items[1].id, "c:1:movie:top"), "Cinemeta is a real entry here");
    n_reset();
    TEST_ASSERT(evo_nuvio_search("heat", 0, n_items_cb, NULL) == 0 && n_pump() && n_ok && n_count == 1, "Nuvio search");
    n_reset();
    TEST_ASSERT(evo_nuvio_panel("m:1:movie:tt5", "details", n_rows_cb, NULL) == 0 && n_pump() && n_ok, "Nuvio panel");
    n_reset();
    TEST_ASSERT(evo_nuvio_resolve("m:1:movie:tt5", n_resolve_cb, NULL) == 0 && n_pump() && n_ok, "Nuvio resolve");
    TEST_ASSERT(!strcmp(evo_nuvio_addon_name(1), "Stub Addon"), "Nuvio name");

    /* The web app's per-profile envelope, with a switched-off addon. */
    put_file(evo_nuvio_store_file(),
             "{\"activeProfileId\":\"\\\"2\\\"\","
             "\"installedAddonUrls\":\"{\\\"profiles\\\":{\\\"2\\\":[\\\"https://off.example\\\",\\\"https://on.example/\\\"]}}\","
             "\"installedAddonEnabledStates\":\"{\\\"profiles\\\":{\\\"2\\\":{\\\"https://off.example\\\":false}}}\"}");
    TEST_ASSERT(evo_nuvio_addon_count() == 1 && !strcmp(S->ad[0].url, "https://on.example/manifest.json"), "profile 2, enabled only");
    TEST_ASSERT(evo_nuvio_addon_remove(0) == 0 && evo_nuvio_addon_count() == 0 && nv_saved, "removed from the profile");
    TEST_ASSERT(evo_nuvio_addon_remove(0) == -1, "nothing left to remove");

    remove(evo_data_path(evo_nuvio_store_file()));
    S = &g_addons;
    TEST_PASS();
}

static void st_net(void)
{
    static const char manifest_a1[] =
        "{\"id\":\"a1\",\"name\":\"Stub Addon\",\"types\":[\"movie\",\"series\"],\"idPrefixes\":[\"tt\"],"
        "\"resources\":[\"catalog\",\"meta\",{\"name\":\"stream\",\"types\":[\"movie\",\"series\"]},"
        "{\"name\":\"subtitles\",\"types\":[\"movie\"]}],"
        "\"catalogs\":[{\"type\":\"movie\",\"id\":\"top\",\"name\":\"Top\",\"extra\":[{\"name\":\"search\"},{\"name\":\"skip\"}]},"
        "{\"type\":\"series\",\"id\":\"shows\",\"extraSupported\":[\"search\"]},"
        "{\"type\":\"movie\",\"id\":\"genre\",\"extraRequired\":[\"genre\"]}]}";
    static char top[4096];
    size_t n = 0;

    n += (size_t)snprintf(top + n, sizeof top - n, "{\"metas\":[");
    for (int i = 0; i < 20; i++)
        n += (size_t)snprintf(top + n, sizeof top - n, "%s{\"id\":\"tt%d\",\"type\":\"movie\",\"name\":\"Film %d\"}",
                              i ? "," : "", 100 + i, i);
    snprintf(top + n, sizeof top - n, "]}");

    s_nroutes = 0;
    sroute("/a1/manifest.json", 200, manifest_a1);
    sroute("/a1/catalog/movie/top.json", 200, top);
    sroute("/a1/catalog/movie/top/*", 200, "{\"metas\":[{\"id\":\"tt9\",\"type\":\"movie\",\"name\":\"Heat\"}]}");
    sroute("/a1/catalog/series/shows/*", 200, "{\"metas\":[{\"id\":\"tt9\",\"type\":\"movie\",\"name\":\"Heat\"},{\"name\":\"no id\"}]}");
    sroute("/a1/meta/series/tt1.json", 200,
           "{\"meta\":{\"id\":\"tt1\",\"type\":\"series\",\"name\":\"Show\",\"imdbRating\":\"8.1\",\"releaseInfo\":\"2010-2014\","
           "\"runtime\":\"45 min\",\"genres\":[\"Drama\",\"Crime\"],\"director\":[\"D1\"],"
           "\"cast\":[\"Actor A\",{\"name\":\"Actor B\",\"character\":\"Role B\",\"photo\":\"https://ph/b.jpg\"},{\"name\":\"\"}],"
           "\"poster\":\"https://p\",\"videos\":[{\"id\":\"tt1:1:1\",\"season\":1,\"episode\":1,\"title\":\"Pilot\"},"
           "{\"id\":\"tt1:1:2\",\"season\":1,\"episode\":2,\"title\":\"Two\"}]}}");
    sroute("/a1/meta/movie/tt5.json", 200,
           "{\"meta\":{\"id\":\"tt5\",\"type\":\"movie\",\"name\":\"Heat\",\"imdbRating\":7.9,\"year\":\"1995\",\"genre\":[\"Action\"],"
           "\"links\":[{\"category\":\"Genres\",\"name\":\"x\"},{\"category\":\"Cast\",\"name\":\"Al\",\"role\":\"Vincent\"}]}}");
    sroute("/a1/meta/movie/tt404.json", 404, "{}");
    sroute("/a1/stream/movie/tt5.json", 200,
           "{\"streams\":["
           "{\"name\":\"Torrentio\\n4k\",\"title\":\"Movie.2160p.DV.HDR10.REMUX\\n60 GB\",\"url\":\"http://cdn/remux.mkv\","
           " \"behaviorHints\":{\"filename\":\"Movie.2160p.mkv\",\"proxyHeaders\":{\"request\":{\"User-Agent\":\"X\",\"Bad:Key\":\"v\",\"Referer\":\"http://r\"}}},"
           " \"subtitles\":[{\"url\":\"http://s/en.srt\",\"lang\":\"eng\"}]},"
           "{\"name\":\"[RD+] Addon\",\"title\":\"Movie 1080p WEB-DL x264 2.1 GB\",\"url\":\"https://cdn/web.mp4\"},"
           "{\"name\":\"CAM\",\"title\":\"Movie.2023.HDCAM\",\"url\":\"http://cdn/cam.mp4\"},"
           "{\"infoHash\":\"abc\"},{\"url\":\"magnet:?xt=urn\"},"
           "{\"title\":\"Live\\nchannel\",\"url\":\"http://cdn/live.m3u8\"}]}");
    sroute("/a1/stream/series/*", 200, "{\"streams\":[{\"infoHash\":\"abc\"},{\"infoHash\":\"def\"}]}");
    sroute("/a1/subtitles/movie/*", 200, "{\"subtitles\":[{\"url\":\"https://s/1.srt\",\"lang\":\"fre\"}]}");
    sroute("/cinemeta/manifest.json", 200,
           "{\"id\":\"com.linvo.cinemeta\",\"name\":\"Cinemeta\",\"types\":[\"movie\",\"series\"],\"idPrefixes\":[\"tt\"],"
           "\"resources\":[\"catalog\",\"meta\"],\"catalogs\":[{\"type\":\"movie\",\"id\":\"popular\"}]}");
    sroute("/cinemeta/catalog/*", 200, "{\"metas\":[]}");
    sroute("/opensubs/subtitles/*", 200, "{\"subtitles\":[{\"url\":\"https://o/1.srt\",\"lang\":\"eng\"}]}");

    s_port = stub_start(s_routes, s_nroutes);
    if (s_port <= 0) {
        s_port = 0;
        TEST_START("Stremio net: stub server");
        TEST_FAIL("could not start the stub server");
        return;
    }
    st_net_browse();
    st_net_series_and_search();
    st_net_resolve();
    st_net_account_shelves();
    st_net_nuvio();

    S = &g_addons;
    ad_set_source("");
    remove(evo_data_path(AD_CONF));
    evo_net_shutdown();
    stub_stop();
    s_port = 0;
}

/* rank_stream on one addon row: score, and the facts the picker shows. */
static int st_rank(const char *json, evo_stream_choice_t *c)
{
    memset(c, 0, sizeof *c);
    cJSON *s = cJSON_Parse(json);
    if (!s) return -99999;
    const int sc = rank_stream(s, c);
    cJSON_Delete(s);
    return sc;
}

static void st_rank_streams(void)
{
    evo_stream_choice_t c;
    TEST_START("Stremio: stream ranking and facts");
    const int best = st_rank("{\"name\":\"[RD+] Torrentio\\n4k\",\"title\":\"Movie.2160p.UHD.BluRay.REMUX.DV.HDR10."
                             "HEVC.TrueHD.Atmos\\n58.2 GB\"}", &c);
    TEST_ASSERT(c.height == 2160 && !strcmp(c.video_range, "Dolby Vision") && !strcmp(c.video_codec, "hevc") &&
                c.size_bytes > 58LL * 1073741824LL, "remux DV 4K facts");

    const int webdl = st_rank("{\"name\":\"\xE2\x8F\xB3 [download]\",\"title\":\"Movie 1080p WEB-DL HDR10+ x265 12 GB\"}", &c);
    TEST_ASSERT(c.height == 1080 && !strcmp(c.video_range, "HDR10+") && !strcmp(c.video_codec, "hevc"), "web-dl facts");
    TEST_ASSERT(best > webdl, "cached remux above uncached web-dl");

    const int br = st_rank("{\"title\":\"Movie 720p Blu-ray HDR h.264 DTS-HD 850 MB\"}", &c);
    TEST_ASSERT(c.height == 720 && !strcmp(c.video_range, "HDR10") && !strcmp(c.video_codec, "h264") &&
                c.size_bytes == 850LL * 1048576LL, "720p facts");

    const int cam = st_rank("{\"title\":\"Movie 480p HDCAM AV1 dovi\","
                            "\"behaviorHints\":{\"filename\":\"Movie.mkv\",\"videoSize\":2147483648}}", &c);
    TEST_ASSERT(c.height == 480 && !strcmp(c.video_range, "Dolby Vision") && !strcmp(c.video_codec, "av1") &&
                c.size_bytes == 2147483648LL && cam < 0, "cam ranks at the bottom");

    st_rank("{\"title\":\"Movie SD 3D HSBS HLG avc 1.5 TB\"}", &c);
    TEST_ASSERT(c.height == 480 && !strcmp(c.video_range, "HLG") && !strcmp(c.video_codec, "h264"), "hlg facts");

    const int bolt = st_rank("{\"title\":\"\xE2\x9A\xA1 movie uhd bdrip dolby vision remux 4.2 GiB\"}", &c);
    TEST_ASSERT(c.width == 3840 && !strcmp(c.video_range, "Dolby Vision") && bolt > br, "lightning bolt cached");

    TEST_ASSERT(st_rank("{\"title\":\"[cached] movie telesync\"}", &c) < 0, "telesync");
    TEST_ASSERT(st_rank("{\"title\":\"uncached movie TC\"}", &c) < 0 && st_rank("{\"title\":\"movie screener\"}", &c) < 0 &&
                st_rank("{\"title\":\"movie TS sbs\"}", &c) < 0, "tc, screener, ts");
    TEST_ASSERT(st_rank("{\"title\":\"instant movie\",\"behaviorHints\":{\"filename\":\"movie.ts\"}}", &c) > 0,
                ".ts extension is not telesync");
    st_rank("{\"title\":\"movie dolbyvision hdrip webdl x264 3 tb\"}", &c);
    TEST_ASSERT(!strcmp(c.video_range, "Dolby Vision") && !strcmp(c.video_codec, "h264") &&
                c.size_bytes > 0, "dv only, hdrip is not hdr");
    st_rank("{\"title\":\"movie hdr10plus h265\"}", &c);
    TEST_ASSERT(!strcmp(c.video_range, "HDR10+") && !strcmp(c.video_codec, "hevc"), "hdr10plus");
    st_rank("{\"title\":\"movie hdrx dts:x\"}", &c);
    TEST_ASSERT(c.video_range[0] == 0 && c.height == 0 && c.size_bytes == 0, "nothing known");
    TEST_PASS();
}

void test_cov_stremio(void)
{
    st_rank_streams();
    st_addresses();
    st_manifest();
    st_map_meta();
    st_library_rows();
    st_seasons_episodes();
    st_net();
}
