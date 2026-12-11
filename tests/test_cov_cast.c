/*
 * tests/test_cov_cast.c - the DIAL cast receiver (evo_cast_receiver.c):
 * query and Lounge parsing, the DIAL HTTP routes (driven over a socketpair,
 * no listening socket), Lounge remote tracking and the page watcher's chunk
 * handler, and the YouTube player-response parser down to the DASH MPD it
 * builds. The sidx boxes come from the local stub server
 * (tests/test_http_stub.c).
 *
 * Its helpers are static, so the source is included here (and is not in
 * run_tests.sh's SRCS on its own). The receiver is never started: no SSDP,
 * no Lounge thread, nothing leaves the machine.
 */
#include "../projects/evoplayer/src/evo_cast_receiver.c"
#include "test_http_stub.h"

#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

/* ---- callbacks ---- */

static char s_launch[512];
static int  s_launches, s_stops;

static void on_launch(const char *data, void *ud)
{
    (void)ud;
    s_launches++;
    snprintf(s_launch, sizeof s_launch, "%s", data ? data : "");
}

static void on_stop(void *ud)
{
    (void)ud;
    s_stops++;
}

/* One DIAL request through handle_dial_client; the response lands in out. */
static void dial(const char *req, char *out, size_t cap)
{
    int sv[2];
    size_t n = 0;

    out[0] = '\0';
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return;
    if (req) (void)write(sv[0], req, strlen(req));
    shutdown(sv[0], SHUT_WR);
    handle_dial_client(sv[1], "192.168.0.5", 8765);   /* closes sv[1] */
    for (;;) {
        ssize_t r = read(sv[0], out + n, cap - 1 - n);
        if (r <= 0) break;
        n += (size_t)r;
        if (n >= cap - 1) break;
    }
    out[n] = '\0';
    close(sv[0]);
}

/* ---- parsing helpers ---- */

static void cast_parsing(void)
{
    char out[256], vid[16], t[32];

    TEST_START("Cast: query params, Lounge video ids, escapes");

    TEST_ASSERT(evo_cast_parse_param("a=1&b=hello+w%6Frld&c=%zz", "b", out, sizeof out) && !strcmp(out, "hello world"), "decoded value");
    TEST_ASSERT(evo_cast_parse_param("a=1&b=2", "a", out, sizeof out) && !strcmp(out, "1"), "first key");
    TEST_ASSERT(evo_cast_parse_param("x?v=abc", "v", out, sizeof out) && !strcmp(out, "abc"), "after '?'");
    TEST_ASSERT(evo_cast_parse_param("a=1&c=%zz", "c", out, sizeof out) && !strcmp(out, "%zz"), "bad escape kept");
    TEST_ASSERT(!evo_cast_parse_param("ab=2&xb=3", "b", out, sizeof out) && out[0] == '\0', "key must start a pair");
    TEST_ASSERT(!evo_cast_parse_param(NULL, "b", out, sizeof out), "NULL data");
    TEST_ASSERT(!evo_cast_parse_param("b=1", "b", out, 0), "no room");

    TEST_ASSERT(evo_cast_parse_lounge_video("[\"setPlaylist\",{\"videoId\":\"dQw4w9WgXcQ\",\"currentTime\":\"12.5\"}]",
                                            vid, sizeof vid, t, sizeof t), "plain videoId");
    TEST_ASSERT(!strcmp(vid, "dQw4w9WgXcQ") && !strcmp(t, "12.5"), "id and time");
    TEST_ASSERT(evo_cast_parse_lounge_video("{\\\"videoIds\\\":[\\\"short\\\"],\\\"videoId\\\":\\\"abcdefghijk\\\"}",
                                            vid, sizeof vid, t, sizeof t), "escaped, short id skipped");
    TEST_ASSERT(!strcmp(vid, "abcdefghijk") && t[0] == '\0', "second id, no time");
    TEST_ASSERT(evo_cast_parse_lounge_video("\"videoId\":\"ABCDEFGHIJK\",\"currentTime\":\"123456789012345\"",
                                            vid, sizeof vid, t, 8), "time too long for the buffer");
    TEST_ASSERT(t[0] == '\0', "long time dropped");
    TEST_ASSERT(evo_cast_parse_lounge_video("\"videoId\":\"ABCDEFGHIJK\"", vid, sizeof vid, NULL, 0), "no time buffer");
    TEST_ASSERT(!evo_cast_parse_lounge_video("{\"videoId\":\"\"}", vid, sizeof vid, t, sizeof t), "empty id");
    TEST_ASSERT(!evo_cast_parse_lounge_video("nothing here", vid, sizeof vid, t, sizeof t), "no id");
    TEST_ASSERT(!evo_cast_parse_lounge_video("\"videoId\":\"ABCDEFGHIJK\"", vid, 8, t, sizeof t), "id buffer too small");

    xml_escape("a&b<c>\"d'", out, sizeof out);
    TEST_ASSERT(!strcmp(out, "a&amp;b&lt;c&gt;&quot;d&apos;"), "xml escape");
    xml_escape("&&&&&&", out, 12);
    TEST_ASSERT(strlen(out) < 12, "xml escape stops at the cap");
    url_decode("a%2", out, sizeof out);
    TEST_ASSERT(!strcmp(out, "a%2"), "truncated escape kept");

    TEST_ASSERT(find_case_str("Content-LENGTH: 4", "content-length:") != NULL, "case-insensitive find");
    TEST_ASSERT(find_case_str("abc", "") != NULL && find_case_str("abc", "x") == NULL && find_case_str(NULL, "x") == NULL, "find edges");
    TEST_PASS();
}

