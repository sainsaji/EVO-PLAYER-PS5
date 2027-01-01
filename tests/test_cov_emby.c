/*
 * tests/test_cov_emby.c - the Emby and Jellyfin client (addon_emby.c) end to
 * end against the local stub server (tests/test_http_stub.c): source and
 * config, sign-in and Quick Connect, every catalog id, search, item actions,
 * side panels, segments, the next episode, versions (PlaybackInfo, labels,
 * HDR names, subtitles, transcode), live TV and play reports.
 *
 * Requests go out through evo_net_request_async and come back from
 * evo_net_poll, as on the console; the server is 127.0.0.1.
 */
#include "addon_emby.h"
#include "evo_net.h"
#include "test_http_stub.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

/* ---- canned server ---- */


static char s_bodies[40][6144];
static stub_route s_routes[40];
static int s_nroutes;

/* Adds a route answering `status` with `json`. Returns its index. */
static int route(const char *method, const char *path, int status, const char *json)
{
    int i = s_nroutes++;
    snprintf(s_bodies[i], sizeof s_bodies[i],
             "HTTP/1.1 %d X\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n\r\n%s",
             status, strlen(json), json);
    s_routes[i] = (stub_route){ method, path, s_bodies[i], 0, 0 };
    return i;
}

static void reroute(int i, int status, const char *json)
{
    snprintf(s_bodies[i], sizeof s_bodies[i],
             "HTTP/1.1 %d X\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n\r\n%s",
             status, strlen(json), json);
}

/* ---- results ---- */

static int  s_done, s_ok, s_count, s_more, s_state;
static char s_msg[256], s_id[128], s_title[256];
static evo_provider_item_t   s_items[64];
static evo_provider_row_t    s_rows[24];
static evo_provider_segment_t s_segs[8];
static evo_stream_choice_t   s_ch[16];

static void reset(void) { s_done = s_ok = s_count = s_more = s_state = 0; s_msg[0] = s_id[0] = s_title[0] = '\0'; }

static int pump(void)
{
    for (int t = 0; t < 500 && !s_done; t++) {
        evo_net_poll();
        if (!s_done) usleep(5 * 1000);
    }
    return s_done;
}

static void on_name(const char *name, void *ud) { (void)ud; s_done = 1; snprintf(s_msg, sizeof s_msg, "%s", name); }
static void on_auth(int ok, const char *msg, void *ud) { (void)ud; s_done = 1; s_ok = ok; snprintf(s_msg, sizeof s_msg, "%s", msg ? msg : ""); }
static void on_qc_code(int ok, const char *code, void *ud) { (void)ud; s_done = 1; s_ok = ok; snprintf(s_msg, sizeof s_msg, "%s", code); }
static void on_qc(int state, const char *msg, void *ud) { (void)ud; s_done = 1; s_state = state; snprintf(s_msg, sizeof s_msg, "%s", msg); }

static void on_items(int ok, const evo_provider_item_t *items, int count, int has_more, void *ud)
{
    (void)ud;
    s_done = 1; s_ok = ok; s_more = has_more;
    s_count = count > 64 ? 64 : count;
    if (items) memcpy(s_items, items, (size_t)s_count * sizeof *items);
}

static void on_rows(int ok, const evo_provider_row_t *rows, int count, void *ud)
{
    (void)ud;
    s_done = 1; s_ok = ok;
    s_count = count > 24 ? 24 : count;
    if (rows) memcpy(s_rows, rows, (size_t)s_count * sizeof *rows);
}

static void on_segs(int ok, const evo_provider_segment_t *segs, int count, void *ud)
{
    (void)ud;
    s_done = 1; s_ok = ok;
    s_count = count > 8 ? 8 : count;
    if (segs) memcpy(s_segs, segs, (size_t)s_count * sizeof *segs);
}

static void on_next(int ok, const char *id, const char *title, void *ud)
{
    (void)ud;
    s_done = 1; s_ok = ok;
    snprintf(s_id, sizeof s_id, "%s", id ? id : "");
    snprintf(s_title, sizeof s_title, "%s", title ? title : "");
}

static void on_resolve(int ok, const evo_stream_choice_t *ch, int count, void *ud)
{
    (void)ud;
    s_done = 1; s_ok = ok;
    s_count = count > 16 ? 16 : count;
    if (ch) memcpy(s_ch, ch, (size_t)s_count * sizeof *ch);
}

static void on_done_cb(int ok, const char *msg, void *ud) { (void)ud; s_done = 1; s_ok = ok; snprintf(s_msg, sizeof s_msg, "%s", msg ? msg : ""); }

static const evo_provider_item_t *find_item(const char *id)
{
    for (int i = 0; i < s_count; i++) if (!strcmp(s_items[i].id, id)) return &s_items[i];
    return NULL;
}

static int last_has(const char *needle)
{
    static char req[8192];
    stub_last_request(req, sizeof req);
    return strstr(req, needle) != NULL;
}

/* ---- JSON ---- */

static const char ITEMS[] =
    "{\"TotalRecordCount\":500,\"Items\":["
    "{\"Id\":\"m1\",\"Type\":\"Movie\",\"Name\":\"Heat\",\"ProductionYear\":1995,\"RunTimeTicks\":102000000000,"
    " \"Overview\":\"Cops.\",\"Taglines\":[\"A Los Angeles crime saga\"],\"CommunityRating\":8.3,\"OfficialRating\":\"R\","
    " \"Genres\":[\"Action\",\"Crime\",\"Drama\"],\"ImageTags\":{\"Primary\":\"t\",\"Logo\":\"l\"},\"BackdropImageTags\":[\"b\"],"
    " \"UserData\":{\"PlaybackPositionTicks\":6000000000,\"Played\":false,\"IsFavorite\":true}},"
    "{\"Id\":\"m2\",\"Type\":\"Movie\",\"Name\":\"Short\",\"RunTimeTicks\":18000000000,\"ImageTags\":{\"Thumb\":\"t\"}},"
    "{\"Id\":\"m3\",\"Type\":\"Video\",\"Name\":\"Clip\",\"ProductionYear\":2001},"
    "{\"Id\":\"S1\",\"Type\":\"Series\",\"Name\":\"Lost\",\"ProductionYear\":2004,\"ChildCount\":6,\"ImageTags\":{\"Primary\":\"x\"}},"
    "{\"Id\":\"S2\",\"Type\":\"Series\",\"Name\":\"Pilot only\",\"ProductionYear\":2010,"
    " \"Genres\":[\"A genre name longer than the whole facts line, as a server with free-text tags can send it: one hundred\",\"War\"]},"
    "{\"Id\":\"se1\",\"Type\":\"Season\",\"Name\":\"Season 1\",\"SeriesId\":\"S1\",\"ChildCount\":1},"
    "{\"Id\":\"se2\",\"Type\":\"Season\",\"Name\":\"Season 2\",\"SeriesId\":\"S1\",\"ChildCount\":24,\"ImageTags\":{\"Primary\":\"x\"}},"
    "{\"Id\":\"f1\",\"Type\":\"BoxSet\",\"IsFolder\":true,\"Name\":\"Trilogy\",\"ChildCount\":3,\"ImageTags\":{\"Primary\":\"x\"}},"
    "{\"Id\":\"au1\",\"Type\":\"Audio\",\"Name\":\"Song\",\"Artists\":[\"Band\"],\"RunTimeTicks\":2400000000,\"AlbumId\":\"al1\"},"
    "{\"Id\":\"au2\",\"Type\":\"Audio\",\"Name\":\"Song 2\",\"AlbumArtist\":\"Solo\",\"ImageTags\":{\"Primary\":\"x\"}},"
    "{\"Id\":\"ch1\",\"Type\":\"TvChannel\",\"Name\":\"News\",\"Number\":\"101\",\"CurrentProgram\":{\"Name\":\"Headlines\"},\"ImageTags\":{\"Primary\":\"x\"}},"
    "{\"Id\":\"ep1\",\"Type\":\"Episode\",\"Name\":\"Pilot\",\"SeriesName\":\"Lost\",\"SeriesId\":\"S1\",\"ParentIndexNumber\":1,\"IndexNumber\":1,"
    " \"ImageTags\":{\"Primary\":\"x\"},\"ParentBackdropImageTags\":[\"pb\"],\"ParentBackdropItemId\":\"S1\","
    " \"ParentLogoItemId\":\"S1\",\"ParentLogoImageTag\":\"lg\"},"
    "{\"Id\":\"p1\",\"Type\":\"Photo\",\"Name\":\"Beach\"},"
    "{\"Id\":\"b1\",\"Type\":\"Book\",\"Name\":\"Novel\"},"
    "{\"Name\":\"no id\"}]}";

