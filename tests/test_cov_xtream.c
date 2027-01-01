/*
 * tests/test_cov_xtream.c - the Xtream Codes provider's parsing: sign-in
 * replies, category / channel / movie / series lists, seasons and episodes,
 * account addresses and M3U exports, and the URL masking used in logs.
 *
 * Its helpers are static, so the source is included here (and is not in
 * run_tests.sh's SRCS on its own). The HTTP callbacks are called directly.
 * Nothing is sent: the success path that would load the guide runs with no
 * host set, so the guide download never starts.
 */

#include "../projects/evoplayer/addons/src/provider_xtream.c"

#include <stdio.h>
#include <string.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

static int auth_ok;
static char auth_msg[96];
static void auth_cb(int ok, const char *msg, void *ud)
{
    (void)ud;
    auth_ok = ok;
    snprintf(auth_msg, sizeof auth_msg, "%s", msg ? msg : "");
}

static int got_ok, got_count, got_more;
static evo_provider_item_t got[8];
static void items_cb(int ok, const evo_provider_item_t *items, int count, int has_more, void *ud)
{
    (void)ud;
    got_ok = ok;
    got_count = count;
    got_more = has_more;
    for (int i = 0; i < count && i < 8; ++i)
        got[i] = items[i];
}

static catalog_ctx_t *cat_ctx(const char *parent)
{
    catalog_ctx_t *c = (catalog_ctx_t *)calloc(1, sizeof *c);
    c->cb = items_cb;
    snprintf(c->parent_id, sizeof c->parent_id, "%s", parent);
    return c;
}

static void auth(const char *body, int ok, int status)
{
    auth_ctx_t *c = (auth_ctx_t *)calloc(1, sizeof *c);
    c->cb = auth_cb;
    auth_ok = -1;
    on_auth_resp(ok, status, body, body ? strlen(body) : 0, c);
}

static void xt_signin(void)
{
    TEST_START("Xtream: sign-in replies");
    memset(&g_cfg, 0, sizeof g_cfg);       /* no host: a good sign-in does not load the guide */
    auth("{\"user_info\":{\"auth\":1,\"status\":\"Active\",\"exp_date\":\"1999999999\"}}", 1, 200);
    TEST_ASSERT(auth_ok == 1 && g_cfg.is_connected && !strcmp(g_cfg.exp_date, "1999999999"), "active");
    auth("{\"user_info\":{\"auth\":\"1\"}}", 1, 200);
    TEST_ASSERT(auth_ok == 1, "string auth, no status");
    auth("{\"user_info\":{\"auth\":0}}", 1, 200);
    TEST_ASSERT(auth_ok == 0 && !strcmp(auth_msg, "Invalid username or password") && !g_cfg.is_connected, "refused");
    auth("{}", 1, 200);
    TEST_ASSERT(auth_ok == 0 && !strcmp(auth_msg, "Invalid username or password"), "no user_info");
    auth("{\"user_info\":{\"auth\":1,\"status\":\"Expired\"}}", 1, 200);
    TEST_ASSERT(auth_ok == 0 && !strcmp(auth_msg, "Account status: Expired"), "expired");
    auth("not json", 1, 200);
    TEST_ASSERT(auth_ok == 0 && !strcmp(auth_msg, "Invalid JSON from Xtream server"), "bad json");
    auth(NULL, 0, 0);
    TEST_ASSERT(auth_ok == 0 && !strcmp(auth_msg, "Connection to Xtream server failed"), "network");
    on_auth_resp(1, 200, "{}", 2, NULL);   /* no ctx: ignored */

    auth_ok = -1;
    TEST_ASSERT(xtream_connect_async(auth_cb, NULL) == -1 && auth_ok == 0 &&
                !strcmp(auth_msg, "Missing Xtream server credentials"), "no credentials");
    TEST_PASS();
}

