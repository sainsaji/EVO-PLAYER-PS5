/*
 * tests/test_cov_plex.c - the Plex provider's parsers, without a network.
 *
 * Every Plex function is static, so the provider source is included here
 * (and is not in run_tests.sh's SRCS on its own). The HTTP callbacks are
 * called directly with canned plex.tv / server responses.
 */

#include "evo_net.h"

/* plex.tv is a fixed https host: the shim sends it to the stub (see px_shim_async). */
int px_shim_async(const char *m, const char *u, const char *p, const char **h, int n, evo_net_cb cb, void *ud);
#define evo_net_request_async px_shim_async
#include "../projects/evoplayer/addons/src/provider_plex.c"
#undef evo_net_request_async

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

    /* #316: key / container as the first attribute still resolve. */
    const char *first =
        "<Media container=\"mp4\" videoCodec=\"h264\"><Part key=\"/library/parts/8/a.mp4\" size=\"5\"/></Media>";
    TEST_ASSERT(plex_resolve_xml(first, strlen(first), 0, &c) == 1 &&
                strstr(c.url, "/library/parts/8/a.mp4") && !strcmp(c.container, "mp4") &&
                c.size_bytes == 5, "first attribute read");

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

    /* An XML reply: the same rows from attributes. */
    const char *xml =
        "<MediaContainer><Video ratingKey=\"5\" rating=\"6.5\" contentRating=\"R\" studio=\"Big Studio\">"
        "<Genre id=\"1\" tag=\"Crime\"/><Genre id=\"2\" tag=\"Drama\"/>"
        "<Director tag=\"First Attr\"/><Director id=\"9\" tag=\"M. Mann\"/>"
        "<Role id=\"1\" tag=\"Al\" role=\"Vincent\" thumb=\"/t/al\"/><Role id=\"2\" role=\"nobody\"/>"
        "</Video></MediaContainer>";
    ctx = (plex_panel_ctx_t *)calloc(1, sizeof *ctx);
    ctx->cb = rows_cb;
    plex_on_panel_details(1, 200, xml, strlen(xml), ctx);
    TEST_ASSERT(rows_ok == 1 && rows_n == 5, "xml rows");
    TEST_ASSERT(!strcmp(rows_got[0].title, "Rating") && !strcmp(rows_got[0].detail, "6.5/10 \xC2\xB7 R"), "xml rating");
    TEST_ASSERT(!strcmp(rows_got[1].detail, "Crime, Drama"), "xml genres");
    /* #316: a Director whose tag= comes first is kept. */
    TEST_ASSERT(!strcmp(rows_got[2].detail, "First Attr, M. Mann"), "xml directors, first attribute kept");
    TEST_ASSERT(!strcmp(rows_got[3].detail, "Big Studio"), "xml studio");
    TEST_ASSERT(!strcmp(rows_got[4].title, "Al") && !strcmp(rows_got[4].detail, "Vincent") &&
                strstr(rows_got[4].art_url, "/t/al?X-Plex-Token=") != NULL, "xml cast");
    TEST_PASS();
}