static const char VIEWS[] =
    "{\"Items\":[{\"Id\":\"L1\",\"Name\":\"Films\",\"CollectionType\":\"movies\"},"
    "{\"Id\":\"L2\",\"Name\":\"Shows\",\"CollectionType\":\"tvshows\"},"
    "{\"Id\":\"L3\",\"Name\":\"Tunes\",\"CollectionType\":\"music\"},"
    "{\"Id\":\"L4\",\"Name\":\"TV\",\"CollectionType\":\"livetv\"},"
    "{\"Id\":\"L5\",\"Name\":\"Pics\",\"CollectionType\":\"homevideos\"},"
    "{\"Id\":\"L6\",\"Name\":\"Misc\"},{\"Name\":\"no id\"}]}";

static const char EPISODES[] =
    "{\"Items\":[{\"Id\":\"ep1\",\"Type\":\"Episode\",\"Name\":\"Pilot\",\"SeriesId\":\"S1\",\"ParentIndexNumber\":1,\"IndexNumber\":1,\"RunTimeTicks\":25000000000},"
    "{\"Id\":\"ep2\",\"Type\":\"Episode\",\"Name\":\"Two\",\"SeriesId\":\"S1\",\"ParentIndexNumber\":1,\"IndexNumber\":2}]}";

static const char DETAILS[] =
    "{\"Items\":[{\"Taglines\":[\"Big\"],\"CommunityRating\":7.5,\"CriticRating\":88,\"OfficialRating\":\"PG\","
    "\"Genres\":[\"Drama\",\"War\"],\"Studios\":[{\"Name\":\"A\"},{\"Name\":\"B\"},{\"Name\":\"C\"}],"
    "\"People\":[{\"Name\":\"Dir One\",\"Type\":\"Director\"},{\"Name\":\"Dir Two\",\"Type\":\"Director\"},"
    "{\"Name\":\"Star\",\"Type\":\"Actor\",\"Role\":\"Hero\",\"Id\":\"pp1\",\"PrimaryImageTag\":\"x\"},"
    "{\"Name\":\"Extra\",\"Type\":\"Actor\"},{\"Name\":\"Writer\",\"Type\":\"Writer\"}]}]}";

/* An AIOStreams-style name: emoji, a zero-width joiner, angle brackets, stars,
 * subscript and small-capital letters, NBSP padding and line breaks. */
#define AIO_NAME \
    "4K \xE2\x80\x8D\xE2\x9A\xA1\\n\xE3\x80\x88Web-dl\xE3\x80\x89\\n\xE2\x98\x85\xE2\x98\x85\xE2\x98\x85\xE2\x98\x85\xE2\x98\x85\\n" \
    "Show s\xE2\x82\x80\xE2\x82\x81\xE1\xB4\x87\xE2\x82\x80\xE2\x82\x88\\nHEVC SDR DD+ 5.1\\n" \
    "6.28 / 45 GB \xC2\xB7 15.4 \xE1\xB4\xB9\xE1\xB5\x87\xE1\xB5\x96\xCB\xA2 \xC2\xB7 1d\\n" \
    "[TB] Indexer \xC2\xB7 Group\\nen \xC2\xB7 sub (en) \xC2\xBB tag1\xC2\xA0\xC2\xA0"

static const char SOURCES[] =
    "{\"PlaySessionId\":\"ps1\",\"MediaSources\":["
    "{\"Id\":\"src1\",\"Name\":\"" AIO_NAME "\",\"Container\":\"mkv\",\"Size\":48318382080,\"Bitrate\":15400000,"
    " \"DefaultAudioStreamIndex\":2,\"MediaStreams\":["
    "  {\"Type\":\"Video\",\"Codec\":\"hevc\",\"Width\":3840,\"Height\":2160,\"VideoRangeType\":\"DOVIWithHDR10\"},"
    "  {\"Type\":\"Audio\",\"Index\":1,\"Codec\":\"aac\",\"Channels\":2,\"IsDefault\":true},"
    "  {\"Type\":\"Audio\",\"Index\":2,\"Codec\":\"eac3\",\"Channels\":6},"
    "  {\"Type\":\"Subtitle\",\"Index\":3,\"IsExternal\":true,\"Language\":\"fre\"},"
    "  {\"Type\":\"Subtitle\",\"Index\":4,\"IsExternal\":true,\"Language\":\"eng\"},"
    "  {\"Type\":\"Subtitle\",\"Index\":5,\"IsExternal\":true,\"IsTextSubtitleStream\":false,\"IsDefault\":true},"
    "  {\"Type\":\"Subtitle\",\"Index\":6,\"IsExternal\":false}]},"
    "{\"Id\":\"src2\",\"Name\":\"Plain 1080p\",\"MediaStreams\":["
    "  {\"Type\":\"Video\",\"ExtendedVideoType\":\"Hdr10Plus\"},{\"Type\":\"Audio\",\"Codec\":\"ac3\",\"IsDefault\":true},"
    "  {\"Type\":\"Subtitle\",\"Index\":7,\"IsExternal\":true,\"IsDefault\":true}]},"
    "{\"Id\":\"src3\",\"Name\":\"\",\"MediaStreams\":[{\"Type\":\"Video\",\"VideoRangeType\":\"HDR10\"},{\"Type\":\"Audio\",\"Codec\":\"dts\"}]},"
    "{\"Id\":\"src4\",\"Name\":\"HLG cut\",\"MediaStreams\":[{\"Type\":\"Video\",\"ExtendedVideoType\":\"HyperLogGamma\"}]},"
    "{\"Id\":\"src5\",\"Name\":\"HDR cut\",\"MediaStreams\":[{\"Type\":\"Video\",\"VideoRange\":\"HDR\"}]},"
    "{\"Id\":\"src6\",\"Name\":\"SDR cut\",\"MediaStreams\":[{\"Type\":\"Video\",\"VideoRange\":\"SDR\"}]},"
    "{\"Id\":\"src7\",\"Name\":\"DoVi title\",\"MediaStreams\":[{\"Type\":\"Video\",\"VideoDoViTitle\":\"DV P8\"}]},"
    "{\"Name\":\"no id\"}]}";