static void xt_lists(void)
{
    TEST_START("Xtream: categories, channels, movies, series");
    const char *cats = "[{\"category_id\":\"5\",\"category_name\":\"News\"},{\"category_id\":7},{}]";
    on_categories_resp(1, 200, cats, strlen(cats), cat_ctx("live"));
    TEST_ASSERT(got_ok && got_count == 3, "categories");
    TEST_ASSERT(!strcmp(got[0].id, "live_cat:5") && !strcmp(got[0].title, "News") && got[0].is_folder, "live cat");
    TEST_ASSERT(!strcmp(got[1].id, "live_cat:7") && !strcmp(got[1].title, "Category"), "numeric id");
    on_categories_resp(1, 200, cats, strlen(cats), cat_ctx("vod"));
    TEST_ASSERT(!strcmp(got[0].id, "vod_cat:5"), "vod prefix");
    on_categories_resp(1, 200, cats, strlen(cats), cat_ctx("series"));
    TEST_ASSERT(!strcmp(got[0].id, "series_cat:5") && !strcmp(got[0].parent_id, "series"), "series prefix");
    on_categories_resp(1, 200, "[]", 2, cat_ctx("live"));
    TEST_ASSERT(got_ok && got_count == 0, "empty");
    on_categories_resp(1, 200, "{}", 2, cat_ctx("live"));
    TEST_ASSERT(!got_ok, "not an array");
    on_categories_resp(0, 500, NULL, 0, cat_ctx("live"));
    TEST_ASSERT(!got_ok, "http error");

    const char *live =
        "[{\"stream_id\":101,\"name\":\"BBC One\",\"stream_icon\":\"http://i/b.png\","
        "  \"now_title\":\"News\",\"next_title\":\"Weather\"},"
        " {\"stream_id\":\"102\",\"name\":\"ITV\",\"current_show\":\"Quiz\"},"
        " {\"stream_id\":103,\"epg_channel_id\":\"ch4.uk\"},"
        " {\"stream_id\":104,\"name\":\"Plain\"}]";
    on_live_streams_resp(1, 200, live, strlen(live), cat_ctx("live_cat:5"));
    TEST_ASSERT(got_ok && got_count == 4, "channels");
    TEST_ASSERT(!strcmp(got[0].id, "live_stream:101") && !strcmp(got[0].art_url, "http://i/b.png"), "channel id/art");
    TEST_ASSERT(!strcmp(got[0].subtitle, "News | Next: Weather") && got[0].is_live, "now/next");
    TEST_ASSERT(!strcmp(got[1].id, "live_stream:102") && !strcmp(got[1].subtitle, "Quiz"), "now only");
    TEST_ASSERT(!strcmp(got[2].title, "Channel") && !strcmp(got[2].subtitle, "No guide data"), "guide id, no data");
    TEST_ASSERT(!strcmp(got[3].subtitle, "Live Broadcast"), "no guide");
    on_live_streams_resp(1, 200, "x", 1, cat_ctx("live_cat:5"));
    TEST_ASSERT(!got_ok, "live bad json");
    on_live_streams_resp(1, 200, "[]", 2, cat_ctx("live_cat:5"));
    TEST_ASSERT(got_ok && got_count == 0, "live empty");
    on_live_streams_resp(0, 0, NULL, 0, cat_ctx("live_cat:5"));
    TEST_ASSERT(!got_ok, "live error");

    const char *vod =
        "[{\"stream_id\":9,\"name\":\"Film\",\"container_extension\":\"mkv\",\"rating\":\"7.5\",\"stream_icon\":\"http://i/f.jpg\"},"
        " {\"stream_id\":\"10\"}]";
    on_vod_streams_resp(1, 200, vod, strlen(vod), cat_ctx("vod_cat:1"));
    TEST_ASSERT(got_ok && got_count == 2, "movies");
    TEST_ASSERT(!strcmp(got[0].id, "vod_stream:9:mkv") && strstr(got[0].subtitle, "7.5") && got[0].detail == 1, "movie");
    TEST_ASSERT(!strcmp(got[1].id, "vod_stream:10:mp4") && !strcmp(got[1].title, "Movie"), "default ext/title");
    on_vod_streams_resp(1, 200, "{", 1, cat_ctx("vod_cat:1"));
    TEST_ASSERT(!got_ok, "vod bad json");
    on_vod_streams_resp(1, 200, "[]", 2, cat_ctx("vod_cat:1"));
    TEST_ASSERT(got_ok && got_count == 0, "vod empty");
    on_vod_streams_resp(0, 0, NULL, 0, cat_ctx("vod_cat:1"));
    TEST_ASSERT(!got_ok, "vod error");

    const char *series =
        "[{\"series_id\":3,\"name\":\"Show\",\"cover\":\"http://i/s.jpg\",\"plot\":\"About\",\"genre\":\"Drama\"},"
        " {\"series_id\":\"4\"}]";
    on_series_resp(1, 200, series, strlen(series), cat_ctx("series_cat:1"));
    TEST_ASSERT(got_ok && got_count == 2, "series");
    TEST_ASSERT(!strcmp(got[0].id, "series_show:3") && !strcmp(got[0].subtitle, "Drama") &&
                !strcmp(got[0].overview, "About") && got[0].detail == 2 && got[0].is_folder, "show");
    TEST_ASSERT(!strcmp(got[1].title, "Series"), "default title");
    on_series_resp(1, 200, "{", 1, cat_ctx("series_cat:1"));
    TEST_ASSERT(!got_ok, "series bad json");
    on_series_resp(1, 200, "[]", 2, cat_ctx("series_cat:1"));
    TEST_ASSERT(got_ok && got_count == 0, "series empty");
    on_series_resp(0, 0, NULL, 0, cat_ctx("series_cat:1"));
    TEST_ASSERT(!got_ok, "series error");
    TEST_PASS();
}

static void xt_series_info(void)
{
    TEST_START("Xtream: series info seasons and episodes");
    const char *info =
        "{\"seasons\":[{\"season_number\":1,\"name\":\"Season 1\",\"episode_count\":2},"
        "              {\"season_number\":\"2\",\"episode_count\":\"1\"}],"
        " \"episodes\":{\"1\":[{\"id\":\"501\",\"title\":\"Pilot\",\"episode_num\":1,\"container_extension\":\"mkv\","
        "                       \"info\":{\"plot\":\"Start\",\"duration_secs\":2700}},"
        "                      {\"id\":502,\"episode_num\":\"2\"}],"
        "               \"2\":[{\"id\":\"601\",\"title\":\"Return\"}]}}";
    on_series_info_resp(1, 200, info, strlen(info), cat_ctx("series_show:3"));
    TEST_ASSERT(got_ok && got_count == 2, "seasons");
    TEST_ASSERT(!strcmp(got[0].id, "series_season:3:1") && !strcmp(got[0].subtitle, "2 episodes"), "season 1");
    TEST_ASSERT(!strcmp(got[1].id, "series_season:3:2") && !strcmp(got[1].title, "Season") &&
                !strcmp(got[1].subtitle, "1 episode"), "season 2");

    on_series_info_resp(1, 200, info, strlen(info), cat_ctx("series_season:3:1"));
    TEST_ASSERT(got_ok && got_count == 2, "episodes");
    TEST_ASSERT(!strcmp(got[0].id, "series_ep:501:mkv") && !strcmp(got[0].title, "S01E01 - Pilot"), "episode 1");
    TEST_ASSERT(!strcmp(got[0].overview, "Start") && got[0].duration_sec == 2700, "info");
    TEST_ASSERT(!strcmp(got[1].id, "series_ep:502:mp4") && !strcmp(got[1].title, "S01E02 - Episode"), "episode 2");
    on_series_info_resp(1, 200, info, strlen(info), cat_ctx("series_season:3:2"));
    TEST_ASSERT(got_count == 1 && !strcmp(got[0].title, "S02E01 - Return"), "season 2 episodes");
    on_series_info_resp(1, 200, info, strlen(info), cat_ctx("series_season:3:9"));
    TEST_ASSERT(got_ok && got_count == 2, "unknown season: first list");

    /* A single season at the show level lists its episodes directly. */
    const char *one = "{\"seasons\":[{\"season_number\":1}],\"episodes\":{\"1\":[{\"id\":7}]}}";
    on_series_info_resp(1, 200, one, strlen(one), cat_ctx("series_show:4"));
    TEST_ASSERT(got_ok && got_count == 1 && !strcmp(got[0].id, "series_ep:7:mp4"), "one season");
    /* #317: null numbers (some panels send them) fall back, no atoi(NULL). */
    const char *nulls =
        "{\"seasons\":[{\"season_number\":null,\"name\":\"A\",\"episode_count\":null},"
        "              {\"season_number\":2,\"episode_count\":null}],"
        " \"episodes\":{\"1\":[{\"id\":81,\"episode_num\":null},{\"id\":82,\"episode_num\":null}],"
        "               \"2\":[{\"id\":83}]}}";
    on_series_info_resp(1, 200, nulls, strlen(nulls), cat_ctx("series_show:5"));
    TEST_ASSERT(got_ok && got_count == 2, "null: seasons");
    TEST_ASSERT(!strcmp(got[0].id, "series_season:5:1") && !got[0].subtitle[0], "null: season 1 by position");
    TEST_ASSERT(!strcmp(got[1].id, "series_season:5:2"), "null: season 2");
    on_series_info_resp(1, 200, nulls, strlen(nulls), cat_ctx("series_season:5:1"));
    TEST_ASSERT(got_ok && got_count == 2 && !strcmp(got[0].title, "S01E01 - Episode") &&
                !strcmp(got[1].title, "S01E02 - Episode"), "null: episodes by position");

    on_series_info_resp(1, 200, "{}", 2, cat_ctx("series_show:4"));
    TEST_ASSERT(got_ok && got_count == 0, "no episodes");
    on_series_info_resp(1, 200, "x", 1, cat_ctx("series_show:4"));
    TEST_ASSERT(!got_ok, "bad json");
    on_series_info_resp(0, 0, NULL, 0, cat_ctx("series_show:4"));
    TEST_ASSERT(!got_ok, "error");
    TEST_PASS();
}