static void cast_state(void)
{
    char code[64];

    TEST_START("Cast: name, port, additional data, app state");

    evo_cast_receiver_set_friendly_name("Living <Room>");
    evo_cast_receiver_set_friendly_name("");
    evo_cast_receiver_set_friendly_name(NULL);
    TEST_ASSERT(!strcmp(evo_cast_receiver_friendly_name(), "Living <Room>"), "friendly name");
    TEST_ASSERT(evo_cast_receiver_port() == EVO_CAST_DEFAULT_PORT, "default port");
    TEST_ASSERT(!evo_cast_receiver_is_running(), "not running");

    evo_cast_receiver_clear_additional_data();
    for (int i = 0; i < MAX_ADDITIONAL_DATA + 3; i++) {
        char k[16];
        snprintf(k, sizeof k, "k%d", i);
        evo_cast_receiver_set_additional_data(k, "v");
    }
    TEST_ASSERT(s_add_data_count == MAX_ADDITIONAL_DATA, "capped");
    evo_cast_receiver_set_additional_data("k0", NULL);
    TEST_ASSERT(s_add_data[0].value[0] == '\0', "update in place");
    evo_cast_receiver_set_additional_data("", "x");
    evo_cast_receiver_set_additional_data(NULL, "x");
    TEST_ASSERT(s_add_data_count == MAX_ADDITIONAL_DATA, "empty key ignored");
    evo_cast_receiver_set_app_running(1);
    TEST_ASSERT(evo_cast_receiver_app_is_running() && s_add_data_count == MAX_ADDITIONAL_DATA, "running keeps data");
    evo_cast_receiver_set_app_running(0);
    TEST_ASSERT(!evo_cast_receiver_app_is_running() && s_add_data_count == 0, "stopping clears data");

    parse_and_store_additional_data("screenId=s%201&loungeToken=tok+en&noeq");
    TEST_ASSERT(s_add_data_count == 2 && !strcmp(s_add_data[0].value, "s 1") && !strcmp(s_add_data[1].value, "tok en"), "form body stored");
    parse_and_store_additional_data("");
    parse_and_store_additional_data(NULL);
    evo_cast_receiver_clear_additional_data();

    evo_cast_new_pairing_code(code, sizeof code);
    TEST_ASSERT(strlen(code) == 36 && code[14] == '4', "pairing code is a v4 uuid");
    TEST_ASSERT(evo_cast_register_pairing_code("") == -1 && evo_cast_register_pairing_code(NULL) == -1, "empty code");
    TEST_ASSERT(evo_cast_register_pairing_code("abc") == -1, "no screen yet");

    /* Page watch only arms with the receiver running. */
    evo_cast_page_watch_start("abcdefghijk", "code", "12.5");
    TEST_ASSERT(!strcmp(s_page_time, "12.5") && !evo_cast_page_watch_active(), "time kept, not armed");
    evo_cast_page_watch_start("abcdefghijk", "code", "12s");
    TEST_ASSERT(s_page_time[0] == '\0', "non-numeric time dropped");
    evo_cast_page_watch_start(NULL, NULL, NULL);
    evo_cast_page_watch_stop();
    TEST_ASSERT(!evo_cast_page_watch_active(), "stopped");

    TEST_ASSERT(evo_cast_play_youtube_link(NULL) == -1, "no link");
    TEST_ASSERT(evo_cast_play_youtube_link("not a link") == -1, "no id");
    evo_cast_receiver_set_callbacks(NULL, NULL, NULL);
    TEST_ASSERT(evo_cast_play_youtube_link("https://youtu.be/dQw4w9WgXcQ") == -1, "no cast service");

    TEST_ASSERT(evo_cast_resolve_youtube(NULL, code, sizeof code, NULL, 0) == -1, "NULL id");
    TEST_ASSERT(evo_cast_resolve_youtube("short", code, sizeof code, NULL, 0) == -1, "short id");
    TEST_ASSERT(evo_cast_resolve_youtube("abc!efghijk", code, sizeof code, NULL, 0) == -1, "bad character");
    TEST_ASSERT(evo_cast_resolve_youtube("abcdefghijk", NULL, 0, NULL, 0) == -1, "no output");
    TEST_PASS();
}