/* ---- tests ---- */

static void emby_config_and_sign_in(int port)
{
    ms_client_t *c = ms_client(MS_EMBY);
    emby_config_t *g = ms_config(c);
    char src[64];

    TEST_START("Emby: source, config file, users, sign-in");

    TEST_ASSERT(ms_set_source(c, "  https://media.example:8920/emby/?x=1") == 0, "set source");
    TEST_ASSERT(g->use_https && g->port == 8920 && !strcmp(g->path, "/emby"), "https, port, path");
    TEST_ASSERT(!strcmp(ms_get_source(c), "https://media.example:8920/emby"), "source text");
    {
        char url[512];
        ms_build_stream_url(c, "i:abc", url, sizeof url);
        TEST_ASSERT(strstr(url, "https://media.example:8920/emby/Videos/abc/stream?Static=true") != NULL, "proxy /emby is the prefix");
        ms_build_stream_url(c, "a:song", url, sizeof url);
        TEST_ASSERT(strstr(url, "/Audio/song/stream") != NULL, "audio stream");
        TEST_ASSERT(ms_build_stream_url(c, NULL, url, sizeof url) == -1, "no item");
    }
    TEST_ASSERT(ms_set_source(c, "http://plain.example") == 0 && g->port == 8096, "default port");
    g->port = 80;
    TEST_ASSERT(!strcmp(ms_get_source(c), "http://plain.example"), "port 80 omitted");

    snprintf(src, sizeof src, "http://127.0.0.1:%d", port);
    TEST_ASSERT(ms_set_source(c, src) == 0 && ms_is_configured(c) && ms_needs_sign_in(c) && !ms_is_signed_in(c), "configured");

    reset();
    TEST_ASSERT(ms_suggest_user(c, on_name, NULL) == 0 && pump() && !strcmp(s_msg, "alice"), "suggested user");
    TEST_ASSERT(last_has("GET /emby/Users/Public ") && last_has("X-Emby-Authorization: MediaBrowser Client=\"EVO Player\""), "public users request");

    TEST_ASSERT(ms_sign_in(c, "", "x", on_auth, NULL) == -1, "empty user");
    reset();
    TEST_ASSERT(ms_sign_in(c, "bob", NULL, on_auth, NULL) == 0 && pump() && s_ok, "signed in");
    TEST_ASSERT(last_has("{\"Username\":\"bob\",\"Pw\":\"\"}"), "sign-in body");
    TEST_ASSERT(ms_is_signed_in(c) && !ms_needs_sign_in(c) && !strcmp(g->token, "tokE") && !strcmp(g->user_id, "u1"), "session kept");

    /* Written to the config file and read back; the device id survives. */
    {
        char dev[96];
        g->transcode = 1;
        ms_save(c);
        memset(g, 0, sizeof *g);
        ms_load(c);   /* no device id in the file yet: one is made and written */
        g->transcode = 0;
        TEST_ASSERT(!strcmp(g->host, "127.0.0.1") && g->port == port && !strcmp(g->token, "tokE") &&
                    !strcmp(g->user_id, "u1") && !strcmp(g->username, "bob") && g->is_connected, "loaded back");
        TEST_ASSERT(!strncmp(g->device_id, "evo-ps5-", 8), "device id made");
        snprintf(dev, sizeof dev, "%s", g->device_id);
        memset(g, 0, sizeof *g);
        ms_load(c);
        TEST_ASSERT(!strcmp(g->device_id, dev) && g->transcode == 1, "device id and transcode kept");
        g->transcode = 0;
        ms_save(c);
    }
    TEST_PASS();
}

