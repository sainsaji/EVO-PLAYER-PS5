/*
 * tests/test_cov_plex.c - the Plex provider's parsers, without a network.
 *
 * Every Plex function is static, so the provider source is included here
 * (and is not in run_tests.sh's SRCS on its own). The HTTP callbacks are
 * called directly with canned plex.tv / server responses.
 */

#include "../projects/evoplayer/addons/src/provider_plex.c"

#include <stdio.h>
#include <string.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

/* ---- callback captures --------------------------------------------------- */

static int got_ok, got_count, got_calls;
static evo_provider_item_t got_items[8];
static void items_cb(int ok, const evo_provider_item_t *items, int count, int has_more, void *ud)
{
    (void)has_more; (void)ud;
    got_calls++;
    got_ok = ok;
    got_count = count;
    for (int i = 0; i < count && i < 8; ++i)
        got_items[i] = items[i];
}

static int code_ok;
static char code_str[64];
static void code_cb(int ok, const char *code, void *ud)
{
    (void)ud;
    code_ok = ok;
    snprintf(code_str, sizeof code_str, "%s", code ? code : "");
}

static int poll_state;
static char poll_msg[64];
static void qc_cb(int state, const char *msg, void *ud)
{
    (void)ud;
    poll_state = state;
    snprintf(poll_msg, sizeof poll_msg, "%s", msg ? msg : "");
}

static int rows_ok, rows_n;
static evo_provider_row_t rows_got[20];
static void rows_cb(int ok, const evo_provider_row_t *rows, int n, void *ud)
{
    (void)ud;
    rows_ok = ok;
    rows_n = n;
    for (int i = 0; i < n && i < 20; ++i)
        rows_got[i] = rows[i];
}

static plex_catalog_ctx_t *new_catalog_ctx(void)
{
    plex_catalog_ctx_t *c = (plex_catalog_ctx_t *)calloc(1, sizeof *c);
    c->cb = items_cb;
    return c;
}

static void discover(const char *json)
{
    got_calls = got_ok = got_count = 0;
    plex_on_resources(1, 200, json, strlen(json), new_catalog_ctx());
}

static const char *RESOURCES =
    "[{\"name\":\"Den\",\"provides\":\"server\",\"clientIdentifier\":\"abc\","
    "  \"accessToken\":\"srvtok\",\"publicAddressMatches\":true,"
    "  \"connections\":["
    "   {\"uri\":\"https://1-2-3-4.x.plex.direct:32400\",\"local\":false,\"relay\":false},"
    "   {\"uri\":\"https://10-0-0-5.x.plex.direct:32400\",\"address\":\"10.0.0.5\",\"port\":32400,\"local\":true},"
    "   {\"uri\":\"https://relay.plex.direct:8443\",\"relay\":true},"
    "   {\"uri\":\"https://[fe80::1]:32400\",\"IPv6\":true},"
    "   {\"uri\":\"https://172-17-0-2.x.plex.direct:32400\",\"local\":true}]},"
    " {\"name\":\"TV\",\"provides\":\"player\",\"clientIdentifier\":\"tv1\"},"
    " {\"name\":\"\",\"provides\":\"server,client\",\"clientIdentifier\":\"def\","
    "  \"publicAddressMatches\":false,"
    "  \"connections\":[{\"uri\":\"http://192.168.1.9:32400\",\"local\":true},"
    "                   {\"uri\":\"https://remote.example:443\"}]},"
    " {\"name\":\"Dead\",\"provides\":\"server\",\"clientIdentifier\":\"ghi\","
    "  \"connections\":[{\"uri\":\"https://[::1]:1\",\"IPv6\":true}]}]";