/* ---- DIAL routes ---- */

static void cast_dial(void)
{
    static char resp[16384];

    TEST_START("Cast: DIAL routes (device, launch, stop, data, MPD)");
    evo_cast_receiver_set_callbacks(on_launch, on_stop, NULL);
    evo_cast_receiver_set_app_running(0);
    s_launches = s_stops = 0;

    dial("OPTIONS /apps/YouTube HTTP/1.1\r\n\r\n", resp, sizeof resp);
    TEST_ASSERT(strstr(resp, "204 No Content") && strstr(resp, "Access-Control-Allow-Methods"), "CORS preflight");

    dial("GET /ssdp/device-desc.xml HTTP/1.1\r\nHost: x\r\n\r\n", resp, sizeof resp);
    TEST_ASSERT(strstr(resp, "200 OK") && strstr(resp, "Application-URL: http://192.168.0.5:8765/apps/"), "device description");
    TEST_ASSERT(strstr(resp, "<friendlyName>Living &lt;Room&gt;</friendlyName>"), "escaped name");
    dial("GET /dd.xml HTTP/1.1\r\n\r\n", resp, sizeof resp);
    TEST_ASSERT(strstr(resp, "urn:dial-multiscreen-org:device:dial:1"), "short alias");

    dial("GET /apps/YouTube HTTP/1.1\r\n\r\n", resp, sizeof resp);
    TEST_ASSERT(strstr(resp, "<state>stopped</state>") && !strstr(resp, "rel=\"run\""), "stopped status");

    dial("POST /apps/YouTube HTTP/1.1\r\nContent-Length: 28\r\n\r\npairingCode=p1&v=dQw4w9WgXcQ", resp, sizeof resp);
    TEST_ASSERT(strstr(resp, "201 Created") && strstr(resp, "Location: http://192.168.0.5:8765/apps/YouTube/run"), "launch");
    TEST_ASSERT(s_launches == 1 && strstr(s_launch, "v=dQw4w9WgXcQ"), "launch callback");
    dial("POST /apps/YouTube HTTP/1.1\r\ncontent-length: 3\r\n\r\nv=x", resp, sizeof resp);
    TEST_ASSERT(strstr(resp, "200 OK") && s_launches == 2, "second launch is 200");

    dial("POST /apps/YouTube/dial_data HTTP/1.1\r\nContent-Length: 32\r\n\r\nscreenId=a%26b&loungeToken=t%3Ct", resp, sizeof resp);
    TEST_ASSERT(strstr(resp, "\r\n\r\nOK"), "dial_data stored");
    dial("GET /apps/YouTube/ HTTP/1.1\r\n\r\n", resp, sizeof resp);
    TEST_ASSERT(strstr(resp, "<state>running</state>") && strstr(resp, "rel=\"run\""), "running, trailing slash");
    TEST_ASSERT(strstr(resp, "<screenId>a&amp;b</screenId>") && strstr(resp, "<loungeToken>t&lt;t</loungeToken>"), "additional data");

    dial("DELETE /apps/YouTube/run HTTP/1.1\r\n\r\n", resp, sizeof resp);
    TEST_ASSERT(strstr(resp, "200 OK") && s_stops == 1 && !evo_cast_receiver_app_is_running(), "stop");

    /* The Lounge screen fills additionalData when the phone sent none. */
    snprintf(s_screen_id, sizeof s_screen_id, "scr1");
    snprintf(s_lounge_token, sizeof s_lounge_token, "tok1");
    snprintf(s_device_id, sizeof s_device_id, "dev1");
    s_lounge_running = 1;
    dial("GET /apps/YouTube/run HTTP/1.1\r\n\r\n", resp, sizeof resp);
    TEST_ASSERT(strstr(resp, "<state>running</state>") && strstr(resp, "<screenId>scr1</screenId>") &&
                strstr(resp, "<deviceId>dev1</deviceId>") && strstr(resp, "<loungeToken>tok1</loungeToken>"), "Lounge screen data");
    TEST_ASSERT(evo_cast_register_pairing_code("") == -1, "still needs a code");
    s_lounge_running = 0;
    s_screen_id[0] = s_lounge_token[0] = '\0';

    dial("GET /apps/Netflix HTTP/1.1\r\n\r\n", resp, sizeof resp);
    TEST_ASSERT(strstr(resp, "<name>Netflix</name>") && strstr(resp, "stopped"), "other app name");

    dial("GET /cast/v HTTP/1.1\r\n\r\n", resp, sizeof resp);
    TEST_ASSERT(strstr(resp, "404"), "no video url yet");
    dial("GET /cast/stream.mpd HTTP/1.1\r\n\r\n", resp, sizeof resp);
    TEST_ASSERT(strstr(resp, "404"), "no MPD yet");

    evo_cast_receiver_set_stream_mpd("<MPD/>", "Title A");
    dial("GET /apps/YouTube/stream.mpd HTTP/1.1\r\n\r\n", resp, sizeof resp);
    TEST_ASSERT(strstr(resp, "application/dash+xml") && strstr(resp, "Content-Length: 6") && strstr(resp, "\r\n\r\n<MPD/>"), "MPD served");
    TEST_ASSERT(!strcmp(evo_cast_receiver_stream_title(), "Title A"), "title");
    evo_cast_receiver_set_direct_stream("http://x/v.mp4", "");
    TEST_ASSERT(s_dash_mpd == NULL && !strcmp(s_direct_media_url, "http://x/v.mp4") &&
                !strcmp(evo_cast_receiver_stream_title(), "Title A"), "direct stream drops the MPD");
    evo_cast_receiver_set_direct_stream(NULL, NULL);
    TEST_ASSERT(s_direct_media_url[0] == '\0', "direct stream cleared");
    evo_cast_receiver_set_stream_mpd(NULL, NULL);

    dial("POST /cast/url HTTP/1.1\r\nContent-Length: 28\r\n\r\nhttps://youtu.be/dQw4w9WgXcQ", resp, sizeof resp);
    TEST_ASSERT(strstr(resp, "202 Accepted") && !strcmp(s_launch, "v=dQw4w9WgXcQ&full=1"), "posted link plays in full");
    dial("POST /cast/url HTTP/1.1\r\nContent-Length: 5\r\n\r\nhello", resp, sizeof resp);
    TEST_ASSERT(strstr(resp, "400 Bad Request"), "posted junk");

    dial("GET /nowhere HTTP/1.1\r\n\r\n", resp, sizeof resp);
    TEST_ASSERT(strstr(resp, "404 Not Found"), "unknown route");
    dial("PUT /apps/YouTube/run HTTP/1.1\r\n\r\n", resp, sizeof resp);
    TEST_ASSERT(strstr(resp, "404 Not Found"), "unknown method under /apps");
    dial("GET /incomplete HTTP/1.1\r\n", resp, sizeof resp);
    TEST_ASSERT(resp[0] == '\0', "no head end: closed without a reply");
    TEST_PASS();
}