static void emby_catalog(void)
{
    ms_client_t *c = ms_client(MS_EMBY);
    const evo_provider_item_t *it;

    TEST_START("Emby: views, libraries, shows, folders, search");

    reset();
    TEST_ASSERT(ms_list_catalog(c, "", 0, on_items, NULL) == 0 && pump() && s_ok, "views");
    TEST_ASSERT(s_count == 4 + 6 && !strcmp(s_items[0].id, "v:resume") && !strcmp(s_items[3].id, "v:favs"), "virtual rows first");
    TEST_ASSERT(!strcmp(s_items[4].id, "lib:movies:L1") && !strcmp(s_items[4].subtitle, "Movies"), "movies view");
    TEST_ASSERT(!strcmp(s_items[7].subtitle, "Live TV") && !strcmp(s_items[8].subtitle, "Photos (not playable yet)"), "live and photos");
    TEST_ASSERT(!strcmp(s_items[9].id, "lib:folder:L6") && !strcmp(s_items[9].subtitle, "Library") && !s_more, "plain folder view");
    TEST_ASSERT(ms_list_catalog(c, NULL, 1, on_items, NULL) == -1, "views have one page");

    reset();
    TEST_ASSERT(ms_list_catalog(c, "lib:movies:L1", 0, on_items, NULL) == 0 && pump() && s_ok, "movie library");
    TEST_ASSERT(last_has("ParentId=L1&Recursive=true&IncludeItemTypes=Movie&SortBy=SortName"), "library query");
    TEST_ASSERT(s_more && s_count == 12, "page with more, photos and books skipped");
    it = find_item("i:m1");
    TEST_ASSERT(it && it->detail == 1 && strstr(it->subtitle, "1995 \xC2\xB7 2h 50m") && strstr(it->subtitle, "8.3/10") &&
                strstr(it->subtitle, " \xC2\xB7 R") && strstr(it->subtitle, "Action, Crime"), "movie subtitle");
    TEST_ASSERT(!strcmp(it->rating, "8.3") && !strcmp(it->cert, "R") && strstr(it->facts, "2h 50m") && strstr(it->facts, "Drama"), "movie facts");
    TEST_ASSERT(!strncmp(it->overview, "A Los Angeles crime saga - Cops.", 32), "tagline before the overview");
    TEST_ASSERT(it->resume_pos_sec == 600 && it->favorite && !it->played && it->duration_sec == 10200, "user data");
    TEST_ASSERT(strstr(it->art_url, "/Items/m1/Images/Primary") && strstr(it->backdrop_url, "/Items/m1/Images/Backdrop") &&
                strstr(it->logo_url, "/Items/m1/Images/Logo"), "movie art");
    it = find_item("i:m2");
    TEST_ASSERT(it && !strcmp(it->subtitle, "30m") && strstr(it->facts, "30m") && strstr(it->art_alt_url, "Images/Thumb"), "short film");
    it = find_item("i:m3");
    TEST_ASSERT(it && !strcmp(it->subtitle, "2001"), "year only");
    it = find_item("ser:S1");
    TEST_ASSERT(it && it->is_folder && it->detail == 2 && strstr(it->subtitle, "2004 \xC2\xB7 6 seasons"), "series");
    it = find_item("ser:S2");
    TEST_ASSERT(it && !strncmp(it->subtitle, "2010", 4) && !it->art_url[0], "series without art");
    TEST_ASSERT(strlen(it->facts) == sizeof it->facts - 1 && it->duration_sec == 0 && it->resume_pos_sec == 0, "long genre stays inside the facts line");
    it = find_item("sea:S1:se1");
    TEST_ASSERT(it && !strcmp(it->subtitle, "1 episode") && strstr(it->art_url, "/Items/S1/"), "season borrows the series poster");
    it = find_item("sea:S1:se2");
    TEST_ASSERT(it && !strcmp(it->subtitle, "24 episodes") && strstr(it->art_url, "/Items/se2/"), "season with its own poster");
    it = find_item("fol:f1");
    TEST_ASSERT(it && !strcmp(it->subtitle, "3 items"), "box set");
    it = find_item("a:au1");
    TEST_ASSERT(it && it->kind == EVO_MEDIA_AUDIO && !strcmp(it->subtitle, "Band \xC2\xB7 4m") && strstr(it->art_url, "/Items/al1/"), "track");
    it = find_item("a:au2");
    TEST_ASSERT(it && !strcmp(it->subtitle, "Solo") && strstr(it->art_url, "/Items/au2/"), "track, album artist");
    it = find_item("tv:ch1");
    TEST_ASSERT(it && it->is_live && !strcmp(it->subtitle, "101 \xC2\xB7 Headlines") && !strcmp(it->now_title, "Headlines"), "channel");
    it = find_item("i:ep1");
    TEST_ASSERT(it && strstr(it->subtitle, "Lost \xC2\xB7 S1 E1") && strstr(it->art_url, "/Items/S1/") &&
                strstr(it->art_alt_url, "/Items/ep1/Images/Primary") && strstr(it->backdrop_url, "/Items/S1/Images/Backdrop") &&
                strstr(it->logo_url, "/Items/S1/Images/Logo"), "episode in a list");

    /* Browse options shape the library query. */
    reset();
    TEST_ASSERT(ms_item_action(c, "lib:movies:L1", "sort", on_done_cb, NULL) == 0 && !strcmp(s_msg, "Sorted by Date added"), "sort");
    TEST_ASSERT(ms_item_action(c, "lib:movies:L1", "filter", on_done_cb, NULL) == 0 && !strcmp(s_msg, "Showing Unwatched only"), "filter");
    TEST_ASSERT(ms_item_action(c, "lib:movies:L1", "years", on_done_cb, NULL) == 0 && !strcmp(s_msg, "Years: 2020s"), "years");
    TEST_ASSERT(ms_item_action(c, "lib:movies:L1", "rating", on_done_cb, NULL) == 0 && !strcmp(s_msg, "Rating: 6+"), "rating");
    TEST_ASSERT(ms_item_action(c, "lib:movies:L1", "genre:Sci Fi", on_done_cb, NULL) == 0 && !strcmp(s_msg, "Genre: Sci Fi"), "genre");
    reset();
    TEST_ASSERT(ms_list_catalog(c, "lib:tvshows:L2", 2, on_items, NULL) == 0 && pump(), "filtered page");
    TEST_ASSERT(last_has("IncludeItemTypes=Series&SortBy=DateCreated,SortName&SortOrder=Descending&Filters=IsUnplayed&Genres=Sci%20Fi"
                         "&Years=2020,2021,2022,2023,2024,2025,2026,2027,2028,2029&MinCommunityRating=6&StartIndex=192"), "query with every filter");
    reset();
    TEST_ASSERT(ms_panel(c, "lib:movies:L1", "browse", on_rows, NULL) == 0 && s_count == 5 &&
                !strcmp(s_rows[2].detail, "Sci Fi") && !strcmp(s_rows[3].detail, "2020s"), "browse panel");
    for (int i = 0; i < 6; i++) ms_item_action(c, "lib:x:y", "years", on_done_cb, NULL);
    TEST_ASSERT(!strcmp(s_msg, "Any year"), "years wrap");
    for (int i = 0; i < 3; i++) ms_item_action(c, "lib:x:y", "rating", on_done_cb, NULL);
    TEST_ASSERT(!strcmp(s_msg, "Any rating"), "rating wraps");
    ms_item_action(c, "lib:x:y", "genre:", on_done_cb, NULL);
    TEST_ASSERT(!strcmp(s_msg, "Any genre"), "genre cleared");
    for (int i = 0; i < 3; i++) ms_item_action(c, "lib:x:y", "sort", on_done_cb, NULL);
    for (int i = 0; i < 3; i++) ms_item_action(c, "lib:x:y", "filter", on_done_cb, NULL);
    TEST_ASSERT(!strcmp(s_msg, "Showing Everything"), "filter wraps");

    reset();
    TEST_ASSERT(ms_list_catalog(c, "lib:music:L3", 0, on_items, NULL) == 0 && pump() && last_has("IncludeItemTypes=MusicAlbum"), "music");
    reset();
    TEST_ASSERT(ms_list_catalog(c, "lib:livetv:L4", 0, on_items, NULL) == 0 && pump() && last_has("GET /emby/LiveTv/Channels?"), "live tv");
    reset();
    TEST_ASSERT(ms_list_catalog(c, "lib:folder:L6", 0, on_items, NULL) == 0 && pump() && last_has("ParentId=L6&SortBy"), "plain library");
    TEST_ASSERT(ms_list_catalog(c, "lib:broken", 0, on_items, NULL) == -1, "library id without a type");

    reset();
    TEST_ASSERT(ms_list_catalog(c, "v:resume", 0, on_items, NULL) == 0 && pump() && s_ok && last_has("/Items/Resume?MediaTypes=Video"), "resume");
    reset();
    TEST_ASSERT(ms_list_catalog(c, "v:nextup", 1, on_items, NULL) == 0 && pump() && last_has("/Shows/NextUp?UserId=u1&StartIndex=96"), "next up page 2");
    reset();
    TEST_ASSERT(ms_list_catalog(c, "v:latest", 0, on_items, NULL) == 0 && pump() && s_ok && s_count == 2, "latest (bare array)");
    TEST_ASSERT(ms_list_catalog(c, "v:latest", 1, on_items, NULL) == -1, "latest has one page");
    reset();
    TEST_ASSERT(ms_list_catalog(c, "v:favs", 0, on_items, NULL) == 0 && pump() && last_has("Filters=IsFavorite&Recursive=true"), "favourites");
    reset();
    TEST_ASSERT(ms_list_catalog(c, "sim:i:m1", 0, on_items, NULL) == 0 && pump() && last_has("/Items/m1/Similar?"), "similar");
    reset();
    TEST_ASSERT(ms_list_catalog(c, "ser:S1", 0, on_items, NULL) == 0 && pump() && last_has("/Shows/S1/Seasons?"), "seasons");
    reset();
    TEST_ASSERT(ms_list_catalog(c, "sea:S1:se1", 0, on_items, NULL) == 0 && pump() && s_count == 2, "episodes");
    TEST_ASSERT(!strcmp(s_items[0].subtitle, "Episode 1 \xC2\xB7 41m") && !strcmp(s_items[1].subtitle, "Episode 2"), "episode subtitles in a season");
    TEST_ASSERT(ms_list_catalog(c, "sea:nocolon", 0, on_items, NULL) == -1, "season id without a series");
    reset();
    TEST_ASSERT(ms_list_catalog(c, "fol:f1", 0, on_items, NULL) == 0 && pump() && last_has("ParentId=f1&SortBy=ParentIndexNumber"), "folder");
    TEST_ASSERT(ms_list_catalog(c, "zzz:1", 0, on_items, NULL) == -1, "unknown id");

    reset();
    TEST_ASSERT(ms_search(c, "the thing", 1, on_items, NULL) == 0 && pump() && last_has("SearchTerm=the%20thing&Recursive=true") &&
                last_has("StartIndex=96"), "search");
    TEST_ASSERT(ms_search(c, "", 0, on_items, NULL) == -1, "empty search");

    reset();
    TEST_ASSERT(ms_list_catalog(c, "sim:EXPIRED", 0, on_items, NULL) == 0 && pump() && !s_ok, "rejected session");
    TEST_ASSERT(!ms_is_signed_in(c) && ms_needs_sign_in(c), "a 401 drops the session");
    TEST_ASSERT(ms_list_catalog(c, "", 0, on_items, NULL) == -1 && ms_search(c, "x", 0, on_items, NULL) == -1, "signed out lists nothing");
    TEST_PASS();
}