/* #386: a list longer than a page comes in pages, not cut at the first one. */
static void xt_paging(void)
{
    TEST_START("Xtream: lists past 512 entries page on (#386)");
    const int total = 1500;
    size_t cap = (size_t)total * 48 + 16, n = 0;
    char *live = (char *)malloc(cap);
    TEST_ASSERT(live != NULL, "alloc");
    n += (size_t)snprintf(live + n, cap - n, "[");
    for (int i = 1; i <= total; ++i)
        n += (size_t)snprintf(live + n, cap - n, "%s{\"stream_id\":%d,\"name\":\"Ch %d\"}",
                              i > 1 ? "," : "", i, i);
    snprintf(live + n, cap - n, "]");

    catalog_ctx_t *c = cat_ctx("live_cat:1");
    on_live_streams_resp(1, 200, live, strlen(live), c);
    TEST_ASSERT(got_ok && got_count == EVO_PROVIDER_PAGE_MAX && got_more, "page 0: full, more");
    TEST_ASSERT(!strcmp(got[0].id, "live_stream:1"), "page 0 starts at the first");
    c = cat_ctx("live_cat:1"); c->page = 1;
    on_live_streams_resp(1, 200, live, strlen(live), c);
    TEST_ASSERT(got_ok && got_count == EVO_PROVIDER_PAGE_MAX && got_more, "page 1: full, more");
    TEST_ASSERT(!strcmp(got[0].id, "live_stream:513"), "page 1 starts at 513");
    c = cat_ctx("live_cat:1"); c->page = 2;
    on_live_streams_resp(1, 200, live, strlen(live), c);
    TEST_ASSERT(got_ok && got_count == total - 2 * EVO_PROVIDER_PAGE_MAX && !got_more, "page 2: the rest, no more");
    c = cat_ctx("live_cat:1"); c->page = 3;
    on_live_streams_resp(1, 200, live, strlen(live), c);
    TEST_ASSERT(got_ok && got_count == 0 && !got_more, "page 3: past the end");

    c = cat_ctx("vod"); c->page = 0;
    { const char *one = "[{\"category_id\":1}]"; on_categories_resp(1, 200, one, strlen(one), c); }
    TEST_ASSERT(got_ok && got_count == 1 && !got_more, "short list: no more");
    free(live);
    TEST_PASS();
}

/* #393: "seasons": [] with every season in "episodes". */
static void xt_keyed_seasons(void)
{
    TEST_START("Xtream: seasons from the episode keys (#393)");
    const char *info =
        "{\"seasons\":[],\"episodes\":{\"1\":[{\"id\":1},{\"id\":2}],\"2\":[{\"id\":3}],\"3\":[{\"id\":4}]}}";
    on_series_info_resp(1, 200, info, strlen(info), cat_ctx("series_show:6"));
    TEST_ASSERT(got_ok && got_count == 3, "three season folders");
    TEST_ASSERT(!strcmp(got[0].id, "series_season:6:1") && !strcmp(got[0].title, "Season 1") &&
                !strcmp(got[0].subtitle, "2 episodes") && got[0].is_folder, "season 1");
    TEST_ASSERT(!strcmp(got[2].id, "series_season:6:3") && !strcmp(got[2].subtitle, "1 episode"), "season 3");
    on_series_info_resp(1, 200, info, strlen(info), cat_ctx("series_season:6:2"));
    TEST_ASSERT(got_ok && got_count == 1 && !strcmp(got[0].id, "series_ep:3:mp4") &&
                !strcmp(got[0].title, "S02E01 - Episode"), "season 2 reachable");
    /* A short list (one entry, three keys) also goes by the keys. */
    const char *short_list =
        "{\"seasons\":[{\"season_number\":1}],\"episodes\":{\"1\":[{\"id\":1}],\"2\":[{\"id\":3}]}}";
    on_series_info_resp(1, 200, short_list, strlen(short_list), cat_ctx("series_show:7"));
    TEST_ASSERT(got_ok && got_count == 2 && !strcmp(got[1].id, "series_season:7:2"), "short seasons list");
    TEST_PASS();
}