/* ---- Lounge chunks ---- */

static void cast_lounge(void)
{
    char chunk[512], id[64];

    TEST_START("Cast: Lounge ids, remotes, page watcher events");

    TEST_ASSERT(lounge_max_aid("[[5,[\"noop\"]],[12,[\"x\"]],[7,[\"y\"]]]", 3) == 12, "highest aid");
    TEST_ASSERT(lounge_max_aid("[[2,[\"noop\"]]]", 9) == 9, "keeps a higher current");
    TEST_ASSERT(lounge_msg_id("[\"remoteConnected\",{\"id\":\"r1\",\"x\":1}]", id, sizeof id) && !strcmp(id, "r1"), "msg id");
    TEST_ASSERT(!lounge_msg_id("[\"x\",{\"a\":1}],[\"y\",{\"id\":\"late\"}]", id, sizeof id), "id past the message end");

    (void)evo_cast_take_events();
    s_remote_count = 0;
    snprintf(chunk, sizeof chunk,
             "[[5,[\"remoteConnected\",{\"device\":\"{\\\"id\\\":\\\"zz\\\"}\",\"id\":\"r1\"}]],"
             "[6,[\"remoteConnected\",{\"id\":\"r2\"}]],[7,[\"remoteConnected\",{\"id\":\"r1\"}]]]");
    track_remotes(chunk);
    TEST_ASSERT(s_remote_count == 2, "two distinct remotes");
    track_remotes("[[8,[\"remoteDisconnected\",{\"id\":\"r1\"}]]]");
    TEST_ASSERT(s_remote_count == 1 && evo_cast_take_events() == 0, "one left, no event");
    track_remotes("[[9,[\"remoteDisconnected\",{\"id\":\"r2\"}]]]");
    TEST_ASSERT(s_remote_count == 0 && evo_cast_take_events() == EVO_CAST_EV_PHONE_LEFT, "last remote left");
    track_remotes("[[10,[\"remoteDisconnected\",{\"x\":1}]]]");
    TEST_ASSERT(evo_cast_take_events() == EVO_CAST_EV_PHONE_LEFT, "unknown remote, none left");
    screen_on_chunk(chunk);   /* no OpenSSL on the host: a no-op */

    /* Page watcher: the cast video plays, then another one starts. */
    snprintf(s_page_video, sizeof s_page_video, "abcdefghijk");
    s_page_seen = 0;
    s_page_aid = 0;
    snprintf(chunk, sizeof chunk, "[[3,[\"nowPlaying\",{\"videoId\":\"abcdefghijk\",\"state\":\"1\"}]]]");
    page_on_chunk(chunk);
    TEST_ASSERT(s_page_seen && s_page_aid == 3 && evo_cast_take_events() == 0, "cast video seen");
    page_on_chunk(chunk);
    TEST_ASSERT(s_page_seen, "seen again");
    snprintf(chunk, sizeof chunk, "[[4,[\"nowPlaying\",{\"videoId\":\"zzzzzzzzzzz\"}]]]");
    page_on_chunk(chunk);
    TEST_ASSERT(!s_page_seen && evo_cast_take_events() == EVO_CAST_EV_PAGE_ENDED, "autoplay moved on");
    snprintf(chunk, sizeof chunk, "[[5,[\"nowPlaying\",{}]]]");
    page_on_chunk(chunk);
    TEST_ASSERT(evo_cast_take_events() == 0, "nothing seen, nothing ends");

    /* Then the state-0 form of the end. */
    snprintf(chunk, sizeof chunk, "[[6,[\"nowPlaying\",{\"videoId\":\"abcdefghijk\"}]],"
                                  "[7,[\"onStateChange\",{\"state\":\"1\"}]]]");
    page_on_chunk(chunk);
    TEST_ASSERT(s_page_seen && evo_cast_take_events() == 0, "playing");
    snprintf(chunk, sizeof chunk, "[[8,[\"onStateChange\",{\"currentTime\":\"9\",\"state\":\"0\"}]]]");
    page_on_chunk(chunk);
    TEST_ASSERT(!s_page_seen && evo_cast_take_events() == EVO_CAST_EV_PAGE_ENDED && s_page_aid == 8, "state 0 ends it");
    page_on_chunk(chunk);
    TEST_ASSERT(evo_cast_take_events() == 0, "ended once");
    TEST_PASS();
}