static void t_plex_discovery(void)
{
    TEST_START("Plex: server discovery ranks connections");
    snprintf(token, sizeof token, "acct");
    discover(RESOURCES);
    TEST_ASSERT(got_calls == 1 && got_ok == 1 && got_count == 2, "two servers");
    TEST_ASSERT(plex_server_count == 2, "server table");
    TEST_ASSERT(strcmp(got_items[0].id, "srv:abc") == 0 && strcmp(got_items[0].title, "Den") == 0, "first item");
    TEST_ASSERT(strcmp(got_items[1].title, "Plex Media Server") == 0, "unnamed server");
    TEST_ASSERT(got_items[0].is_folder == 1, "folder");

    /* Same network: LAN first, then its plain-HTTP twin, then remote, relay last. */
    const plex_server_t *s = &plex_servers[0];
    TEST_ASSERT(s->uri_count == 4, "candidates (v6 and docker dropped)");
    TEST_ASSERT(strcmp(s->uri, "https://10-0-0-5.x.plex.direct:32400") == 0, "lan first");
    TEST_ASSERT(strcmp(s->uris[1], "http://10.0.0.5:32400") == 0, "http twin");
    TEST_ASSERT(strcmp(s->uris[2], "https://1-2-3-4.x.plex.direct:32400") == 0, "remote");
    TEST_ASSERT(strcmp(s->uris[3], "https://relay.plex.direct:8443") == 0, "relay last");
    TEST_ASSERT(strcmp(s->access_token, "srvtok") == 0, "server token");

    /* Different network: remote beats LAN; no server token -> account token. */
    s = &plex_servers[1];
    TEST_ASSERT(strcmp(s->uri, "https://remote.example:443") == 0, "remote first off-LAN");
    TEST_ASSERT(strcmp(s->access_token, "acct") == 0, "account token fallback");

    TEST_ASSERT(plex_server_index("srv:def") == 1, "index by id");
    TEST_ASSERT(plex_server_index("srv:zzz") == -1 && plex_server_index("abc") == -1 &&
                plex_server_index(NULL) == -1, "unknown id");

    /* Failures report ok=0. */
    got_calls = 0;
    plex_on_resources(1, 200, "{}", 2, new_catalog_ctx());
    TEST_ASSERT(got_calls == 1 && got_ok == 0, "not an array");
    got_calls = 0;
    plex_on_resources(0, 401, NULL, 0, new_catalog_ctx());
    TEST_ASSERT(got_calls == 1 && got_ok == 0, "http error");

    discover(RESOURCES);   /* leave the table filled for the next tests */
    TEST_PASS();
}

static void plex_libraries_xml(void)
{
    TEST_START("Plex: library sections XML");
    const char *xml =
        "<?xml version=\"1.0\"?><MediaContainer size=\"4\">"
        "<Directory key=\"1\" title=\"Films &amp; More\" type=\"movie\"/>"
        "<Directory\tkey='2' title='Series' type='show'>"
        "<Location id=\"2\"/></Directory>"
        "<Directory key=\"3\" title=\"Tunes\" type=\"artist\"/>"
        "<Directory key=\"4\" title=\"Pics\" type=\"photo\"/>"
        "<Directory title=\"No key\" type=\"movie\"/>"
        "<DirectoryX key=\"9\" title=\"Not a dir\"/>"
        "</MediaContainer>";
    evo_provider_item_t it[8];
    int n = plex_parse_xml_libraries(xml, strlen(xml), 1, it, 8);
    TEST_ASSERT(n == 4, "count");
    TEST_ASSERT(strcmp(it[0].id, "lib:1:1") == 0, "id");
    TEST_ASSERT(strstr(it[0].title, "Films") == it[0].title, "title");
    TEST_ASSERT(strcmp(it[0].subtitle, "Movies") == 0, "movies");
    TEST_ASSERT(strcmp(it[1].subtitle, "TV Shows") == 0 && strcmp(it[1].title, "Series") == 0, "single quotes");
    TEST_ASSERT(strcmp(it[2].subtitle, "Music") == 0, "music");
    TEST_ASSERT(strcmp(it[3].subtitle, "Plex Library") == 0, "other");
    TEST_ASSERT(plex_parse_xml_libraries(xml, strlen(xml), 1, it, 2) == 2, "capacity");
    TEST_ASSERT(plex_parse_xml_libraries("no xml", 6, 0, it, 8) == -1, "not xml");
    TEST_ASSERT(plex_parse_xml_libraries(NULL, 0, 0, it, 8) == -1, "null");
    TEST_PASS();
}