static void emby_items_and_play(void)
{
    ms_client_t *c = ms_client(MS_EMBY);

    TEST_START("Emby: actions, panels, segments, next, versions");

    reset();
    TEST_ASSERT(ms_sign_in(c, "bob", "pw", on_auth, NULL) == 0 && pump() && s_ok, "signed in again");

    reset();
    TEST_ASSERT(ms_item_action(c, "i:m1", "played", on_done_cb, NULL) == 0 && pump() && s_ok, "mark played");
    TEST_ASSERT(last_has("POST /emby/Users/u1/PlayedItems/m1 "), "played request");
    reset();
    TEST_ASSERT(ms_item_action(c, "sea:S1:se1", "unplayed", on_done_cb, NULL) == 0 && pump() && s_ok && last_has("DELETE /emby/Users/u1/PlayedItems/se1 "), "unplayed season");
    reset();
    TEST_ASSERT(ms_item_action(c, "i:m1", "fav", on_done_cb, NULL) == 0 && pump() && !s_ok, "favourite refused by the server");
    TEST_ASSERT(ms_item_action(c, "v:resume", "fav", on_done_cb, NULL) == -1, "virtual rows have no actions");
    TEST_ASSERT(ms_item_action(c, "lib:movies:L1", "fav", on_done_cb, NULL) == -1, "libraries have no actions");
    TEST_ASSERT(ms_item_action(c, "i:m1", "explode", on_done_cb, NULL) == -1, "unknown action");
    TEST_ASSERT(ms_item_action(c, "i:", "fav", on_done_cb, NULL) == -1, "empty id");
    reset();
    TEST_ASSERT(ms_item_action(c, "i:m1", "transcode", on_done_cb, NULL) == 0 && strstr(s_msg, "always"), "transcode on");
    TEST_ASSERT(ms_item_action(c, "i:m1", "transcode", on_done_cb, NULL) == 0 && strstr(s_msg, "only when"), "transcode off");

    reset();
    TEST_ASSERT(ms_panel(c, "i:m1", "details", on_rows, NULL) == 0 && pump() && s_ok, "details panel");
    TEST_ASSERT(s_count == 7 && !strcmp(s_rows[0].title, "Tagline") && !strcmp(s_rows[1].detail, "7.5/10 viewers \xC2\xB7 88% critics \xC2\xB7 PG"), "rating row");
    TEST_ASSERT(!strcmp(s_rows[2].detail, "Drama, War") && !strcmp(s_rows[3].detail, "A, B") && !strcmp(s_rows[4].detail, "Dir One, Dir Two"), "genres, studios, directors");
    TEST_ASSERT(!strcmp(s_rows[5].title, "Star") && !strcmp(s_rows[5].group, "cast") && strstr(s_rows[5].art_url, "/Items/pp1/Images/Primary"), "cast with a headshot");
    TEST_ASSERT(!strcmp(s_rows[6].title, "Extra") && !s_rows[6].art_url[0], "cast without one");
    reset();
    TEST_ASSERT(ms_panel(c, "lib:movies:L1", "genres", on_rows, NULL) == 0 && pump() && s_ok && s_count == 3 &&
                !strcmp(s_rows[0].id, "genre:") && !strcmp(s_rows[2].id, "genre:Drama") && last_has("ParentId=L1"), "genres panel");
    TEST_ASSERT(ms_panel(c, "i:m1", "nope", on_rows, NULL) == -1 && ms_panel(c, "i:m1", NULL, on_rows, NULL) == -1, "unknown panel");

    reset();
    TEST_ASSERT(ms_segments(c, "i:ep1", on_segs, NULL) == 0 && pump() && s_ok && s_count == 2, "chapter markers");
    TEST_ASSERT(s_segs[0].kind == EVO_SEGMENT_INTRO && s_segs[0].start_sec == 10 && s_segs[0].end_sec == 70, "intro");
    TEST_ASSERT(s_segs[1].kind == EVO_SEGMENT_OUTRO && s_segs[1].start_sec == 1300 && s_segs[1].end_sec > 1e8, "credits");
    TEST_ASSERT(ms_segments(c, "ser:S1", on_segs, NULL) == -1, "only playable items");

    reset();
    TEST_ASSERT(ms_next_item(c, "i:ep1", on_next, NULL) == 0 && pump() && s_ok, "next episode");
    TEST_ASSERT(!strcmp(s_id, "i:ep2") && !strcmp(s_title, "S1 E2 \xC2\xB7 Two") && last_has("StartItemId=ep1&Limit=2"), "next is ep2");
    reset();
    TEST_ASSERT(ms_next_item(c, "i:ep2", on_next, NULL) == 0 && pump() && !s_ok, "last episode has no next");
    reset();
    TEST_ASSERT(ms_next_item(c, "i:m1", on_next, NULL) == 0 && pump() && !s_ok, "a movie has no next");
    TEST_ASSERT(ms_next_item(c, "ser:S1", on_next, NULL) == -1, "next needs an item");

    /* Versions. */
    reset();
    TEST_ASSERT(ms_resolve(c, "i:m1", on_resolve, NULL) == 0 && pump() && s_ok, "resolve");
    TEST_ASSERT(s_count == 8 && s_ch[7].fallback && strstr(s_ch[7].url, "/master.m3u8?MediaSourceId=src1&DeviceId=") &&
                strstr(s_ch[7].url, "&PlaySessionId=ps1"), "seven versions and a transcode last");
    TEST_ASSERT(!strcmp(s_ch[0].label, "Show s01e08") && strstr(s_ch[0].url, "MediaSourceId=src1&PlaySessionId=ps1&api_key=tokE"), "AIOStreams label");
    TEST_ASSERT(strstr(s_ch[0].facts, "Quality\t4K\n") && strstr(s_ch[0].facts, "Source\tWeb-dl\n") &&
                strstr(s_ch[0].facts, "Rating\t5 of 5\n") && strstr(s_ch[0].facts, "Video and audio\tHEVC SDR DD+ 5.1\n") &&
                strstr(s_ch[0].facts, "Size\t6.28 / 45 GB\n") && strstr(s_ch[0].facts, "Bitrate\t") && strstr(s_ch[0].facts, "15.4 Mbps\n") &&
                strstr(s_ch[0].facts, "Added\t") && strstr(s_ch[0].facts, "1d\n") && strstr(s_ch[0].facts, "Release\t[TB] Indexer \xC2\xB7 Group\n") &&
                strstr(s_ch[0].facts, "Languages\ten \xC2\xB7 sub (en)\n") && strstr(s_ch[0].facts, "Tags\ttag1\n"), "facts");
    TEST_ASSERT(s_ch[0].width == 3840 && !strcmp(s_ch[0].video_codec, "hevc") && !strcmp(s_ch[0].video_range, "Dolby Vision") &&
                !strcmp(s_ch[0].audio_codec, "eac3") && s_ch[0].audio_channels == 6 && !strcmp(s_ch[0].container, "mkv"), "streams");
    TEST_ASSERT(strstr(s_ch[0].sub_url, "/Videos/m1/src1/Subtitles/4/Stream.srt?api_key=tokE"), "English sidecar subtitle");
    TEST_ASSERT(!strcmp(s_ch[1].label, "Plain 1080p") && !strcmp(s_ch[1].video_range, "HDR10+") && !strcmp(s_ch[1].audio_codec, "ac3") &&
                strstr(s_ch[1].sub_url, "/Subtitles/7/"), "second version");
    TEST_ASSERT(!strcmp(s_ch[2].label, "Version 3") && !strcmp(s_ch[2].video_range, "HDR10") && !strcmp(s_ch[2].audio_codec, "dts"), "unnamed version");
    TEST_ASSERT(!strcmp(s_ch[3].video_range, "HLG") && !strcmp(s_ch[4].video_range, "HDR") && !strcmp(s_ch[5].video_range, "SDR") &&
                !strcmp(s_ch[6].video_range, "Dolby Vision"), "video ranges");

    ms_stream_chosen(c, "i:m1", &s_ch[0]);
    ms_report(c, "i:m1", 0, 7200, EVO_PROVIDER_PLAY_START);
    usleep(50 * 1000);
    for (int i = 0; i < 40 && !last_has("/Sessions/Playing "); i++) { evo_net_poll(); usleep(5 * 1000); }
    TEST_ASSERT(last_has("\"MediaSourceId\":\"src1\",\"PlaySessionId\":\"ps1\"") && last_has("\"PlayMethod\":\"DirectPlay\""), "start report");
    ms_report(c, "i:m1", 60, 7200, EVO_PROVIDER_PLAY_UPDATE);
    for (int i = 0; i < 40 && !last_has("/Progress "); i++) { evo_net_poll(); usleep(5 * 1000); }
    TEST_ASSERT(last_has("\"PositionTicks\":600000000") && last_has("\"EventName\":\"TimeUpdate\""), "progress report");
    ms_report(c, "i:m1", 61, 7200, EVO_PROVIDER_PLAY_STOP);
    for (int i = 0; i < 40 && !last_has("/Stopped "); i++) { evo_net_poll(); usleep(5 * 1000); }
    TEST_ASSERT(last_has("\"PositionTicks\":610000000}"), "stop report");
    ms_report(c, "ser:S1", 1, 2, EVO_PROVIDER_PLAY_START);   /* not playable: nothing sent */

    /* The transcode choice reports as a transcode. */
    ms_stream_chosen(c, "i:m1", &s_ch[7]);
    ms_report(c, "i:m1", 0, 7200, EVO_PROVIDER_PLAY_START);
    for (int i = 0; i < 40 && !last_has("\"Transcode\""); i++) { evo_net_poll(); usleep(5 * 1000); }
    TEST_ASSERT(last_has("\"PlayMethod\":\"Transcode\""), "transcode report");
    ms_stream_chosen(c, "i:m1", NULL);

    /* Transcode always: it comes first and is a real pick. */
    ms_item_action(c, "i:m1", "transcode", on_done_cb, NULL);
    reset();
    TEST_ASSERT(ms_resolve(c, "i:m1", on_resolve, NULL) == 0 && pump() && s_count == 8 && !s_ch[0].fallback &&
                strstr(s_ch[0].url, "master.m3u8"), "transcode first");
    ms_item_action(c, "i:m1", "transcode", on_done_cb, NULL);

    reset();
    TEST_ASSERT(ms_resolve(c, "i:bad", on_resolve, NULL) == 0 && pump() && s_count == 1 && !strcmp(s_ch[0].label, "Direct") &&
                strstr(s_ch[0].url, "/Videos/bad/stream?Static=true&api_key=tokE"), "no PlaybackInfo: direct stream");
    reset();
    TEST_ASSERT(ms_resolve(c, "a:au1", on_resolve, NULL) == 0 && s_done && strstr(s_ch[0].url, "/Audio/au1/"), "a track plays directly");
    reset();
    TEST_ASSERT(ms_resolve(c, "tv:ch1", on_resolve, NULL) == 0 && pump() && s_ok && s_ch[0].is_live, "live channel");
    TEST_ASSERT(strstr(s_ch[0].url, "/emby/videos/ch1/live.m3u8?x=1&api_key=tokE") && !strstr(s_ch[0].url, "/emby/emby/"), "live url");
    reset();
    TEST_ASSERT(ms_resolve(c, "tv:dead", on_resolve, NULL) == 0 && pump() && !s_ok, "dead channel");
    TEST_ASSERT(ms_resolve(c, "ser:S1", on_resolve, NULL) == -1, "a series does not resolve");
    TEST_ASSERT(ms_parse_sources(c, "i:m1", NULL, s_ch, 4) == 0 && ms_parse_sources(c, "i:m1", "{}", s_ch, 0) == 0, "parse edges");

    emby_disconnect();
    TEST_ASSERT(!ms_is_signed_in(c), "disconnect");
    TEST_PASS();
}