static const char *acct_link(const char *line)
{
    static char out[512];
    if (xtream_link_account(line, out, sizeof out) != 0) return "<none>";
    return out;
}

static void xt_accounts(void)
{
    TEST_START("Xtream: account links, set_source, masking");
    TEST_ASSERT(!strcmp(acct_link("http://h.tv:8080/live/bob/pw/123.ts"),
                        "http://h.tv:8080/get.php?username=bob&password=pw"), "live link");
    TEST_ASSERT(!strcmp(acct_link("https://h.tv/movie/bob/pw/9.mkv?x=1"),
                        "https://h.tv/get.php?username=bob&password=pw"), "movie link");
    TEST_ASSERT(!strcmp(acct_link("http://h.tv/bob/pw/123"),
                        "http://h.tv/get.php?username=bob&password=pw"), "short form");
    TEST_ASSERT(!strcmp(acct_link("http://h.tv:1/get.php?username=u&password=p&type=m3u"),
                        "http://h.tv:1/get.php?username=u&password=p"), "get.php");
    TEST_ASSERT(!strcmp(acct_link("http://h.tv/a/b/name.ts"), "<none>"), "not numeric");
    TEST_ASSERT(!strcmp(acct_link("http://h.tv/file.m3u8"), "<none>"), "plain link");
    TEST_ASSERT(!strcmp(acct_link("ftp://h.tv/live/a/b/1"), "<none>"), "scheme");
    TEST_ASSERT(!strcmp(acct_link("http://h.tv"), "<none>"), "no path");

    /* An M3U export: the account behind most links wins. */
    const char *m3u_path = "/tmp/evo_cov_xtream.m3u";
    FILE *f = fopen(m3u_path, "w");
    TEST_ASSERT(f != NULL, "write m3u");
    fprintf(f, "#EXTM3U\n#EXTINF:-1,One\nhttp://p.tv:80/live/me/secret/1.ts\n"
               "#EXTINF:-1,Two\nhttp://p.tv:80/live/me/secret/2.ts\n"
               "#EXTINF:-1,Stray\nhttp://other/x/y/3\n");
    fclose(f);
    TEST_ASSERT(xtream_provider_set_source(m3u_path) == 0, "set from m3u");
    TEST_ASSERT(!strcmp(g_cfg.host, "p.tv") && g_cfg.port == 80 && !strcmp(g_cfg.username, "me") &&
                !strcmp(g_cfg.password, "secret"), "account from m3u");

    f = fopen(m3u_path, "w");
    fprintf(f, "#EXTM3U\nhttp://a/x.m3u8\nhttp://b/y.m3u8\nhttp://p.tv/live/me/s/1.ts\n");
    fclose(f);
    TEST_ASSERT(xtream_provider_set_source(m3u_path) == -1, "public playlist refused");
    TEST_ASSERT(xtream_provider_set_source("/tmp/evo_cov_missing.m3u") == -1, "missing file");

    TEST_ASSERT(xtream_provider_set_source("https://u:p@h.tv:8443/") == 0, "user:pass@host");
    TEST_ASSERT(!strcmp(g_cfg.host, "h.tv") && g_cfg.port == 8443 && g_cfg.use_https &&
                !strcmp(g_cfg.username, "u") && !strcmp(g_cfg.password, "p"), "parsed");
    TEST_ASSERT(xtream_provider_is_configured(), "configured");
    TEST_ASSERT(!strcmp(xtream_provider_get_source(),
                        "https://h.tv:8443/get.php?username=u&password=p"), "source with port");

    TEST_ASSERT(xtream_provider_set_source("http://h.tv/get.php?username=a&password=b") == 0, "get.php");
    TEST_ASSERT(g_cfg.port == 80 && !strcmp(g_cfg.username, "a") && !g_cfg.use_https, "get.php parsed");
    TEST_ASSERT(!strcmp(xtream_provider_get_source(), "http://h.tv/get.php?username=a&password=b"), "source");

    TEST_ASSERT(xtream_provider_set_source("box.lan:25461:user:pass") == 0, "colon form");
    TEST_ASSERT(!strcmp(g_cfg.host, "box.lan") && g_cfg.port == 25461 && !strcmp(g_cfg.username, "user") &&
                !strcmp(g_cfg.password, "pass"), "colon parsed");

    char buf[600], label[96];
    guide_url(buf, sizeof buf, label, sizeof label);
    TEST_ASSERT(!strcmp(buf, "http://box.lan:25461/xmltv.php?username=user&password=pass") &&
                !strcmp(label, "the panel (box.lan)"), "panel guide");
    snprintf(g_cfg.xmltv_url, sizeof g_cfg.xmltv_url, "https://epg.example/guide.xml?k=1");
    guide_url(buf, sizeof buf, label, sizeof label);
    TEST_ASSERT(!strcmp(label, "epg.example"), "own guide label");
    g_cfg.xmltv_url[0] = 0;

    build_api_url(buf, sizeof buf, "action=get_live_streams");
    TEST_ASSERT(!strcmp(buf, "http://box.lan:25461/player_api.php?username=user&password=pass&action=get_live_streams"), "api url");
    g_cfg.port = 80;
    build_api_url(buf, sizeof buf, NULL);
    TEST_ASSERT(!strcmp(buf, "http://box.lan/player_api.php?username=user&password=pass"), "api url default port");

    char masked[600];
    mask_url("http://h/player_api.php?username=bob&password=pw&action=x", masked, sizeof masked);
    TEST_ASSERT(!strcmp(masked, "http://h/player_api.php?username=***&password=***&action=x"), "mask query");
    mask_url("http://h:80/live/bob/pw/1.ts", masked, sizeof masked);
    TEST_ASSERT(!strcmp(masked, "http://h:80/live/***/***/1.ts"), "mask path");

    xtream_set_stream_format("ts");
    TEST_ASSERT(!strcmp(g_cfg.stream_format, "ts"), "format ts");
    xtream_set_stream_format("avi");
    TEST_ASSERT(!strcmp(g_cfg.stream_format, "ts"), "bad format ignored");
    char t[16] = "  x \r\n";
    trim(t);
    TEST_ASSERT(!strcmp(t, "x"), "trim");

    TEST_ASSERT(xtream_provider_set_source("nohost") == -1, "no colon, no host");
    xtream_provider_sign_out();
    TEST_ASSERT(!g_cfg.host[0] && !xtream_provider_is_configured(), "signed out");
    TEST_ASSERT(!strcmp(xtream_provider_get_source(), ""), "empty source");
    TEST_PASS();
}