static void plex_media_xml(void)
{
    TEST_START("Plex: media XML (shows, seasons, episodes, movies)");
    const char *xml =
        "<MediaContainer>"
        "<Directory ratingKey=\"10\" title=\"Show\" type=\"show\" year=\"2020\" thumb=\"/library/metadata/10/thumb\" art=\"/library/metadata/10/art\"/>"
        "<Directory ratingKey=\"11\" title=\"Season 1\" type=\"season\"/>"
        "<Directory ratingKey=\"12\" title=\"Other\" type=\"collection\"/>"
        "<Video ratingKey=\"20\" title=\"Pilot\" type=\"episode\" index=\"3\" duration=\"1800000\" viewOffset=\"60000\"/>"
        "<Video ratingKey=\"21\" title=\"Film\" type=\"movie\" year=\"1999\" thumb=\"http://elsewhere/x.jpg\"/>"
        "<Video ratingKey=\"22\" title=\"Odd\" type=\"episode\" index=\"x\"/>"
        "<Video ratingKey=\"abc\" title=\"Bad key\" type=\"movie\"/>"
        "<Video ratingKey=\"23\" type=\"movie\"/>"
        "<VideoStream ratingKey=\"24\" title=\"Not a video\"/>"
        "</MediaContainer>";
    evo_provider_item_t it[10];
    int n = plex_parse_xml_media(xml, strlen(xml), 0, it, 10);
    TEST_ASSERT(n == 6, "count");
    TEST_ASSERT(strcmp(it[0].id, "show:0:10") == 0 && it[0].detail == 2 && it[0].is_folder, "show");
    TEST_ASSERT(strcmp(it[0].subtitle, "2020") == 0, "year subtitle");
    TEST_ASSERT(strcmp(it[0].art_url, "https://10-0-0-5.x.plex.direct:32400/library/metadata/10/thumb") == 0, "poster");
    TEST_ASSERT(strstr(it[0].backdrop_url, "/library/metadata/10/art") != NULL, "backdrop");
    TEST_ASSERT(strcmp(it[1].id, "season:0:11") == 0, "season");
    TEST_ASSERT(strcmp(it[2].id, "folder:0:12") == 0 && strcmp(it[2].subtitle, "collection") == 0, "folder");
    TEST_ASSERT(strcmp(it[3].id, "video:0:20") == 0 && strcmp(it[3].title, "(E03) Pilot") == 0, "episode prefix");
    TEST_ASSERT(it[3].duration_sec == 1800 && it[3].resume_pos_sec == 60, "duration/resume");
    TEST_ASSERT(it[3].kind == EVO_MEDIA_VIDEO && !it[3].is_folder, "video kind");
    TEST_ASSERT(it[4].detail == 1 && it[4].art_url[0] == 0, "movie, foreign thumb ignored");
    TEST_ASSERT(strcmp(it[5].title, "Odd") == 0, "bad index: plain title");
    TEST_ASSERT(plex_parse_xml_media("plain", 5, 0, it, 10) == -1, "not xml");
    TEST_ASSERT(plex_parse_xml_media(NULL, 1, 0, it, 10) == -1, "null");
    TEST_PASS();
}