static void t_plex_libraries_reply(void)
{
    TEST_START("Plex: libraries reply as XML, junk, dead routes");
    plex_catalog_ctx_t *c = new_catalog_ctx();
    const char *xml = "<MediaContainer><Directory key=\"7\" title=\"Kids\" type=\"movie\"/></MediaContainer>";
    got_calls = 0;
    plex_on_libraries(1, 200, xml, strlen(xml), c);
    TEST_ASSERT(got_calls == 1 && got_ok && got_count == 1 && !strcmp(got_items[0].id, "lib:0:7"), "xml libraries");
    c = new_catalog_ctx();
    got_calls = 0;
    plex_on_libraries(1, 200, "garbage", 7, c);
    TEST_ASSERT(got_calls == 1 && !got_ok, "neither json nor xml");
    /* A 503 with no other route left ends the walk with a failure. */
    plex_servers[0].uri_next = plex_servers[0].uri_count;
    c = new_catalog_ctx();
    got_calls = 0;
    plex_on_libraries(0, 503, NULL, 0, c);
    TEST_ASSERT(got_calls == 1 && !got_ok, "no route left");
    plex_servers[0].uri_next = 1;
    TEST_ASSERT(plex_request_libraries(9, items_cb, NULL) == -1 && plex_request_media(9, "/x", 0, items_cb, NULL) == -1 &&
                plex_request_media(0, NULL, 0, items_cb, NULL) == -1, "bad server or path");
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

/* ---- network paths through the local stub -------------------------------- */

#include "test_http_stub.h"
#include <unistd.h>

static int px_port;

int px_shim_async(const char *m, const char *u, const char *p, const char **h, int n, evo_net_cb cb, void *ud)
{
    char b[2048];
    const char *tv = "https://plex.tv";
    if (px_port > 0 && u && !strncmp(u, tv, strlen(tv))) {
        snprintf(b, sizeof b, "http://127.0.0.1:%d/plextv%s", px_port, u + strlen(tv));
        u = b;
    }
    return evo_net_request_async(m, u, p, h, n, cb, ud);
}

static char px_bodies[16][4096];
static stub_route px_routes[16];
static int px_nroutes;

static void px_route(const char *method, const char *path, int status, const char *ctype, const char *body)
{
    int i = px_nroutes++;
    snprintf(px_bodies[i], sizeof px_bodies[i],
             "HTTP/1.1 %d X\r\nContent-Type: %s\r\nContent-Length: %zu\r\n\r\n%s",
             status, ctype, strlen(body), body);
    px_routes[i] = (stub_route){ method, path, px_bodies[i], 0, 0 };
}

static int px_done, px_ok, px_count, px_more;
static evo_provider_item_t px_items[8];
static evo_provider_row_t px_rows[8];
static evo_stream_choice_t px_choice;

static void px_reset(void) { px_done = px_ok = px_count = px_more = 0; }

static void px_items_cb(int ok, const evo_provider_item_t *items, int count, int has_more, void *ud)
{
    (void)ud;
    px_done = 1; px_ok = ok; px_more = has_more;
    px_count = count;
    for (int i = 0; items && i < count && i < 8; ++i) px_items[i] = items[i];
}

static void px_rows_cb(int ok, const evo_provider_row_t *rows, int n, void *ud)
{
    (void)ud;
    px_done = 1; px_ok = ok; px_count = n;
    for (int i = 0; rows && i < n && i < 8; ++i) px_rows[i] = rows[i];
}

static void px_resolve_cb(int ok, const evo_stream_choice_t *ch, int count, void *ud)
{
    (void)ud;
    px_done = 1; px_ok = ok; px_count = count;
    if (ch) px_choice = ch[0];
}

static void px_code_cb(int ok, const char *code, void *ud) { code_cb(ok, code, ud); px_done = 1; }
static void px_qc_cb(int state, const char *msg, void *ud) { qc_cb(state, msg, ud); px_done = 1; }

static int px_pump(void)
{
    for (int t = 0; t < 600 && !px_done; t++) {
        evo_net_poll();
        if (!px_done) usleep(5 * 1000);
    }
    return px_done;
}

static int px_pump_requests(int want)
{
    for (int t = 0; t < 600 && stub_requests() < want; t++) {
        evo_net_poll();
        usleep(5 * 1000);
    }
    evo_net_poll();
    return stub_requests() >= want;
}

static int px_last_has(const char *needle)
{
    static char req[8192];
    stub_last_request(req, sizeof req);
    return strstr(req, needle) != NULL;
}

static void px_net_link(void)
{
    TEST_START("Plex net: PIN link through plex.tv");
    plex_sign_out();
    px_reset();
    TEST_ASSERT(plex_qc_start(px_code_cb, NULL) == 0, "start queued");
    TEST_ASSERT(plex_qc_start(px_code_cb, NULL) == -1, "second start refused while one is out");
    TEST_ASSERT(px_pump() && code_ok == 1 && strcmp(code_str, "WXYZ") == 0, "code shown");
    TEST_ASSERT(px_last_has("POST /plextv/api/v2/pins?format=json") &&
                px_last_has("X-Plex-Client-Identifier: evo-player-ps5"), "pin request");

    px_reset();
    TEST_ASSERT(plex_qc_poll(px_qc_cb, NULL) == 0, "poll queued");
    TEST_ASSERT(px_pump() && poll_state == 1 && strcmp(token, "acct-net") == 0, "linked");
    TEST_ASSERT(px_last_has("GET /plextv/api/v2/pins/77?format=json"), "poll url has the pin id");
    TEST_ASSERT(plex_auth(NULL, NULL) == -1, "auth without cb");
    TEST_PASS();
}

static int pa_ok;
static char pa_msg[64];
static void pa_cb(int ok, const char *msg, void *ud) { (void)ud; pa_ok = ok; snprintf(pa_msg, sizeof pa_msg, "%s", msg); }

static void px_net_auth(void)
{
    TEST_START("Plex net: auth status text");
    TEST_ASSERT(plex_auth(pa_cb, NULL) == 0 && pa_ok == 1 && strcmp(pa_msg, "Plex account linked") == 0, "linked");
    char keep[64];
    snprintf(keep, sizeof keep, "%s", token);
    token[0] = 0;
    TEST_ASSERT(plex_auth(pa_cb, NULL) == 0 && pa_ok == 0 && strcmp(pa_msg, "Sign in using Plex link code") == 0, "not linked");
    TEST_ASSERT(plex_list_catalog(NULL, 0, px_items_cb, NULL) == -1, "catalog needs sign-in");
    snprintf(token, sizeof token, "%s", keep);
    TEST_PASS();
}

static void px_net_browse(void)
{
    TEST_START("Plex net: servers, libraries (with fallback), pages");
    px_reset();
    TEST_ASSERT(plex_list_catalog(NULL, 1, px_items_cb, NULL) == 0 && px_done && px_ok && px_count == 0, "root page 2 empty");
    TEST_ASSERT(plex_list_catalog(NULL, -1, px_items_cb, NULL) == -1, "negative page");

    px_reset();
    TEST_ASSERT(plex_list_catalog(NULL, 0, px_items_cb, NULL) == 0, "resources queued");
    TEST_ASSERT(px_pump() && px_ok && px_count == 1 && strcmp(px_items[0].id, "srv:net1") == 0, "one server");
    TEST_ASSERT(px_last_has("X-Plex-Token: acct-net"), "account token to plex.tv");
    TEST_ASSERT(plex_servers[0].uri_count == 2 && strstr(plex_servers[0].uri, ":1") != NULL, "dead LAN first");

    /* Page 2 of a server has nothing; page 1 walks from the dead LAN route to the stub. */
    px_reset();
    TEST_ASSERT(plex_list_catalog("srv:net1", 1, px_items_cb, NULL) == 0 && px_done && px_count == 0, "server page 2");
    px_reset();
    TEST_ASSERT(plex_list_catalog("srv:net1", 0, px_items_cb, NULL) == 0, "libraries queued");
    TEST_ASSERT(px_pump() && px_ok && px_count == 2, "libraries after fallback");
    TEST_ASSERT(strcmp(px_items[0].id, "lib:0:1") == 0 && strcmp(px_items[0].subtitle, "Movies") == 0, "movie lib");
    TEST_ASSERT(strcmp(px_items[1].subtitle, "Music") == 0, "music lib (keyless entry skipped)");
    char want[64];
    snprintf(want, sizeof want, "127.0.0.1:%d", px_port);
    TEST_ASSERT(strstr(plex_servers[0].uri, want) != NULL, "uri stays on the one that worked");
    TEST_ASSERT(px_last_has("GET /library/sections?format=json") && px_last_has("X-Plex-Token: srv-net"), "server token");

    /* Library contents, page 1 with totalSize. */
    px_reset();
    TEST_ASSERT(plex_list_catalog("lib:0:1", 1, px_items_cb, NULL) == 0, "lib queued");
    TEST_ASSERT(px_pump() && px_ok && px_count == 2 && px_more == 1, "has more: 128+2 < 300");
    TEST_ASSERT(strcmp(px_items[0].id, "video:0:20") == 0 && strcmp(px_items[1].id, "show:0:10") == 0, "items");
    TEST_ASSERT(px_last_has("GET /library/sections/1/all") && px_last_has("X-Plex-Container-Start: 128") &&
                px_last_has("X-Plex-Container-Size: 128"), "paging headers");

    /* Home shelf hint shrinks page 0. */
    evo_provider_set_row_limit(12);
    px_reset();
    TEST_ASSERT(plex_list_catalog("show:0:10", 0, px_items_cb, NULL) == 0, "children queued");
    TEST_ASSERT(px_pump() && px_ok && px_count == 1 && px_more == 0, "season, no totalSize, short page");
    TEST_ASSERT(strcmp(px_items[0].id, "season:0:11") == 0, "season id");
    TEST_ASSERT(px_last_has("GET /library/metadata/10/children") && px_last_has("X-Plex-Container-Size: 12"), "row limit");
    evo_provider_set_row_limit(0);

    /* A server error is ok=0. */
    px_reset();
    TEST_ASSERT(plex_list_catalog("folder:0:99", 0, px_items_cb, NULL) == 0 && px_pump() && px_ok == 0, "500 -> failure");
    TEST_ASSERT(plex_list_catalog("bogus", 0, px_items_cb, NULL) == -1, "unknown parent");
    TEST_ASSERT(plex_list_catalog("lib:7:1", 0, px_items_cb, NULL) == -1, "server out of range");
    TEST_PASS();
}

static void px_net_resolve_panel_progress(void)
{
    TEST_START("Plex net: resolve, details panel, timeline");
    px_reset();
    TEST_ASSERT(plex_resolve("video:0:20", px_resolve_cb, NULL) == 0, "resolve queued");
    TEST_ASSERT(px_pump() && px_ok == 1 && px_count == 1, "resolved");
    char want[160];
    snprintf(want, sizeof want, "http://127.0.0.1:%d/library/parts/5/f.mp4", px_port);
    TEST_ASSERT(strcmp(px_choice.url, want) == 0 && strcmp(px_choice.container, "mp4") == 0, "direct play url");
    TEST_ASSERT(px_last_has("GET /library/metadata/20 ") && px_last_has("X-Plex-Token: srv-net"), "metadata request");

    px_reset();
    TEST_ASSERT(plex_resolve("video:0:99", px_resolve_cb, NULL) == 0 && px_pump() && px_ok == 0 && px_count == 0, "500 -> none");
    TEST_ASSERT(plex_resolve("show:0:20", px_resolve_cb, NULL) == -1, "not a video");
    TEST_ASSERT(plex_resolve("video:0:20", NULL, NULL) == -1, "no cb");

    px_reset();
    TEST_ASSERT(plex_panel("season:0:30", "details", px_rows_cb, NULL) == 0, "panel queued");
    TEST_ASSERT(px_pump() && px_ok && px_count == 2, "rows");
    TEST_ASSERT(strcmp(px_rows[0].title, "Studio") == 0 && strcmp(px_rows[0].detail, "Net Studio") == 0, "studio row");
    TEST_ASSERT(px_last_has("GET /library/metadata/30 ") && px_last_has("X-Plex-Accept: application/json"), "panel request");
    TEST_ASSERT(plex_panel("season:0:30", "cast", px_rows_cb, NULL) == -1, "only details");
    TEST_ASSERT(plex_panel(NULL, "details", px_rows_cb, NULL) == -1, "null id");
    TEST_ASSERT(plex_panel("nocolon", "details", px_rows_cb, NULL) == -1, "bad id");

    /* START sends nothing (it would reset Plex's resume point); progress and stop do. */
    int before = stub_requests();
    plex_report_progress("video:0:20", 0, 100, EVO_PROVIDER_PLAY_START);
    plex_report_progress("show:0:20", 5, 100, EVO_PROVIDER_PLAY_UPDATE);
    TEST_ASSERT(stub_requests() == before, "start and non-video send nothing");
    plex_report_progress("video:0:20", -5, -1, EVO_PROVIDER_PLAY_UPDATE);
    TEST_ASSERT(px_pump_requests(before + 1), "progress sent");
    TEST_ASSERT(px_last_has("GET /:/timeline?ratingKey=20&key=/library/metadata/20&state=playing&time=0&duration=0"), "clamped progress");
    plex_report_progress("video:0:20", 61, 3600, EVO_PROVIDER_PLAY_STOP);
    TEST_ASSERT(px_pump_requests(before + 2), "stop sent");
    TEST_ASSERT(px_last_has("state=stopped&time=61000&duration=3600000"), "stop in ms");
    plex_report_progress("video:0:98", 1, 2, EVO_PROVIDER_PLAY_UPDATE);   /* 404: logged only */
    TEST_ASSERT(px_pump_requests(before + 3), "error reply tolerated");
    TEST_PASS();
}

static void px_net(void)
{
    px_nroutes = 0;
    px_route("POST", "/plextv/api/v2/pins", 201, "application/json", "{\"id\":77,\"code\":\"WXYZ\"}");
    px_route("GET", "/plextv/api/v2/pins/77", 200, "application/json", "{\"authToken\":\"acct-net\"}");
    int res = px_nroutes;
    px_route("GET", "/plextv/api/v2/resources", 200, "application/json", "[]");   /* body set below */
    px_route("GET", "/library/sections", 200, "application/json",
             "{\"MediaContainer\":{\"Directory\":[{\"key\":\"1\",\"title\":\"Films\",\"type\":\"movie\"},"
             "{\"title\":\"No key\"},{\"key\":\"3\",\"title\":\"Tunes\",\"type\":\"artist\"}]}}");
    px_route("GET", "/library/sections/1/all", 200, "application/xml",
             "<MediaContainer size=\"2\" totalSize=\"300\">"
             "<Video ratingKey=\"20\" title=\"Film\" type=\"movie\"/>"
             "<Directory ratingKey=\"10\" title=\"Show\" type=\"show\"/></MediaContainer>");
    px_route("GET", "/library/metadata/10/children", 200, "application/xml",
             "<MediaContainer size=\"1\"><Directory ratingKey=\"11\" title=\"Season 1\" type=\"season\"/></MediaContainer>");
    px_route("GET", "/library/metadata/20", 200, "application/xml",
             /* id first, as real Plex sends it. */
             "<MediaContainer><Video ratingKey=\"20\"><Media id=\"1\" container=\"mp4\" videoCodec=\"h264\">"
             "<Part id=\"2\" key=\"/library/parts/5/f.mp4\" size=\"10\"/></Media></Video></MediaContainer>");
    px_route("GET", "/library/metadata/30", 200, "application/json",
             "{\"MediaContainer\":{\"Metadata\":[{\"studio\":\"Net Studio\",\"Role\":[{\"tag\":\"Lead\"}]}]}}");
    px_route("GET", "/library/metadata/99*", 500, "text/plain", "boom");
    px_route("GET", "/:/timeline", 200, "text/plain", "");
    px_route(NULL, "/*", 404, "text/plain", "no");

    px_port = stub_start(px_routes, px_nroutes);
    if (px_port <= 0) {
        px_port = 0;
        TEST_START("Plex net: stub server");
        TEST_FAIL("could not start the stub server");
        return;
    }
    /* The server's LAN route is a dead port; its remote route is the stub. */
    char json[1024];
    snprintf(json, sizeof json,
             "[{\"name\":\"Net\",\"provides\":\"server\",\"clientIdentifier\":\"net1\",\"accessToken\":\"srv-net\","
             "\"connections\":[{\"uri\":\"http://127.0.0.1:%d\",\"local\":false},"
             "{\"uri\":\"http://127.0.0.1:1\",\"local\":true}]}]", px_port);
    snprintf(px_bodies[res], sizeof px_bodies[res],
             "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n\r\n%s", strlen(json), json);

    px_net_link();
    px_net_auth();
    px_net_browse();
    px_net_resolve_panel_progress();

    plex_sign_out();
    remove(evo_data_path("plex.conf"));
    evo_net_shutdown();
    stub_stop();
    px_port = 0;
}

static const char *px_attr(const char *tag, const char *name, char *out, size_t cap)
{
    plex_xml_attribute(tag, tag + strlen(tag), name, out, cap);
    return out;
}

static void plex_xml_entities(void)
{
    char v[64];
    TEST_START("Plex: XML attribute values and entities");
    TEST_ASSERT(!strcmp(px_attr(" title=\"a&lt;b&gt;c&quot;d&apos;e\"/>", "title", v, sizeof v),
                        "a<b>c\"d'e"), "named entities");
    TEST_ASSERT(!strcmp(px_attr(" title=\"&#34;Q&#x27; &#233;&#x4E2D;&#x1F600;\"/>", "title", v, sizeof v),
                        "\"Q' \xC3\xA9\xE4\xB8\xAD\xF0\x9F\x98\x80"), "numeric entities to UTF-8");
    TEST_ASSERT(!strcmp(px_attr(" title=\"&bogus; &#xZZ; &#0;\"/>", "title", v, sizeof v),
                        "&bogus; &#xZZ; &#0;"), "unknown entities kept");
    TEST_ASSERT(!strcmp(px_attr(" a=bare title= 'single'/>", "title", v, sizeof v), "single"),
                "unquoted skipped, single quotes, space after =");
    TEST_ASSERT(!strcmp(px_attr(" title=\"&#x1F600;\"/>", "title", v, 3), "&#"), "no room: raw bytes, cut");
    TEST_ASSERT(plex_xml_attribute("x", "x", "title", NULL, 0) == 0, "no buffer");
    TEST_PASS();
}

void test_cov_plex(void)
{
    plex_xml_entities();
    t_plex_discovery();
    plex_libraries_xml();
    plex_media_xml();
    plex_ids_and_urls();
    t_plex_resolve();
    t_plex_panel_details();
    t_plex_libraries_reply();
    plex_pin_flow();
    px_net();
}