/* ---- network paths through the local stub -------------------------------- */
/*
 * The panel's API is one path, /player_api.php, with the action in the query,
 * and the stub matches on the path alone. So the API route's body is swapped
 * before each request (the stub reads it when it answers).
 */

#include "test_http_stub.h"
#include "evo_net.h"
#include "evo_data_path.h"
#include <unistd.h>

static char xn_api[8192], xn_guide[1024], xn_404[128];
static stub_route xn_routes[3];
static int xn_port;

static void xn_api_body(int status, const char *json)
{
    snprintf(xn_api, sizeof xn_api,
             "HTTP/1.1 %d X\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n\r\n%s",
             status, strlen(json), json);
}

static int xn_done, xn_ok, xn_count, xn_more;
static evo_provider_item_t xn_items[8];
static evo_provider_row_t xn_rows[16];
static evo_stream_choice_t xn_ch[2];
static char xn_msg[96];

static void xn_reset(void) { xn_done = xn_ok = xn_count = xn_more = 0; xn_msg[0] = 0; }

static void xn_items_cb(int ok, const evo_provider_item_t *items, int count, int has_more, void *ud)
{
    (void)ud;
    xn_done++; xn_ok = ok; xn_count = count; xn_more = has_more;
    for (int i = 0; items && i < count && i < 8; ++i) xn_items[i] = items[i];
}

static void xn_rows_cb(int ok, const evo_provider_row_t *rows, int n, void *ud)
{
    (void)ud;
    xn_done++; xn_ok = ok; xn_count = n;
    for (int i = 0; rows && i < n && i < 16; ++i) xn_rows[i] = rows[i];
}

static void xn_resolve_cb(int ok, const evo_stream_choice_t *ch, int count, void *ud)
{
    (void)ud;
    xn_done++; xn_ok = ok; xn_count = count;
    for (int i = 0; ch && i < count && i < 2; ++i) xn_ch[i] = ch[i];
}

static void xn_auth_cb(int ok, const char *msg, void *ud)
{
    (void)ud;
    xn_done++; xn_ok = ok;
    snprintf(xn_msg, sizeof xn_msg, "%s", msg ? msg : "");
}

static int xn_pump(int want)
{
    for (int t = 0; t < 600 && xn_done < want; t++) {
        evo_net_poll();
        if (xn_done < want) usleep(5 * 1000);
    }
    return xn_done >= want;
}

static void xn_pump_guide(void)
{
    for (int t = 0; t < 600 && xtream_epg_state() == XT_EPG_LOADING; t++) {
        evo_net_poll();
        usleep(5 * 1000);
    }
}

static int xn_last_has(const char *needle)
{
    static char req[8192];
    stub_last_request(req, sizeof req);
    return strstr(req, needle) != NULL;
}

static void xn_signin(void)
{
    char src[96];
    TEST_START("Xtream net: sign-in, config file, guide");
    snprintf(src, sizeof src, "127.0.0.1:%d:me:pw", xn_port);
    TEST_ASSERT(xtream_provider_set_source(src) == 0 && g_cfg.port == xn_port, "server set");

    xn_api_body(200, "{\"user_info\":{\"auth\":1,\"status\":\"Active\",\"exp_date\":\"1700000000\"}}");
    xn_reset();
    TEST_ASSERT(xtream_provider_auth((evo_provider_auth_cb)xn_auth_cb, NULL) == 0, "auth queued");
    TEST_ASSERT(xn_pump(1) && xn_ok == 1 && !strcmp(xn_msg, "Account active"), "active");
    TEST_ASSERT(xn_last_has("GET /player_api.php?username=me&password=pw "), "sign-in url");
    xn_pump_guide();
    TEST_ASSERT(xtream_epg_state() == XT_EPG_FAILED && xn_last_has("GET /xmltv.php?username=me&password=pw "),
                "panel guide asked for (the stub has none)");

    /* The sign-in saved the account; init reads it back. */
    char host[64];
    snprintf(host, sizeof host, "%s", g_cfg.host);
    memset(&g_cfg, 0, sizeof g_cfg);
    TEST_ASSERT(xtream_provider_init() == 0, "init");
    TEST_ASSERT(!strcmp(g_cfg.host, host) && g_cfg.port == xn_port && !strcmp(g_cfg.username, "me") &&
                !strcmp(g_cfg.password, "pw") && !strcmp(g_cfg.exp_date, "1700000000") &&
                !strcmp(g_cfg.status, "Active") && !strcmp(g_cfg.stream_format, "m3u8"), "config round trip");
    TEST_ASSERT(xtream_get_config() == &g_cfg && xtream_provider_ui_bundle_url() == NULL, "accessors");

    /* An own guide address replaces the panel's, and is saved. */
    char guide[96];
    snprintf(guide, sizeof guide, "http://127.0.0.1:%d/guide.xml", xn_port);
    xtream_set_xmltv(guide);
    xn_pump_guide();
    TEST_ASSERT(!strcmp(xtream_get_xmltv(), guide), "guide address");
    TEST_ASSERT(xtream_epg_state() == XT_EPG_OK || xtream_epg_state() == XT_EPG_EMPTY, "own guide loaded");
    TEST_ASSERT(xn_last_has("GET /guide.xml "), "own guide asked for");
    memset(&g_cfg, 0, sizeof g_cfg);
    xtream_init();
    TEST_ASSERT(!strcmp(g_cfg.xmltv_url, guide), "guide address saved");

    xn_api_body(401, "{}");
    xn_reset();
    TEST_ASSERT(xtream_connect_async(xn_auth_cb, NULL) == 0 && xn_pump(1) && xn_ok == 0 &&
                !strcmp(xn_msg, "Connection to Xtream server failed"), "401");
    TEST_PASS();
}

