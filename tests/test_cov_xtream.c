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

static int got_ok, got_count;
static evo_provider_item_t got[8];
static void items_cb(int ok, const evo_provider_item_t *items, int count, int has_more, void *ud)
{
    (void)has_more; (void)ud;
    got_ok = ok;
    got_count = count;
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
    on_series_info_resp(1, 200, "{}", 2, cat_ctx("series_show:4"));
    TEST_ASSERT(got_ok && got_count == 0, "no episodes");
    on_series_info_resp(1, 200, "x", 1, cat_ctx("series_show:4"));
    TEST_ASSERT(!got_ok, "bad json");
    on_series_info_resp(0, 0, NULL, 0, cat_ctx("series_show:4"));
    TEST_ASSERT(!got_ok, "error");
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

void test_cov_xtream(void)
{
    xt_signin();
    xt_lists();
    xt_series_info();
    xt_accounts();
}