static void plex_ids_and_urls(void)
{
    TEST_START("Plex: media ids, thumb URLs, art auth header");
    int si = -1;
    char key[32];
    TEST_ASSERT(plex_parse_media_id("video:1:123", "video:", &si, key, sizeof key) && si == 1 &&
                strcmp(key, "123") == 0, "video id");
    TEST_ASSERT(!plex_parse_media_id("video:9:123", "video:", &si, key, sizeof key), "server out of range");
    TEST_ASSERT(!plex_parse_media_id("video:1:12a", "video:", &si, key, sizeof key), "non numeric key");
    TEST_ASSERT(!plex_parse_media_id("video:1:", "video:", &si, key, sizeof key), "empty key");
    TEST_ASSERT(!plex_parse_media_id("video:x:1", "video:", &si, key, sizeof key), "bad index");
    TEST_ASSERT(!plex_parse_media_id("show:1:1", "video:", &si, key, sizeof key), "wrong prefix");
    TEST_ASSERT(!plex_parse_media_id("video:1:123456", "video:", &si, key, 4), "key too long");
    TEST_ASSERT(!plex_parse_media_id(NULL, "video:", &si, key, sizeof key), "null");

    TEST_ASSERT(plex_parse_any_media_id("season:0:7", &si, key, sizeof key) && si == 0 &&
                strcmp(key, "7") == 0, "any: season");
    TEST_ASSERT(plex_parse_any_media_id("lib:1:2", &si, key, sizeof key) && si == 1, "any: lib");
    TEST_ASSERT(plex_parse_any_media_id("1:abc", &si, key, sizeof key) && si == 1 &&
                strcmp(key, "abc") == 0, "any: bare index");
    TEST_ASSERT(plex_parse_any_media_id("x:0:k", &si, key, sizeof key) && si == 0 &&
                strcmp(key, "k") == 0, "any: unknown prefix");
    TEST_ASSERT(!plex_parse_any_media_id("x:9:k", &si, key, sizeof key), "any: out of range");
    TEST_ASSERT(!plex_parse_any_media_id("nocolon", &si, key, sizeof key), "any: no colon");
    TEST_ASSERT(!plex_parse_any_media_id(NULL, &si, key, sizeof key), "any: null");

    char out[512];
    plex_build_thumb_url(0, "/library/metadata/1/thumb", out, sizeof out);
    TEST_ASSERT(strcmp(out, "https://10-0-0-5.x.plex.direct:32400/library/metadata/1/thumb?X-Plex-Token=srvtok") == 0, "relative thumb");
    plex_build_thumb_url(0, "/photo?url=x", out, sizeof out);
    TEST_ASSERT(strstr(out, "?url=x&X-Plex-Token=srvtok") != NULL, "thumb with query");
    plex_build_thumb_url(0, "https://10-0-0-5.x.plex.direct:32400/a.jpg", out, sizeof out);
    TEST_ASSERT(strstr(out, "/a.jpg?X-Plex-Token=srvtok") != NULL, "own absolute gets token");
    plex_build_thumb_url(0, "https://tmdb.example/a.jpg", out, sizeof out);
    TEST_ASSERT(strcmp(out, "https://tmdb.example/a.jpg") == 0, "foreign absolute untouched");
    plex_build_thumb_url(0, "relative.jpg", out, sizeof out);
    TEST_ASSERT(out[0] == 0, "relative without slash");
    plex_build_thumb_url(9, "/x", out, sizeof out);
    TEST_ASSERT(out[0] == 0, "bad server");

    const char *base = "https://10-0-0-5.x.plex.direct:32400";
    char url[256];
    snprintf(url, sizeof url, "%s/library/metadata/5/thumb", base);
    TEST_ASSERT(evo_plex_art_auth_header(url, out, sizeof out) == 1, "art header");
    TEST_ASSERT(strcmp(out, "X-Plex-Token: srvtok") == 0, "header text");
    snprintf(url, sizeof url, "%s.attacker.example/library/metadata/5", base);
    TEST_ASSERT(evo_plex_art_auth_header(url, out, sizeof out) == 0 && out[0] == 0, "prefix confusion");
    snprintf(url, sizeof url, "%s/other/5", base);
    TEST_ASSERT(evo_plex_art_auth_header(url, out, sizeof out) == 0, "wrong path");
    snprintf(url, sizeof url, "%s/library/metadata/5", base);
    TEST_ASSERT(evo_plex_art_auth_header(url, out, 8) == 0 && out[0] == 0, "cap too small");
    TEST_ASSERT(evo_plex_art_auth_header(NULL, out, sizeof out) == 0, "null url");
    TEST_PASS();
}