static void xn_catalog(void)
{
    TEST_START("Xtream net: catalog levels and their API actions");
    xn_reset();
    TEST_ASSERT(xtream_list_catalog(NULL, 0, xn_items_cb, NULL) == 0 && xn_done && xn_count == 3, "root");
    TEST_ASSERT(!strcmp(xn_items[0].id, "live") && !strcmp(xn_items[1].id, "vod") && !strcmp(xn_items[2].id, "series"), "root ids");

    static const struct { const char *parent, *action, *body, *first_id; int count; } lv[] = {
        { "live", "action=get_live_categories", "[{\"category_id\":\"1\",\"category_name\":\"News\"}]", "live_cat:1", 1 },
        { "live_cat:1", "action=get_live_streams&category_id=1", "[{\"stream_id\":11,\"name\":\"N24\"}]", "live_stream:11", 1 },
        { "vod", "action=get_vod_categories", "[{\"category_id\":\"2\",\"category_name\":\"Films\"}]", "vod_cat:2", 1 },
        { "vod_cat:2", "action=get_vod_streams&category_id=2",
          "[{\"stream_id\":21,\"name\":\"Heat\",\"container_extension\":\"mkv\"}]", "vod_stream:21:mkv", 1 },
        { "series", "action=get_series_categories", "[{\"category_id\":\"3\",\"category_name\":\"Drama\"}]", "series_cat:3", 1 },
        { "series_cat:3", "action=get_series&category_id=3", "[{\"series_id\":31,\"name\":\"Show\"}]", "series_show:31", 1 },
        { "series_show:31", "action=get_series_info&series_id=31",
          "{\"seasons\":[{\"season_number\":1},{\"season_number\":2}],\"episodes\":{\"1\":[{\"id\":41}],\"2\":[{\"id\":42}]}}",
          "series_season:31:1", 2 },
        { "series_season:31:2", "action=get_series_info&series_id=31",
          "{\"seasons\":[{\"season_number\":1},{\"season_number\":2}],\"episodes\":{\"1\":[{\"id\":41}],\"2\":[{\"id\":42}]}}",
          "series_ep:42:mp4", 1 },
        { "series_season:31", "action=get_series_info&series_id=31",
          "{\"episodes\":{\"1\":[{\"id\":43}]}}", "series_ep:43:mp4", 1 },
    };
    for (size_t i = 0; i < sizeof lv / sizeof lv[0]; ++i) {
        char want[160];
        xn_api_body(200, lv[i].body);
        xn_reset();
        TEST_ASSERT(xtream_list_catalog(lv[i].parent, 0, xn_items_cb, NULL) == 0, lv[i].parent);
        TEST_ASSERT(xn_pump(1) && xn_ok && xn_count == lv[i].count, lv[i].parent);
        TEST_ASSERT(!strcmp(xn_items[0].id, lv[i].first_id), lv[i].first_id);
        snprintf(want, sizeof want, "password=pw&%s ", lv[i].action);
        TEST_ASSERT(xn_last_has(want), lv[i].action);
    }

    xn_reset();
    TEST_ASSERT(xtream_list_catalog("weird", 0, xn_items_cb, NULL) == -1 && xn_done && !xn_ok, "unknown parent");
    TEST_PASS();
}

static void xn_resolve(void)
{
    TEST_START("Xtream net: stream URLs for live, movies, episodes");
    char want[192];
    xtream_set_stream_format("m3u8");
    xn_reset();
    TEST_ASSERT(xtream_resolve("live_stream:11", xn_resolve_cb, NULL) == 0 && xn_ok && xn_count == 2, "live");
    snprintf(want, sizeof want, "http://127.0.0.1:%d/live/me/pw/11.m3u8", xn_port);
    TEST_ASSERT(!strcmp(xn_ch[0].url, want) && xn_ch[0].is_live && !strcmp(xn_ch[1].container, "ts"), "HLS first");
    xtream_set_stream_format("ts");
    xn_reset();
    xtream_resolve("live_stream:11", xn_resolve_cb, NULL);
    TEST_ASSERT(!strcmp(xn_ch[0].container, "ts") && !strcmp(xn_ch[0].label, "MPEG-TS (Raw Stream)"), "TS first");

    xn_reset();
    TEST_ASSERT(xtream_resolve("vod_stream:21:mkv", xn_resolve_cb, NULL) == 0 && xn_count == 1, "movie");
    snprintf(want, sizeof want, "http://127.0.0.1:%d/movie/me/pw/21.mkv", xn_port);
    TEST_ASSERT(!strcmp(xn_ch[0].url, want) && !xn_ch[0].is_live, "movie url");
    xtream_resolve("vod_stream:22", xn_resolve_cb, NULL);
    TEST_ASSERT(strstr(xn_ch[0].url, "/movie/me/pw/22.mp4") != NULL, "movie default ext");
    xtream_resolve("series_ep:42:avi", xn_resolve_cb, NULL);
    TEST_ASSERT(strstr(xn_ch[0].url, "/series/me/pw/42.avi") && !strcmp(xn_ch[0].label, "Direct (Series)"), "episode");
    xtream_resolve("series_ep:43", xn_resolve_cb, NULL);
    TEST_ASSERT(strstr(xn_ch[0].url, "/series/me/pw/43.mp4") != NULL, "episode default ext");
    TEST_ASSERT(xtream_resolve("other:1", xn_resolve_cb, NULL) == -1 && xtream_resolve(NULL, xn_resolve_cb, NULL) == -1, "unknown");

    /* Default port and https leave the port out. */
    int port = g_cfg.port;
    g_cfg.port = 443; g_cfg.use_https = true;
    xtream_resolve("vod_stream:21:mkv", xn_resolve_cb, NULL);
    TEST_ASSERT(!strcmp(xn_ch[0].url, "https://127.0.0.1/movie/me/pw/21.mkv"), "https default port");
    g_cfg.port = port; g_cfg.use_https = false;
    TEST_PASS();
}