static void jellyfin_flow(int port)
{
    ms_client_t *c = ms_client(MS_JELLYFIN);
    char src[64];
    int qc;

    TEST_START("Jellyfin: Quick Connect, segments, actions, subtitles");

    snprintf(src, sizeof src, "http://127.0.0.1:%d/", port);
    TEST_ASSERT(ms_set_source(c, src) == 0 && !ms_config(c)->path[0], "source without a path");
    TEST_ASSERT(ms_qc_poll(c, on_qc, NULL) == -1, "no code yet");
    TEST_ASSERT(ms_qc_start(ms_client(MS_EMBY), on_qc_code, NULL) == -1, "Emby has no Quick Connect");

    reset();
    TEST_ASSERT(ms_qc_start(c, on_qc_code, NULL) == 0 && pump() && s_ok && !strcmp(s_msg, "123456"), "code shown");
    TEST_ASSERT(last_has("POST /QuickConnect/Initiate ") && last_has("Authorization: MediaBrowser") && last_has("\r\n\r\n{}"), "empty POST carries {}");
    qc = 0;
    for (int i = 0; i < s_nroutes; i++) if (!strcmp(s_routes[i].path, "/QuickConnect/Connect")) qc = i;
    reset();
    TEST_ASSERT(ms_qc_poll(c, on_qc, NULL) == 0 && pump() && s_state == 0, "not approved yet");
    reroute(qc, 200, "{\"Authenticated\":true}");
    reset();
    TEST_ASSERT(ms_qc_poll(c, on_qc, NULL) == 0 && pump() && s_state == 1, "approved and signed in");
    TEST_ASSERT(ms_is_signed_in(c) && !strcmp(ms_config(c)->username, "carol") && !strcmp(ms_config(c)->token, "tokJ"), "session from Quick Connect");
    TEST_ASSERT(ms_qc_poll(c, on_qc, NULL) == -1, "code used up");

    reset();
    TEST_ASSERT(ms_segments(c, "i:j1", on_segs, NULL) == 0 && pump() && s_ok && s_count == 3, "media segments");
    TEST_ASSERT(s_segs[0].kind == EVO_SEGMENT_INTRO && s_segs[1].kind == EVO_SEGMENT_INTRO && s_segs[2].kind == EVO_SEGMENT_OUTRO &&
                s_segs[2].start_sec == 1200, "intro, recap, outro");

    reset();
    TEST_ASSERT(ms_item_action(c, "i:j1", "unfav", on_done_cb, NULL) == 0 && pump() && s_ok &&
                last_has("DELETE /UserFavoriteItems/j1?userId=uj "), "Jellyfin favourite path");
    TEST_ASSERT(last_has("Token=\"tokJ\""), "token in the Authorization header");

    {
        static const char body[] =
            "{\"MediaSources\":[{\"Id\":\"s\",\"Name\":\"SD | x\",\"MediaStreams\":["
            "{\"Type\":\"Subtitle\",\"Index\":2,\"IsExternal\":true,\"Language\":\"spa\"}]}]}";
        int n = ms_parse_sources(c, "i:j1", body, s_ch, 4);
        TEST_ASSERT(n == 1 && strstr(s_ch[0].sub_url, "/Videos/j1/s/Subtitles/2/0/Stream.srt") && !strcmp(s_ch[0].label, "SD | x"), "Jellyfin subtitle path, short label left alone");
    }

    /* A wrong password, and a reply without a token. */
    reset();
    /* #318: evo_net hands a 401 over with ok=0; it still reads as a wrong password. */
    TEST_ASSERT(ms_sign_in(c, "carol", "bad", on_auth, NULL) == 0 && pump() && !s_ok &&
                !strcmp(s_msg, "Wrong user name or password"), "refused: wrong password");
    for (int i = 0; i < s_nroutes; i++)
        if (!strcmp(s_routes[i].path, "/Users/AuthenticateByName")) reroute(i, 200, "{\"Nope\":1}");
    reset();
    TEST_ASSERT(ms_sign_in(c, "carol", "pw", on_auth, NULL) == 0 && pump() && !s_ok && strstr(s_msg, "does not understand"), "odd reply");
    reset();
    TEST_ASSERT(ms_suggest_user(c, on_name, NULL) == 0 && pump() && s_msg[0] == '\0', "no public users");

    ms_sign_out(c);
    TEST_ASSERT(!ms_is_signed_in(c), "signed out");
    TEST_PASS();
}