/* ---- YouTube player response ---- */

static void put32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);  p[3] = (unsigned char)v;
}

/* A sidx box with two references (1000 and 2000 bytes, 5000 ticks each). */
static size_t make_sidx(unsigned char *b, int version)
{
    size_t pos;
    memset(b, 0, 128);
    memcpy(b + 4, "sidx", 4);
    b[8] = (unsigned char)version;
    put32(b + 12, 1);          /* reference_ID */
    put32(b + 16, 1000);       /* timescale */
    pos = version == 0 ? 28 : 36;   /* after earliest_pts + first_offset */
    b[pos + 3] = 2;            /* reference_count */
    pos += 4;
    put32(b + pos, 1000); put32(b + pos + 4, 5000); pos += 12;
    put32(b + pos, 2000); put32(b + pos + 4, 5000); pos += 12;
    put32(b, (uint32_t)pos);
    return pos;
}

static unsigned char s_sidx_v[256], s_sidx_a[256];
static char s_resp_v[512], s_resp_a[512];
static stub_route s_cast_routes[3];

static size_t make_resp(char *out, const unsigned char *box, size_t n)
{
    int h = snprintf(out, 128, "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n\r\n", n);
    memcpy(out + h, box, n);
    return (size_t)h + n;
}

static int parse_json(const char *json, char *url, size_t ucap, char *title, size_t tcap)
{
    cJSON *root = cJSON_Parse(json);
    int rc;
    if (!root) return -2;
    url[0] = '\0';
    if (title) title[0] = '\0';
    rc = parse_innertube_streams(root, "abcdefghijk", url, ucap, title, tcap);
    cJSON_Delete(root);
    return rc;
}