static void xn_search(void)
{
    TEST_START("Xtream net: search index from the three lists");
    /* One body serves all three lists: each list reads its own id key. */
    xn_api_body(200,
        "[{\"stream_id\":1,\"name\":\"News 24\",\"stream_icon\":\"http://i/n.png\"},"
        " {\"series_id\":5,\"name\":\"News Show\",\"cover\":\"http://i/c.jpg\"},"
        " {\"stream_id\":2,\"name\":\"Film\",\"container_extension\":\"mkv\"}]");
    xn_reset();
    TEST_ASSERT(xtream_search("old query", 0, xn_items_cb, NULL) == 0, "first query waits");
    TEST_ASSERT(xtream_search("NEWS", 0, xn_items_cb, NULL) == 0, "newer query");
    TEST_ASSERT(xn_done == 1 && xn_ok == 1 && xn_count == 0, "older query answered empty");
    TEST_ASSERT(xn_pump(2) && xn_ok && xn_count == 3, "three hits");
    TEST_ASSERT(!strcmp(xn_items[0].id, "live_stream:1") && xn_items[0].is_live &&
                !strcmp(xn_items[0].art_url, "http://i/n.png"), "live hit first");
    TEST_ASSERT(!strcmp(xn_items[1].id, "vod_stream:1:mp4") && !strcmp(xn_items[1].subtitle, "Movie"), "movie hit");
    TEST_ASSERT(!strcmp(xn_items[2].id, "series_show:5") && xn_items[2].is_folder &&
                !strcmp(xn_items[2].art_url, "http://i/c.jpg"), "series hit");
    TEST_ASSERT(xn_last_has("action=get_series "), "series list last");

    /* Ready: answered from memory, no request. */
    int before = stub_requests();
    xn_reset();
    TEST_ASSERT(xtream_search("film", 0, xn_items_cb, NULL) == 0 && xn_done && xn_count == 2 &&
                !strcmp(xn_items[1].id, "vod_stream:2:mkv"), "from the index");
    xtream_search("film", 1, xn_items_cb, NULL);
    TEST_ASSERT(xn_count == 0 && xn_more == 0, "page 2 empty");
    TEST_ASSERT(stub_requests() == before, "no request");

    xn_reset();
    TEST_ASSERT(xtream_search("", 0, xn_items_cb, NULL) == -1 && xn_done && !xn_ok, "empty query");

    /* A new account drops the index; failing lists answer the search with ok=0. */
    xtream_set_server(NULL, 0, NULL, NULL, false);
    xn_api_body(500, "{}");
    xn_reset();
    TEST_ASSERT(xtream_search("news", 0, xn_items_cb, NULL) == 0 && xn_pump(1) && !xn_ok, "all lists failed");
    xn_api_body(200, "{\"not\":\"a list\"}");
    xtream_provider_shutdown();
    xn_reset();
    TEST_ASSERT(xtream_search("news", 0, xn_items_cb, NULL) == 0 && xn_pump(1) && !xn_ok, "lists unreadable");
    TEST_PASS();
}

static void xn_panel(void)
{
    TEST_START("Xtream net: details panel for movies and series");
    xn_api_body(200,
        "{\"info\":{\"rating\":\"0\",\"rating_5based\":4.2,\"genre\":\"Crime\",\"director\":\"M. Mann\","
        "\"cast\":\" Al Pacino, Robert De Niro ,, Val Kilmer\"}}");
    xn_reset();
    TEST_ASSERT(xtream_panel("vod_stream:21:mkv", "details", xn_rows_cb, NULL) == 0 && xn_pump(1), "movie panel");
    TEST_ASSERT(xn_ok && xn_count == 6, "rows");
    TEST_ASSERT(!strcmp(xn_rows[0].title, "Rating") && !strcmp(xn_rows[0].detail, "8.4/10"), "5-based rating doubled");
    TEST_ASSERT(!strcmp(xn_rows[1].detail, "Crime") && !strcmp(xn_rows[2].detail, "M. Mann"), "genre, director");
    TEST_ASSERT(!strcmp(xn_rows[3].title, "Al Pacino") && !strcmp(xn_rows[4].title, "Robert De Niro") &&
                !strcmp(xn_rows[5].title, "Val Kilmer") && !strcmp(xn_rows[5].group, "cast"), "cast split and trimmed");
    TEST_ASSERT(xn_last_has("action=get_vod_info&vod_id=21 "), "vod info request");

    xn_api_body(200, "{\"rating\":7,\"actors\":\"Solo\"}");
    xn_reset();
    TEST_ASSERT(xtream_panel("series_season:31:2", "details", xn_rows_cb, NULL) == 0 && xn_pump(1), "series panel");
    TEST_ASSERT(xn_count == 2 && !strcmp(xn_rows[0].detail, "7.0/10") && !strcmp(xn_rows[1].title, "Solo"), "top-level info");
    TEST_ASSERT(xn_last_has("action=get_series_info&series_id=31 "), "series info request");

    static const char *const ids[] = { "vod:21", "series_show:31", "series:31:x" };
    for (int i = 0; i < 3; ++i) {
        xn_reset();
        TEST_ASSERT(xtream_panel(ids[i], "details", xn_rows_cb, NULL) == 0 && xn_pump(1) && xn_ok, ids[i]);
    }

    xn_api_body(200, "{}");
    xn_reset();
    TEST_ASSERT(xtream_panel("vod:21", "details", xn_rows_cb, NULL) == 0 && xn_pump(1) && !xn_ok && xn_count == 0, "no rows");
    xn_api_body(200, "nope");
    xn_reset();
    TEST_ASSERT(xtream_panel("vod:21", "details", xn_rows_cb, NULL) == 0 && xn_pump(1) && !xn_ok, "bad json");
    xn_api_body(404, "{}");
    xn_reset();
    TEST_ASSERT(xtream_panel("vod:21", "details", xn_rows_cb, NULL) == 0 && xn_pump(1) && !xn_ok, "http error");

    TEST_ASSERT(xtream_panel("live_stream:1", "details", xn_rows_cb, NULL) == -1, "live has no panel");
    TEST_ASSERT(xtream_panel("vod:21", "cast", xn_rows_cb, NULL) == -1, "only details");
    TEST_ASSERT(xtream_panel("vod:", "details", xn_rows_cb, NULL) == -1, "empty id");
    TEST_PASS();
}