/* The provider table's view of both servers: every vtable slot reaches the
 * shared client for its own server (provider_emby.c / provider_jellyfin.c). */
static void vtables(int port)
{
    char src[64];
    const evo_provider_t *e = evo_provider_find("emby");
    const evo_provider_t *j = evo_provider_find("jellyfin");

    TEST_START("Emby/Jellyfin: provider vtables reach their client");
    TEST_ASSERT(e && j && e->init && j->init, "both in the table");

    snprintf(src, sizeof src, "http://127.0.0.1:%d/emby", port);
    TEST_ASSERT(e->set_source(src) == 0 && !strcmp(e->get_source(), src) &&
                !strcmp(e->web_ui_url(), src) && e->is_configured(), "emby source");
    e->sign_out();
    TEST_ASSERT(e->needs_sign_in() && !e->is_signed_in(), "emby signed out");
    reset();
    TEST_ASSERT(e->suggest_user(on_name, NULL) == 0 && pump() && !strcmp(s_msg, "alice"), "emby users");
    reset();
    TEST_ASSERT(e->sign_in("alice", "pw", on_auth, NULL) == 0 && pump() && s_ok && e->is_signed_in(), "emby sign-in");
    TEST_ASSERT(last_has("POST /emby/Users/AuthenticateByName "), "emby auth path");
    TEST_ASSERT(e->init() == 0 && e->is_signed_in(), "emby init reloads the saved session");
    e->shutdown();

    reset();
    TEST_ASSERT(e->list_catalog(NULL, 0, on_items, NULL) == 0 && pump() && s_ok && s_count > 0, "emby catalog");
    reset();
    TEST_ASSERT(e->search("x", 0, on_items, NULL) == 0 && pump() && s_ok, "emby search");
    TEST_ASSERT(last_has("GET /emby/Users/u1/Items?") && last_has("SearchTerm=x"), "emby search request");
    reset();
    TEST_ASSERT(e->resolve("i:m1", on_resolve, NULL) == 0 && pump() && s_ok && s_count > 0, "emby resolve");
    e->stream_chosen("i:m1", &s_ch[0]);
    int before = stub_requests();
    e->report_progress("i:m1", 60, 7200, EVO_PROVIDER_PLAY_UPDATE);
    for (int t = 0; t < 400 && stub_requests() == before; t++) { evo_net_poll(); usleep(5 * 1000); }
    TEST_ASSERT(stub_requests() > before && last_has("POST /emby/Sessions/Playing/Progress "), "emby progress");
    reset();
    TEST_ASSERT(e->item_action("i:m1", "played", on_done_cb, NULL) == 0 && pump() && s_ok, "emby action");
    reset();
    TEST_ASSERT(e->segments("i:ep1", on_segs, NULL) == 0 && pump() && s_ok && s_count == 2, "emby segments");
    reset();
    TEST_ASSERT(e->next_item("i:ep1", on_next, NULL) == 0 && pump() && s_ok, "emby next");
    reset();
    TEST_ASSERT(e->panel("i:m1", "details", on_rows, NULL) == 0 && pump() && s_ok, "emby panel");
    e->sign_out();
    TEST_ASSERT(!e->is_signed_in(), "emby sign out");

    snprintf(src, sizeof src, "http://127.0.0.1:%d", port);
    TEST_ASSERT(j->set_source(src) == 0 && !strcmp(j->get_source(), src) && j->is_configured(), "jellyfin source");
    reset();
    TEST_ASSERT(j->suggest_user(on_name, NULL) == 0 && pump() && !s_msg[0], "jellyfin users");
    reset();
    TEST_ASSERT(j->sign_in("carol", "pw", on_auth, NULL) == 0 && pump() && !s_ok, "jellyfin password refused");
    reset();
    TEST_ASSERT(j->qc_start(on_qc_code, NULL) == 0 && pump() && s_ok && !strcmp(s_msg, "123456"), "jellyfin code");
    reset();
    TEST_ASSERT(j->qc_poll(on_qc, NULL) == 0 && pump() && s_state == 1 && j->is_signed_in() && !j->needs_sign_in(), "jellyfin quick connect");
    TEST_ASSERT(j->init() == 0 && j->is_signed_in(), "jellyfin init");
    j->shutdown();
    reset();
    TEST_ASSERT(j->segments("i:j1", on_segs, NULL) == 0 && pump() && s_ok && s_count == 3, "jellyfin segments");
    reset();
    TEST_ASSERT(j->item_action("i:j1", "fav", on_done_cb, NULL) == 0 && pump() && s_ok &&
                last_has("POST /UserFavoriteItems/j1?userId=uj "), "jellyfin action");
    /* Paths the stub does not serve: each call still reaches the client and answers. */
    reset();
    TEST_ASSERT(j->list_catalog(NULL, 0, on_items, NULL) == 0 && pump(), "jellyfin catalog");
    reset();
    TEST_ASSERT(j->search("x", 0, on_items, NULL) == 0 && pump() && last_has("SearchTerm=x"), "jellyfin search");
    reset();
    /* PlaybackInfo 404: no sources, so the direct stream URL is offered. */
    TEST_ASSERT(j->resolve("i:j1", on_resolve, NULL) == 0 && pump() && s_ok && s_count == 1 &&
                strstr(s_ch[0].url, "/Videos/j1/stream") != NULL, "jellyfin resolve falls back to direct stream");
    j->stream_chosen("i:j1", NULL);
    before = stub_requests();
    j->report_progress("i:j1", 5, 100, EVO_PROVIDER_PLAY_STOP);
    for (int t = 0; t < 400 && stub_requests() == before; t++) { evo_net_poll(); usleep(5 * 1000); }
    TEST_ASSERT(stub_requests() > before && last_has("POST /Sessions/Playing/Stopped "), "jellyfin stop report");
    reset();
    TEST_ASSERT(j->next_item("i:j1", on_next, NULL) == 0 && pump() && !s_ok, "jellyfin next (404)");
    reset();
    TEST_ASSERT(j->panel("i:j1", "details", on_rows, NULL) == 0 && pump(), "jellyfin panel");
    j->sign_out();
    TEST_ASSERT(!j->is_signed_in(), "jellyfin sign out");
    TEST_PASS();
}