static void t_plex_resolve(void)
{
    TEST_START("Plex: resolve Direct Play stream");
    const char *xml =
        "<MediaContainer><Video ratingKey=\"20\">"
        "<MediaStream id=\"1\"/>"
        "<Media id=\"5\" container=\"mkv\" videoCodec=\"hevc\" audioCodec=\"eac3\" width=\"3840\" height=\"2160\" bitrate=\"25000\">"
        "<Part id=\"9\" key=\"/library/parts/77/file.mkv\" size=\"123456789\"/>"
        "</Media></Video></MediaContainer>";
    evo_stream_choice_t c;
    TEST_ASSERT(plex_resolve_xml(xml, strlen(xml), 0, &c) == 1, "resolved");
    TEST_ASSERT(strcmp(c.url, "https://10-0-0-5.x.plex.direct:32400/library/parts/77/file.mkv") == 0, "url");
    TEST_ASSERT(strcmp(c.headers, "X-Plex-Token: srvtok\r\n") == 0, "token header");
    TEST_ASSERT(strcmp(c.container, "mkv") == 0 && strcmp(c.video_codec, "hevc") == 0 &&
                strcmp(c.audio_codec, "eac3") == 0, "codecs");
    TEST_ASSERT(c.width == 3840 && c.height == 2160, "size");
    TEST_ASSERT(c.bitrate_bps == 25000000LL && c.size_bytes == 123456789LL, "bitrate, bytes");

    const char *bad_part = "<Media id=\"1\" container=\"mp4\"><Part id=\"2\" key=\"/elsewhere/1\"/></Media>";
    TEST_ASSERT(plex_resolve_xml(bad_part, strlen(bad_part), 0, &c) == 0, "part outside library");
    const char *no_part = "<Media container=\"mp4\"></Media>";
    TEST_ASSERT(plex_resolve_xml(no_part, strlen(no_part), 0, &c) == 0, "no part");
    TEST_ASSERT(plex_resolve_xml("<MediaContainer/>", 17, 0, &c) == 0, "no media");
    TEST_ASSERT(plex_resolve_xml(xml, strlen(xml), 9, &c) == 0, "bad server");
    TEST_PASS();
}

static void t_plex_panel_details(void)
{
    TEST_START("Plex: details panel rows from JSON");
    const char *json =
        "{\"MediaContainer\":{\"Metadata\":[{"
        "\"audienceRating\":8.4,\"contentRating\":\"PG-13\","
        "\"Genre\":[{\"tag\":\"Drama\"},{\"tag\":\"Sci-Fi\"}],"
        "\"Director\":[{\"tag\":\"A. Person\"}],"
        "\"studio\":\"Studio X\","
        "\"Role\":[{\"tag\":\"Actor One\",\"role\":\"Hero\",\"thumb\":\"/t/1\"},"
        "          {\"tag\":\"\"},{\"tag\":\"Actor Two\"}]}]}}";
    plex_panel_ctx_t *ctx = (plex_panel_ctx_t *)calloc(1, sizeof *ctx);
    ctx->cb = rows_cb;
    plex_on_panel_details(1, 200, json, strlen(json), ctx);
    TEST_ASSERT(rows_ok == 1 && rows_n == 6, "rows");
    TEST_ASSERT(strcmp(rows_got[0].title, "Rating") == 0 && strstr(rows_got[0].detail, "8.4/10") == rows_got[0].detail &&
                strstr(rows_got[0].detail, "PG-13") != NULL, "rating");
    TEST_ASSERT(strcmp(rows_got[1].detail, "Drama, Sci-Fi") == 0, "genres");
    TEST_ASSERT(strcmp(rows_got[2].detail, "A. Person") == 0, "director");
    TEST_ASSERT(strcmp(rows_got[3].detail, "Studio X") == 0, "studio");
    TEST_ASSERT(strcmp(rows_got[4].title, "Actor One") == 0 && strcmp(rows_got[4].detail, "Hero") == 0 &&
                strcmp(rows_got[4].group, "cast") == 0 && strstr(rows_got[4].art_url, "/t/1?X-Plex-Token=") != NULL, "cast");
    TEST_ASSERT(strcmp(rows_got[5].title, "Actor Two") == 0 && rows_got[5].art_url[0] == 0, "cast without art");

    ctx = (plex_panel_ctx_t *)calloc(1, sizeof *ctx);
    ctx->cb = rows_cb;
    const char *rated = "{\"MediaContainer\":{\"Video\":{\"rating\":\"7\"}}}";
    plex_on_panel_details(1, 200, rated, strlen(rated), ctx);
    TEST_ASSERT(rows_ok == 1 && rows_n == 1 && strcmp(rows_got[0].detail, "7.0/10") == 0, "string rating object");

    ctx = (plex_panel_ctx_t *)calloc(1, sizeof *ctx);
    ctx->cb = rows_cb;
    rows_ok = 1;
    plex_on_panel_details(0, 500, NULL, 0, ctx);
    TEST_ASSERT(rows_ok == 0, "error");
    plex_on_panel_details(1, 200, "{}", 2, NULL);   /* no ctx: ignored */
    TEST_PASS();
}