static void xt_net(void)
{
    snprintf(xn_guide, sizeof xn_guide,
             "HTTP/1.1 200 OK\r\nContent-Type: text/xml\r\nContent-Length: %zu\r\n\r\n%s",
             strlen("<tv><channel id=\"n24\"/></tv>"), "<tv><channel id=\"n24\"/></tv>");
    snprintf(xn_404, sizeof xn_404, "HTTP/1.1 404 X\r\nContent-Length: 0\r\n\r\n");
    xn_api_body(200, "{}");
    xn_routes[0] = (stub_route){ "GET", "/player_api.php", xn_api, 0, 0 };
    xn_routes[1] = (stub_route){ "GET", "/guide.xml", xn_guide, 0, 0 };
    xn_routes[2] = (stub_route){ NULL, "/*", xn_404, 0, 0 };
    xn_port = stub_start(xn_routes, 3);
    if (xn_port <= 0) {
        TEST_START("Xtream net: stub server");
        TEST_FAIL("could not start the stub server");
        return;
    }
    xn_signin();
    xn_catalog();
    xn_resolve();
    xn_search();
    xn_panel();

    xtream_provider_sign_out();
    xtream_epg_load(NULL, NULL);
    remove(evo_data_path(XTREAM_CONF));
    evo_net_shutdown();
    stub_stop();
    xn_port = 0;
}

/* The details reply parser, called directly with each shape panels send. */
static void xt_details_call(int ok, int status, const char *body)
{
    xtream_panel_ctx_t *ctx = (xtream_panel_ctx_t *)calloc(1, sizeof *ctx);
    ctx->cb = xn_rows_cb;
    xn_done = xn_ok = xn_count = 0;
    memset(xn_rows, 0, sizeof xn_rows);
    on_xtream_details_resp(ok, status, body, body ? strlen(body) : 0, ctx);
}

static void xt_details_parse(void)
{
    TEST_START("Xtream: details reply shapes");
    on_xtream_details_resp(1, 200, "{}", 2, NULL);   /* no context: nothing to do */

    xt_details_call(1, 200, "{\"info\":{\"rating\":\"7.5\",\"genre\":\"Drama\",\"director\":\"Ann Lee\","
                            "\"cast\":\"\",\"actors\":\" A One ,, B Two\\t,\\n , C Three \"}}");
    TEST_ASSERT(xn_done == 1 && xn_ok && xn_count == 6, "rating, genre, director, three actors");
    TEST_ASSERT(!strcmp(xn_rows[0].title, "Rating") && !strcmp(xn_rows[0].detail, "7.5/10"), "string rating");
    TEST_ASSERT(!strcmp(xn_rows[3].title, "A One") && !strcmp(xn_rows[4].title, "B Two") &&
                !strcmp(xn_rows[5].title, "C Three") && !strcmp(xn_rows[5].group, "cast"), "actors trimmed");

    /* No "info": the root is the info. 5-based ratings, as a number and as text. */
    xt_details_call(1, 200, "{\"rating\":0,\"rating_5based\":4}");
    TEST_ASSERT(xn_ok && xn_count == 1 && !strcmp(xn_rows[0].detail, "8.0/10"), "5-based number");
    xt_details_call(1, 200, "{\"rating\":\"\",\"rating_5based\":\"3.5\"}");
    TEST_ASSERT(xn_ok && !strcmp(xn_rows[0].detail, "7.0/10"), "5-based text");
    xt_details_call(1, 200, "{\"rating_5based\":\"0\",\"genre\":\"\",\"director\":7}");
    TEST_ASSERT(xn_done == 1 && !xn_ok && xn_count == 0, "nothing usable");

    /* Twelve cast at most; a long name is cut to fit. */
    char body[1400] = "{\"cast\":\"";
    for (int i = 0; i < 14; ++i) {
        size_t l = strlen(body);
        snprintf(body + l, sizeof body - l, "%sActor %d", i ? ", " : "", i);
    }
    size_t l = strlen(body);
    snprintf(body + l, sizeof body - l, "\"}");
    xt_details_call(1, 200, body);
    TEST_ASSERT(xn_count == 12 && !strcmp(xn_rows[11].title, "Actor 11"), "twelve cast");
    char longname[300] = "{\"cast\":\"";
    memset(longname + 9, 'N', 200);
    snprintf(longname + 209, sizeof longname - 209, "\"}");
    xt_details_call(1, 200, longname);
    TEST_ASSERT(xn_count == 1 && strlen(xn_rows[0].title) == 95, "long name cut");

    xt_details_call(0, 0, NULL);
    TEST_ASSERT(xn_done == 1 && !xn_ok, "transport failure");
    xt_details_call(1, 302, "{}");
    TEST_ASSERT(xn_done == 1 && !xn_ok, "not 2xx");
    xt_details_call(1, 200, NULL);
    TEST_ASSERT(xn_done == 1 && !xn_ok, "no body");
    TEST_PASS();
}

void test_cov_xtream(void)
{
    xt_details_parse();
    xt_signin();
    xt_lists();
    xt_series_info();
    xt_paging();
    xt_keyed_seasons();
    xt_accounts();
    xt_net();
}