void test_cov_emby(void)
{
    int port;

    s_nroutes = 0;
    /* Emby (prefix /emby) */
    route("GET",    "/emby/Users/Public", 200, "[{\"Name\":\"alice\"}]");
    route("POST",   "/emby/Users/AuthenticateByName", 200, "{\"AccessToken\":\"tokE\",\"User\":{\"Id\":\"u1\"}}");
    route("GET",    "/emby/Users/u1/Views", 200, VIEWS);
    route("GET",    "/emby/Users/u1/Items", 200, ITEMS);
    route("GET",    "/emby/Users/u1/Items/Resume", 200, ITEMS);
    route("GET",    "/emby/Users/u1/Items/Latest", 200, "[{\"Id\":\"m9\",\"Type\":\"Movie\",\"Name\":\"New\"},{\"Id\":\"m8\",\"Type\":\"Movie\",\"Name\":\"Newer\"}]");
    route("GET",    "/emby/Users/u1/Items/ep1", 200,
          "{\"Type\":\"Episode\",\"SeriesId\":\"S1\",\"Chapters\":["
          "{\"MarkerType\":\"IntroStart\",\"StartPositionTicks\":100000000},{\"MarkerType\":\"Chapter\",\"StartPositionTicks\":200000000},"
          "{\"MarkerType\":\"IntroEnd\",\"StartPositionTicks\":700000000},{\"MarkerType\":\"CreditsStart\",\"StartPositionTicks\":13000000000}]}");
    route("GET",    "/emby/Users/u1/Items/ep2", 200, "{\"Type\":\"Episode\",\"SeriesId\":\"S1\"}");
    route("GET",    "/emby/Users/u1/Items/m1", 200, "{\"Type\":\"Movie\"}");
    route("GET",    "/emby/Shows/NextUp", 200, ITEMS);
    route("GET",    "/emby/Shows/S1/Seasons", 200, ITEMS);
    route("GET",    "/emby/Shows/S1/Episodes", 200, EPISODES);
    route("GET",    "/emby/Items/m1/Similar", 200, ITEMS);
    route("GET",    "/emby/Items/EXPIRED/Similar", 401, "{}");
    route("GET",    "/emby/LiveTv/Channels", 200, ITEMS);
    route("GET",    "/emby/Items", 200, DETAILS);
    route("GET",    "/emby/Genres", 200, "{\"Items\":[{\"Name\":\"Action\"},{\"Name\":\"Drama\"},{\"Name\":\"\"}]}");
    route(NULL,     "/emby/Users/u1/PlayedItems/*", 200, "{}");
    route(NULL,     "/emby/Users/u1/FavoriteItems/*", 500, "{}");
    route("POST",   "/emby/Items/m1/PlaybackInfo", 200, SOURCES);
    route("POST",   "/emby/Items/ch1/PlaybackInfo", 200, "{\"MediaSources\":[{\"TranscodingUrl\":\"/emby/videos/ch1/live.m3u8?x=1\"}]}");
    route("POST",   "/emby/Items/dead/PlaybackInfo", 200, "{\"MediaSources\":[{}]}");
    route("POST",   "/emby/Sessions/Playing*", 204, "");
    /* Jellyfin (no prefix) */
    route("POST",   "/QuickConnect/Initiate", 200, "{\"Secret\":\"sec\",\"Code\":\"123456\"}");
    route("GET",    "/QuickConnect/Connect", 200, "{\"Authenticated\":false}");
    route("POST",   "/Users/AuthenticateWithQuickConnect", 200, "{\"AccessToken\":\"tokJ\",\"User\":{\"Id\":\"uj\",\"Name\":\"carol\"}}");
    route("POST",   "/Users/AuthenticateByName", 401, "{}");
    route("GET",    "/Users/Public", 200, "[]");
    route("GET",    "/MediaSegments/j1", 200,
          "{\"Items\":[{\"Type\":\"Intro\",\"StartTicks\":0,\"EndTicks\":600000000},"
          "{\"Type\":\"Recap\",\"StartTicks\":600000000,\"EndTicks\":900000000},"
          "{\"Type\":\"Commercial\",\"StartTicks\":1,\"EndTicks\":2},"
          "{\"Type\":\"Outro\",\"StartTicks\":12000000000,\"EndTicks\":13000000000},"
          "{\"Type\":\"Outro\",\"StartTicks\":5,\"EndTicks\":1}]}");
    route(NULL,     "/UserFavoriteItems/*", 200, "{}");

    port = stub_start(s_routes, s_nroutes);
    if (port <= 0) {
        TEST_START("Emby: stub server");
        TEST_FAIL("could not start the stub server");
        return;
    }
    emby_config_and_sign_in(port);
    emby_catalog();
    emby_items_and_play();
    jellyfin_flow(port);
    vtables(port);

    evo_net_shutdown();
    stub_stop();
    ms_set_source(ms_client(MS_EMBY), "");
    ms_set_source(ms_client(MS_JELLYFIN), "");
}