static void plex_pin_flow(void)
{
    TEST_START("Plex: PIN start / poll responses");
    start_cb = code_cb;
    const char *pin = "{\"id\":4242,\"code\":\"ABCD\"}";
    on_pin(1, 201, pin, strlen(pin), NULL);
    TEST_ASSERT(code_ok == 1 && strcmp(code_str, "ABCD") == 0, "pin ok");
    TEST_ASSERT(pin_id == 4242 && pending == 1 && start_cb == NULL, "pin state");

    start_cb = code_cb;
    on_pin(1, 201, "{\"id\":0}", 8, NULL);
    TEST_ASSERT(code_ok == 0 && strcmp(code_str, "Plex PIN response invalid") == 0, "pin invalid");
    start_cb = code_cb;
    on_pin(0, 0, NULL, 0, NULL);
    TEST_ASSERT(code_ok == 0, "pin network error");

    poll_cb = qc_cb;
    on_poll(1, 200, "{\"authToken\":null}", 18, NULL);
    TEST_ASSERT(poll_state == 0 && strcmp(poll_msg, "Waiting for Plex authorization") == 0, "waiting");
    poll_cb = qc_cb;
    on_poll(0, 0, NULL, 0, NULL);
    TEST_ASSERT(poll_state == -1, "poll failure");

    poll_cb = qc_cb;
    on_poll(1, 200, "{\"authToken\":\"newtok\"}", 22, NULL);
    TEST_ASSERT(poll_state == 1 && strcmp(token, "newtok") == 0 && pending == 0, "linked");
    TEST_ASSERT(plex_signed_in() && plex_configured() && !plex_needs_sign_in(), "signed in");

    /* The token went to plex.conf; init reads it back. */
    token[0] = 0;
    plex_init();
    TEST_ASSERT(strcmp(token, "newtok") == 0, "token persisted");
    plex_sign_out();
    TEST_ASSERT(!plex_signed_in(), "signed out");
    plex_init();
    TEST_ASSERT(token[0] == 0, "sign out persisted");
    plex_qc_cancel();
    plex_shutdown();
    TEST_ASSERT(plex_qc_poll(qc_cb, NULL) == -1, "poll without pin");
    TEST_ASSERT(plex_qc_start(NULL, NULL) == -1, "start without cb");
    TEST_PASS();
}

void test_cov_plex(void)
{
    t_plex_discovery();
    plex_libraries_xml();
    plex_media_xml();
    plex_ids_and_urls();
    t_plex_resolve();
    t_plex_panel_details();
    plex_pin_flow();
}