static void cast_innertube(void)
{
    char url[512], title[128], json[4096], mpd_resp[8192];
    char codec[64];
    uint64_t s = 0, e = 0;
    int port;

    TEST_START("Cast: YouTube streams -> HLS, DASH MPD, progressive");

    extract_codec_from_mime("video/mp4; codecs=\"avc1.4d401f\"", codec, sizeof codec, "x");
    TEST_ASSERT(!strcmp(codec, "avc1.4d401f"), "codec from mime");
    extract_codec_from_mime("video/mp4", codec, sizeof codec, "fallback");
    TEST_ASSERT(!strcmp(codec, "fallback"), "fallback codec");
    extract_codec_from_mime(NULL, codec, sizeof codec, NULL);
    TEST_ASSERT(codec[0] == '\0', "no fallback");
    extract_codec_from_mime("codecs=\"averyveryverylongcodecname\"", codec, 8, "f");
    TEST_ASSERT(!strcmp(codec, "f"), "codec too long for the buffer");

    {
        cJSON *o = cJSON_Parse("{\"start\":\"10\",\"end\":\"20\"}");
        TEST_ASSERT(parse_range_obj(o, &s, &e) == 0 && s == 10 && e == 20, "string range");
        cJSON_Delete(o);
        o = cJSON_Parse("{\"start\":30,\"end\":40}");
        TEST_ASSERT(parse_range_obj(o, &s, &e) == 0 && s == 30 && e == 40, "number range");
        cJSON_Delete(o);
        o = cJSON_Parse("{\"start\":50,\"end\":40}");
        TEST_ASSERT(parse_range_obj(o, &s, &e) == -1, "backwards range");
        cJSON_Delete(o);
        o = cJSON_Parse("{\"start\":1}");
        TEST_ASSERT(parse_range_obj(o, &s, &e) == -1 && parse_range_obj(NULL, &s, &e) == -1, "missing end");
        cJSON_Delete(o);
    }

    TEST_ASSERT(parse_json("{\"playabilityStatus\":{\"status\":\"LOGIN_REQUIRED\",\"reason\":\"Sign in\"}}",
                           url, sizeof url, title, sizeof title) == -1, "not playable");
    TEST_ASSERT(parse_json("{\"playabilityStatus\":{\"status\":\"OK\"},\"videoDetails\":{\"title\":\"Song\",\"lengthSeconds\":\"0\"}}",
                           url, sizeof url, title, sizeof title) == -1 && !strcmp(title, "Song"), "no streams, title kept");
    TEST_ASSERT(parse_json("{\"streamingData\":{\"hlsManifestUrl\":\"http://h/live.m3u8\"}}",
                           url, sizeof url, title, sizeof title) == 0, "live HLS");
    TEST_ASSERT(!strcmp(url, "http://h/live.m3u8") && !strcmp(s_direct_media_url, url) && !strcmp(title, "YouTube Video"), "HLS url and default title");
    TEST_ASSERT(parse_json("{\"streamingData\":{}}", url, sizeof url, NULL, 0) == -1, "nothing at all");
    {
        cJSON *root = cJSON_Parse("{}");
        TEST_ASSERT(parse_innertube_streams(root, NULL, url, sizeof url, NULL, 0) == -1, "no id");
        cJSON_Delete(root);
    }

    /* sidx boxes served locally: video is version 0, audio version 1. */
    {
        size_t nv = make_sidx(s_sidx_v, 0), na = make_sidx(s_sidx_a, 1);
        s_cast_routes[0] = (stub_route){ "GET", "/v", s_resp_v, make_resp(s_resp_v, s_sidx_v, nv), 0 };
        s_cast_routes[1] = (stub_route){ "GET", "/a", s_resp_a, make_resp(s_resp_a, s_sidx_a, na), 0 };
        s_cast_routes[2] = (stub_route){ "GET", "/short", "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nabcd", 0, 0 };
    }
    port = stub_start(s_cast_routes, 3);
    TEST_ASSERT(port > 0, "stub server");

    snprintf(json, sizeof json,
        "{\"playabilityStatus\":{\"status\":\"OK\"},"
        "\"videoDetails\":{\"title\":\"Big Film\",\"lengthSeconds\":\"212\"},"
        "\"streamingData\":{\"adaptiveFormats\":["
        "{\"mimeType\":\"video/mp4; codecs=\\\"avc1.640028\\\"\",\"height\":1080,\"bitrate\":4000000},"
        "{\"url\":\"http://x/noidx\",\"mimeType\":\"video/mp4; codecs=\\\"avc1.640028\\\"\",\"height\":1440,\"initRange\":{\"start\":\"0\",\"end\":\"1\"}},"
        "{\"url\":\"http://x/vp9\",\"mimeType\":\"video/webm; codecs=\\\"vp9\\\"\",\"height\":2160,"
        " \"initRange\":{\"start\":\"0\",\"end\":\"1\"},\"indexRange\":{\"start\":\"2\",\"end\":\"3\"}},"
        "{\"url\":\"http://x/8k\",\"mimeType\":\"video/mp4; codecs=\\\"av01.0.16M.08\\\"\",\"height\":4320,"
        " \"initRange\":{\"start\":\"0\",\"end\":\"1\"},\"indexRange\":{\"start\":\"2\",\"end\":\"3\"}},"
        "{\"url\":\"http://x/hevc\",\"mimeType\":\"video/mp4; codecs=\\\"hev1\\\"\",\"height\":1080,"
        " \"initRange\":{\"start\":\"0\",\"end\":\"1\"},\"indexRange\":{\"start\":\"2\",\"end\":\"3\"}},"
        "{\"url\":\"http://x/av1-1080\",\"mimeType\":\"video/mp4; codecs=\\\"av01.0.08M.08\\\"\",\"height\":1080,\"bitrate\":9000000,"
        " \"initRange\":{\"start\":\"0\",\"end\":\"1\"},\"indexRange\":{\"start\":\"2\",\"end\":\"3\"}},"
        "{\"url\":\"http://127.0.0.1:%d/v\",\"mimeType\":\"video/mp4; codecs=\\\"avc1.640028\\\"\",\"height\":1080,\"width\":1920,\"bitrate\":4000000,"
        " \"initRange\":{\"start\":\"0\",\"end\":\"699\"},\"indexRange\":{\"start\":\"700\",\"end\":\"899\"}},"
        "{\"url\":\"http://x/avc-low\",\"mimeType\":\"video/mp4; codecs=\\\"avc1.4d401f\\\"\",\"height\":1080,\"bitrate\":1000000,"
        " \"initRange\":{\"start\":\"0\",\"end\":\"1\"},\"indexRange\":{\"start\":\"2\",\"end\":\"3\"}},"
        "{\"url\":\"http://x/a-low\",\"mimeType\":\"audio/mp4; codecs=\\\"mp4a.40.5\\\"\",\"bitrate\":48000,"
        " \"initRange\":{\"start\":\"0\",\"end\":\"1\"},\"indexRange\":{\"start\":\"2\",\"end\":\"3\"}},"
        "{\"url\":\"http://127.0.0.1:%d/a\",\"mimeType\":\"audio/mp4; codecs=\\\"mp4a.40.2\\\"\",\"bitrate\":128000,\"audioSampleRate\":\"48000\","
        " \"initRange\":{\"start\":\"0\",\"end\":\"599\"},\"indexRange\":{\"start\":\"600\",\"end\":\"799\"}},"
        "{\"url\":\"http://x/opus\",\"mimeType\":\"audio/webm; codecs=\\\"opus\\\"\",\"bitrate\":160000,"
        " \"initRange\":{\"start\":\"0\",\"end\":\"1\"},\"indexRange\":{\"start\":\"2\",\"end\":\"3\"}}"
        "]}}", port, port);
    TEST_ASSERT(parse_json(json, url, sizeof url, title, sizeof title) == 0, "DASH resolved");
    {
        char want[128];
        snprintf(want, sizeof want, "http://127.0.0.1:%d/apps/YouTube/stream.mpd", EVO_CAST_DEFAULT_PORT);
        TEST_ASSERT(!strcmp(url, want), "local MPD url");
    }
    TEST_ASSERT(!strcmp(title, "Big Film") && !strcmp(evo_cast_receiver_stream_title(), "Big Film"), "title");
    TEST_ASSERT(s_dash_mpd != NULL, "MPD stored");
    TEST_ASSERT(strstr(s_dash_mpd, "mediaPresentationDuration=\"PT212.000S\""), "duration");
    TEST_ASSERT(strstr(s_dash_mpd, "codecs=\"avc1.640028\"") && strstr(s_dash_mpd, "width=\"1920\" height=\"1080\""), "H.264 wins at 1080p");
    TEST_ASSERT(strstr(s_dash_mpd, "<SegmentList timescale=\"1000\" duration=\"5000\">"), "segment duration");
    TEST_ASSERT(strstr(s_dash_mpd, "<SegmentURL mediaRange=\"900-1899\"/>") &&
                strstr(s_dash_mpd, "<SegmentURL mediaRange=\"1900-3899\"/>"), "video segments after the index");
    TEST_ASSERT(strstr(s_dash_mpd, "<SegmentURL mediaRange=\"800-1799\"/>"), "audio segments (sidx v1)");
    TEST_ASSERT(strstr(s_dash_mpd, "<Initialization range=\"0-699\"/>") &&
                strstr(s_dash_mpd, "audioSamplingRate=\"48000\"") && strstr(s_dash_mpd, "codecs=\"mp4a.40.2\""), "audio set");
    TEST_ASSERT(strstr(s_dash_mpd, "/cast/v</BaseURL>") && strstr(s_dash_mpd, "/cast/a</BaseURL>"), "local BaseURLs");

    /* The DIAL server redirects the local segment URLs to the real ones. */
    dial("GET /cast/v HTTP/1.1\r\n\r\n", mpd_resp, sizeof mpd_resp);
    {
        char want[128];
        snprintf(want, sizeof want, "Location: http://127.0.0.1:%d/v\r\n", port);
        TEST_ASSERT(strstr(mpd_resp, "302 Found") && strstr(mpd_resp, want), "video redirect");
    }
    dial("GET /cast/a HTTP/1.1\r\n\r\n", mpd_resp, sizeof mpd_resp);
    TEST_ASSERT(strstr(mpd_resp, "302 Found") && strstr(mpd_resp, "/a\r\n"), "audio redirect");
    dial("GET /cast/stream.mpd HTTP/1.1\r\n\r\n", mpd_resp, sizeof mpd_resp);
    TEST_ASSERT(strstr(mpd_resp, "application/dash+xml") && strstr(mpd_resp, "<MPD "), "MPD over DIAL");

    /* sidx unreachable or bad: fall back to the tallest progressive format. */
    snprintf(json, sizeof json,
        "{\"videoDetails\":{\"lengthSeconds\":95},\"streamingData\":{\"adaptiveFormats\":["
        "{\"url\":\"http://127.0.0.1:%d/short\",\"mimeType\":\"video/mp4; codecs=\\\"avc1\\\"\",\"height\":720,"
        " \"initRange\":{\"start\":\"0\",\"end\":\"1\"},\"indexRange\":{\"start\":\"2\",\"end\":\"3\"}},"
        "{\"url\":\"http://127.0.0.1:%d/nothing\",\"mimeType\":\"audio/mp4\",\"bitrate\":1,"
        " \"initRange\":{\"start\":\"0\",\"end\":\"1\"},\"indexRange\":{\"start\":\"2\",\"end\":\"3\"}}],"
        "\"formats\":[{\"url\":\"http://x/360.mp4\",\"height\":360},{\"height\":1080},"
        "{\"url\":\"http://x/720.mp4\",\"height\":720},{\"url\":\"http://x/240.mp4\",\"height\":240}]}}",
        port, port);
    TEST_ASSERT(parse_json(json, url, sizeof url, title, sizeof title) == 0 && !strcmp(url, "http://x/720.mp4"), "progressive fallback");
    TEST_ASSERT(s_dash_mpd == NULL && !strcmp(s_direct_media_url, "http://x/720.mp4"), "direct stream set");

    TEST_ASSERT(parse_json("{\"streamingData\":{\"formats\":[{\"url\":\"\"}]}}", url, sizeof url, NULL, 0) == -1, "no usable format");

    /* sidx parsing failures, straight. */
    {
        struct yt_segment_range *r = NULL;
        int n = 0;
        uint32_t ts = 0;
        uint64_t avg = 0;
        char u[128];
        snprintf(u, sizeof u, "http://127.0.0.1:%d/short", port);
        TEST_ASSERT(fetch_and_parse_sidx(u, 0, 100, &r, &n, &ts, &avg) == -1, "too short to be a sidx");
        snprintf(u, sizeof u, "http://127.0.0.1:%d/v", port);
        TEST_ASSERT(fetch_and_parse_sidx(u, 100, 100, &r, &n, &ts, &avg) == -1, "empty index range");
        TEST_ASSERT(fetch_and_parse_sidx(NULL, 0, 100, &r, &n, &ts, &avg) == -1, "no url");
        TEST_ASSERT(fetch_and_parse_sidx(u, 0, 99, &r, &n, &ts, &avg) == 0 && n == 2 && ts == 1000 && avg == 5000, "parsed");
        TEST_ASSERT(r[0].start == 100 && r[1].end == 3099, "ranges follow the index");
        free(r);
    }
    stub_stop();

    /* Leave no stream behind for later tests. */
    evo_cast_receiver_set_stream_mpd(NULL, NULL);
    evo_cast_receiver_set_direct_stream(NULL, NULL);
    pthread_mutex_lock(&s_cast_lock);
    free(s_cast_seg_url[0]);
    free(s_cast_seg_url[1]);
    s_cast_seg_url[0] = s_cast_seg_url[1] = NULL;
    pthread_mutex_unlock(&s_cast_lock);
    TEST_PASS();
}

void test_cov_cast(void)
{
    cast_parsing();
    cast_state();
    cast_dial();
    cast_lounge();
    cast_innertube();
    evo_cast_receiver_set_callbacks(NULL, NULL, NULL);
    evo_cast_receiver_set_app_running(0);
}
