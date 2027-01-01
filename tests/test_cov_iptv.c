/*
 * tests/test_cov_iptv.c - the IPTV provider over a network: a playlist
 * fetched from the local stub, guides tried in turn (the playlist's own
 * url-tvg, the user's, a pinned one, a sidecar file), the guide cache and the
 * per-playlist guide map, the root's favourites and language folders, and the
 * stream choices resolve offers.
 *
 * The provider source is included here to reach G and its statics, so it is
 * not in run_tests.sh's SRCS on its own. test_runner.c's older IPTV tests use
 * the same code through evo_provider_find("iptv").
 */

#include "../projects/evoplayer/addons/src/provider_iptv.c"

#include "test_http_stub.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

static int tv_port;
static char tv_bodies[8][8192];
static stub_route tv_routes[8];
static int tv_nroutes;

static void tv_route(const char *path, int status, const char *body)
{
    int i = tv_nroutes++;
    snprintf(tv_bodies[i], sizeof tv_bodies[i],
             "HTTP/1.1 %d X\r\nContent-Length: %zu\r\n\r\n%s", status, strlen(body), body);
    tv_routes[i] = (stub_route){ "GET", path, tv_bodies[i], 0, 0 };
}

static int tv_done, tv_ok, tv_count, tv_more;
static evo_provider_item_t tv_items[12];
static evo_stream_choice_t tv_ch[2];

static void tv_reset(void) { tv_done = tv_ok = tv_count = tv_more = 0; }

static void tv_items_cb(int ok, const evo_provider_item_t *items, int count, int has_more, void *ud)
{
    (void)ud;
    tv_done++; tv_ok = ok; tv_count = count; tv_more = has_more;
    for (int i = 0; items && i < count && i < 12; ++i) tv_items[i] = items[i];
}

static void tv_resolve_cb(int ok, const evo_stream_choice_t *ch, int count, void *ud)
{
    (void)ud;
    tv_done++; tv_ok = ok; tv_count = count;
    for (int i = 0; ch && i < count && i < 2; ++i) tv_ch[i] = ch[i];
}

static int tv_pump_items(void)
{
    for (int t = 0; t < 600 && !tv_done; t++) {
        evo_net_poll();
        if (!tv_done) usleep(5 * 1000);
    }
    return tv_done;
}

/* Waits for the guide pass to settle (no candidate in flight). */
static void tv_pump_guide(void)
{
    for (int t = 0; t < 600 && G.epg_state == EPG_LOADING; t++) {
        evo_net_poll();
        usleep(5 * 1000);
    }
    for (int t = 0; t < 4; t++) { evo_net_poll(); usleep(2 * 1000); }
}

static void tv_xmltv_time(char *out, size_t cap, long long t)
{
    time_t tt = (time_t)t;
    struct tm tm;
    gmtime_r(&tt, &tm);
    strftime(out, cap, "%Y%m%d%H%M%S +0000", &tm);
}

static void tv_url(char *out, size_t cap, const char *path)
{
    snprintf(out, cap, "http://127.0.0.1:%d%s", tv_port, path);
}

static int tv_find(const char *id)
{
    for (int i = 0; i < tv_count && i < 12; ++i)
        if (!strcmp(tv_items[i].id, id)) return i;
    return -1;
}

static void tv_cleanup_files(void)
{
    remove(evo_data_path(GUIDE_MAP));
    remove(evo_data_path(IPTV_CONF));
    static const char *const paths[] = { "/epg.xml", "/names.xml", "/nomatch.xml", "/gone.xml" };
    for (int i = 0; i < 4; ++i) {
        char u[128], b[600], m[600];
        tv_url(u, sizeof u, paths[i]);
        epg_cache_paths(u, b, sizeof b, m, sizeof m);
        remove(b);
        remove(m);
    }
}

/* ---- playlist from the network, guide from its url-tvg ------------------- */

static void tv_playlist_and_guide(void)
{
    char url[128];
    TEST_START("IPTV net: playlist fetch, url-tvg guide, cache, notice");
    TEST_ASSERT(iptv_set_source("ftp://x/list.m3u") == -1 && iptv_set_source(NULL) == -1, "refused sources");
    char longv[EVO_PROVIDER_MAX_URL + 16];
    memset(longv, 'a', sizeof longv);
    memcpy(longv, "http://", 7);
    longv[sizeof longv - 1] = 0;
    TEST_ASSERT(iptv_set_source(longv) == -1, "too long");

    tv_url(url, sizeof url, "/list.m3u");
    TEST_ASSERT(iptv_set_source(url) == 0 && !strcmp(iptv_get_source(), url) && iptv_is_configured(), "source set");

    tv_reset();
    TEST_ASSERT(iptv_list_catalog(NULL, 0, tv_items_cb, NULL) == 0, "fetch queued");
    TEST_ASSERT(iptv_list_catalog(NULL, 0, tv_items_cb, NULL) == -2, "one fetch at a time");
    TEST_ASSERT(tv_pump_items() && tv_ok, "root page");
    TEST_ASSERT(!strcmp(tv_items[0].id, "fav") && !strcmp(tv_items[1].id, "langs"), "special folders first");
    TEST_ASSERT(strstr(tv_items[1].subtitle, "detected languages") != NULL, "languages folder");
    TEST_ASSERT(tv_find("g:News") > 1 && tv_find("g:Sport") > 1, "groups (EXTGRP too)");
    TEST_ASSERT(provider_iptv_channel_count() == 7, "seven channels");

    tv_pump_guide();
    char guide[128];
    tv_url(guide, sizeof guide, "/epg.xml");
    TEST_ASSERT(!strcmp(G.m3u_tvg, guide), "url-tvg read from the header");
    TEST_ASSERT(!strcmp(provider_iptv_guide_in_use(), guide), "guide in use");
    TEST_ASSERT(provider_iptv_guide_matched() == 2 && provider_iptv_guide_coverage(guide) == 2, "two channels covered");
    TEST_ASSERT(provider_iptv_guide_coverage("http://never/tried.xml") == -1 &&
                provider_iptv_guide_coverage(NULL) == -1, "untried guide");
    char note[160];
    TEST_ASSERT(provider_iptv_take_guide_notice(note, sizeof note) == 1 &&
                !strcmp(note, "Guide: epg.xml - 2 channels"), "auto-pick notice");
    TEST_ASSERT(provider_iptv_take_guide_notice(note, sizeof note) == 0, "notice shown once");
    long long age = provider_iptv_guide_age();
    TEST_ASSERT(age >= 0 && age < 60, "cached just now");
    TEST_ASSERT(G.epg_state == EPG_OK && !strcmp(provider_iptv_epg_status(), "No guide data for this channel") &&
                !provider_iptv_epg_needs_setup(), "guide ok");

    /* News group: now/next from the guide, name matched to the guide's display-name. */
    tv_reset();
    TEST_ASSERT(iptv_list_catalog("g:News", 0, tv_items_cb, NULL) == 0 && tv_done && tv_count == 3, "news group");
    int one = -1;
    for (int i = 0; i < tv_count; ++i) if (!strcmp(tv_items[i].title, "News One")) one = i;
    TEST_ASSERT(one >= 0, "News One listed");
    TEST_ASSERT(!strcmp(tv_items[one].now_title, "Headlines") && !strcmp(tv_items[one].next_title, "Weather") &&
                !strcmp(tv_items[one].subtitle, "Headlines | Next: Weather"), "now and next");
    TEST_ASSERT(!strcmp(tv_items[one].art_url, "http://i/n1.png"), "logo from the guide's icon");
    TEST_ASSERT(!strcmp(tv_items[one].parent_id, "g:News") && tv_items[one].is_live, "channel item");
    TEST_ASSERT(!strcmp(G.ch[channel_index(tv_items[one].id)].tvg_id, "news.one"), "guide id adopted");
    TEST_PASS();
}

static void tv_pages(void)
{
    TEST_START("IPTV net: language, favourite and odd-name pages");
    tv_reset();
    TEST_ASSERT(iptv_list_catalog("langs", 0, tv_items_cb, NULL) == 0 && tv_ok && tv_count >= 2, "languages");
    TEST_ASSERT(tv_count == 3 && tv_find("lang:EN") >= 0 && tv_find("lang:FR") >= 0, "EN, DE, FR");
    int de = tv_find("lang:DE");
    TEST_ASSERT(de >= 0 && !strcmp(tv_items[de].title, "German") && !strcmp(tv_items[de].subtitle, "1 channel"), "german, one channel");
    tv_reset();
    iptv_list_catalog("lang:de", 0, tv_items_cb, NULL);
    TEST_ASSERT(tv_ok && tv_count == 1 && !strcmp(tv_items[0].title, "Nachrichten") &&
                !strcmp(tv_items[0].subtitle, "[DE] News"), "filter by language (any case)");
    tv_reset();
    iptv_list_catalog("lang:fr", 0, tv_items_cb, NULL);
    TEST_ASSERT(tv_count == 1 && !strcmp(tv_items[0].subtitle, "Match"), "guide matched by tvg-id and name");

    /* Names that carry their own subtitle, and XML entities in names. */
    tv_reset();
    iptv_list_catalog("g:Sport", 0, tv_items_cb, NULL);
    int m = -1, ev = -1;
    for (int i = 0; i < tv_count; ++i) {
        if (strstr(tv_items[i].title, "24H ")) m = i;
        if (strstr(tv_items[i].title, " | ")) ev = i;
    }
    TEST_ASSERT(m >= 0 && !strcmp(tv_items[m].subtitle, "24/7 Series Marathon") &&
                !strcmp(tv_items[m].now_title, "24/7 Friends"), "24H marathon");
    TEST_ASSERT(ev >= 0 && !strcmp(tv_items[ev].now_title, "Cup Final") &&
                !strcmp(tv_items[ev].subtitle, "Live Event \xE2\x80\xA2 Arena"), "live event split");

    tv_reset();
    iptv_list_catalog("g:News", 0, tv_items_cb, NULL);
    int ent = -1;
    for (int i = 0; i < tv_count; ++i) if (strstr(tv_items[i].title, "<B>")) ent = i;
    TEST_ASSERT(ent >= 0 && !strcmp(tv_items[ent].title, "A <B> \"C\" 'D'"), "entities decoded");

    /* Favourites: starred by URL, shown with a star and on the fav page. */
    int ci = channel_index("c:0");
    TEST_ASSERT(ci == 0, "first channel");
    favorites_add(G.ch[0].url, G.ch[0].name, 0);
    tv_reset();
    iptv_list_catalog("fav", 0, tv_items_cb, NULL);
    TEST_ASSERT(tv_ok && tv_count == 1 && !strcmp(tv_items[0].id, "c:0") &&
                !strncmp(tv_items[0].title, "\xE2\x98\x85 ", 4), "starred channel");
    tv_reset();
    iptv_list_catalog("fav", 1, tv_items_cb, NULL);
    TEST_ASSERT(tv_ok && tv_count == 0, "fav page 2 empty");
    favorites_remove(G.ch[0].url);

    tv_reset();
    iptv_list_catalog("g:Nope", 0, tv_items_cb, NULL);
    TEST_ASSERT(tv_done && !tv_ok, "unknown group");
    tv_reset();
    iptv_list_catalog("c:1", 0, tv_items_cb, NULL);
    TEST_ASSERT(tv_ok && tv_count == 0, "a channel has no children");

    /* Search while loaded answers at once. */
    tv_reset();
    TEST_ASSERT(iptv_search("one", 0, tv_items_cb, NULL) == 0 && tv_ok && tv_count == 1 &&
                !strcmp(tv_items[0].title, "News One"), "search");
    tv_reset();
    iptv_search("one", 3, tv_items_cb, NULL);
    TEST_ASSERT(tv_ok && tv_count == 0, "search past the end");
    TEST_PASS();
}

static void tv_resolve(void)
{
    TEST_START("IPTV net: stream choices per address type");
    static const struct { const char *url, *c0, *c1, *u1; int n; } cases[] = {
        { "http://h/live/1.m3u8?t=1", "hls", "mpegts", "http://h/live/1.ts?t=1", 2 },
        { "http://h/live/2.ts", "mpegts", "hls", "http://h/live/2.m3u8", 2 },
        { "http://h/play.mp4?x=a.b", "mp4", NULL, NULL, 1 },
        { "rtmp://h/live", "", NULL, NULL, 1 },
    };
    char *saved = G.ch[0].url;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        G.ch[0].url = (char *)cases[i].url;
        tv_reset();
        TEST_ASSERT(iptv_resolve("c:0", tv_resolve_cb, NULL) == 0 && tv_ok && tv_count == cases[i].n, cases[i].url);
        TEST_ASSERT(!strcmp(tv_ch[0].url, cases[i].url) && tv_ch[0].is_live, "first is the address");
        TEST_ASSERT(!strcmp(tv_ch[0].container, cases[i].c0), "container");
        if (cases[i].n == 2)
            TEST_ASSERT(!strcmp(tv_ch[1].container, cases[i].c1) && !strcmp(tv_ch[1].url, cases[i].u1), "fallback");
    }
    G.ch[0].url = saved;
    TEST_ASSERT(iptv_resolve("c:99", tv_resolve_cb, NULL) == -1 && iptv_resolve("x", tv_resolve_cb, NULL) == -1 &&
                iptv_resolve("c:1z", tv_resolve_cb, NULL) == -1, "bad ids");
    TEST_PASS();
}

/* ---- guides: cache, verdicts, pins, refresh ------------------------------ */

static void tv_guides(void)
{
    char url[128], guide[128], names[128], nomatch[128];
    tv_url(url, sizeof url, "/list.m3u");
    tv_url(guide, sizeof guide, "/epg.xml");
    tv_url(names, sizeof names, "/names.xml");
    tv_url(nomatch, sizeof nomatch, "/nomatch.xml");

    TEST_START("IPTV net: guide cache, verdicts, pins, refresh");
    /* Same playlist again: the guide that worked comes from the cache. */
    TEST_ASSERT(iptv_set_source(url) == 0, "reset source");
    int before = stub_requests();
    tv_reset();
    TEST_ASSERT(iptv_list_catalog(NULL, 0, tv_items_cb, NULL) == 0 && tv_pump_items() && tv_ok, "reloaded");
    tv_pump_guide();
    TEST_ASSERT(stub_requests() == before + 1, "only the playlist was downloaded");
    TEST_ASSERT(!strcmp(G.in_use, guide) && G.epg_matched == 2, "guide from cache");
    char note[160];
    TEST_ASSERT(provider_iptv_take_guide_notice(note, sizeof note) == 0, "same guide: no notice");

    /* A user guide that covers nothing is tried first. */
    provider_iptv_set_xmltv(nomatch);
    tv_pump_guide();
    TEST_ASSERT(!strcmp(provider_iptv_xmltv_url(), nomatch), "user guide");
    /* #321: the old guide's titles are cleared, so nomatch.xml is judged on its
     * own, found to cover nothing and the url-tvg guide is used. */
    TEST_ASSERT(!strcmp(G.in_use, guide) && provider_iptv_guide_coverage(nomatch) == 0, "user guide covering nothing falls through");
    provider_iptv_take_guide_notice(note, sizeof note);

    /* A refresh clears the titles: now nomatch is judged on its own, remembered as
     * not covering, and the url-tvg guide (from cache) is used. */
    provider_iptv_refresh_guide();
    tv_pump_guide();
    TEST_ASSERT(!strcmp(G.in_use, guide) && G.epg_matched == 2, "fell through to the url-tvg guide");
    TEST_ASSERT(provider_iptv_guide_coverage(nomatch) == 0, "nomatch covers 0");
    TEST_ASSERT(map_query(1, url, nomatch, NULL, 0) == 1, "remembered as not covering");

    /* Next pass skips the known-bad guide without downloading it. */
    provider_iptv_refresh_guide();          /* drops the epg.xml cache: one download */
    tv_pump_guide();
    TEST_ASSERT(!strcmp(G.in_use, guide), "the guide that worked is used again");
    TEST_ASSERT(map_query(1, url, nomatch, NULL, 0) == 1, "still known not to cover");

    /* Pin the name-matched guide (no <channel> elements: names match programmes). */
    provider_iptv_take_guide_notice(note, sizeof note);   /* the refreshes above announced epg.xml */
    TEST_ASSERT(provider_iptv_pin_guide(names) == 0, "pin");
    tv_pump_guide();
    TEST_ASSERT(!strcmp(provider_iptv_pinned_guide(), names), "pinned guide");
    TEST_ASSERT(!strcmp(G.in_use, names) && G.epg_matched >= 1, "pinned guide in use");
    TEST_ASSERT(provider_iptv_take_guide_notice(note, sizeof note) == 0, "a pin is not announced");
    tv_reset();
    iptv_list_catalog("g:Movies", 0, tv_items_cb, NULL);
    TEST_ASSERT(tv_count == 1 && !strcmp(tv_items[0].now_title, "Big Film"), "matched by channel name");

    /* A pinned guide that is gone fails, and says so. */
    char gone[128];
    tv_url(gone, sizeof gone, "/gone.xml");
    provider_iptv_pin_guide(gone);
    tv_pump_guide();
    TEST_ASSERT(G.epg_state == EPG_FAILED && !strcmp(provider_iptv_epg_status(), "The guide could not be downloaded") &&
                provider_iptv_epg_needs_setup(), "pinned guide failed");

    /* "none": guide off for this playlist. */
    provider_iptv_pin_guide("none");
    tv_pump_guide();
    TEST_ASSERT(G.epg_state == EPG_NONE && !strcmp(provider_iptv_epg_status(), "Guide turned off for this playlist"), "guide off");
    TEST_ASSERT(!G.in_use[0] && provider_iptv_guide_age() == -1 && provider_iptv_guide_matched() == 0, "no guide in use");

    /* A pin to a guide that covers nothing: NOMATCH, worded for a pin. */
    provider_iptv_pin_guide(nomatch);
    tv_pump_guide();
    TEST_ASSERT(G.epg_state == EPG_NOMATCH &&
                !strcmp(provider_iptv_epg_status(), "The chosen guide does not cover these channels"), "pin covers nothing");

    /* Clearing the pin and the user guide goes back to automatic. */
    TEST_ASSERT(provider_iptv_pin_guide("") == 0 && provider_iptv_pinned_guide()[0] == 0, "pin cleared");
    provider_iptv_set_xmltv("");
    tv_pump_guide();
    TEST_ASSERT(!strcmp(G.in_use, guide), "automatic again");

    /* State strings for the other states. */
    G.epg_state = EPG_LOADING;
    TEST_ASSERT(!strcmp(provider_iptv_epg_status(), "Loading the guide..."), "loading");
    G.epg_state = EPG_NOMATCH; G.cand_pinned = 0;
    TEST_ASSERT(!strcmp(provider_iptv_epg_status(), "No guide covers these channels"), "nomatch");
    G.epg_state = EPG_NONE;
    TEST_ASSERT(!strcmp(provider_iptv_epg_status(), "No guide for this playlist yet"), "none");
    G.epg_state = EPG_OK;
    TEST_PASS();
}

static void tv_failures_and_conf(void)
{
    char url[128];
    TEST_START("IPTV net: failed fetches, search fetch, config file");
    tv_url(url, sizeof url, "/missing.m3u");
    iptv_set_source(url);
    evo_error_clear();
    tv_reset();
    TEST_ASSERT(iptv_list_catalog("g:News", 0, tv_items_cb, NULL) == 0 && tv_pump_items() && !tv_ok, "404");
    char err[256] = "";
    TEST_ASSERT(evo_error_take(err, sizeof err) && strstr(err, "HTTP 404") != NULL, "error says why");

    tv_url(url, sizeof url, "/empty.m3u");
    iptv_set_source(url);
    tv_reset();
    TEST_ASSERT(iptv_list_catalog(NULL, 0, tv_items_cb, NULL) == 0 && tv_pump_items() && !tv_ok, "empty reply");
    TEST_ASSERT(evo_error_take(err, sizeof err) && strstr(err, "empty reply") != NULL, "empty reply message");

    iptv_set_source("http://127.0.0.1:1/dead.m3u");
    tv_reset();
    TEST_ASSERT(iptv_list_catalog(NULL, 0, tv_items_cb, NULL) == 0 && tv_pump_items() && !tv_ok, "connection refused");

    /* A search before the playlist loaded fetches it first. */
    tv_url(url, sizeof url, "/list.m3u");
    iptv_set_source(url);
    tv_reset();
    TEST_ASSERT(iptv_search("sport", 0, tv_items_cb, NULL) == 0 && tv_pump_items() && tv_ok && tv_count == 0, "search fetch");
    tv_reset();
    TEST_ASSERT(iptv_search("canal", 0, tv_items_cb, NULL) == 0 && tv_count == 1, "then from memory");
    tv_pump_guide();

    /* The config file: playlist, last address, guides; a stale :8099 is ignored. */
    char g1[128];
    tv_url(g1, sizeof g1, "/g1.xml");          /* 404 on the stub */
    provider_iptv_set_xmltv(g1);
    tv_pump_guide();
    TEST_ASSERT(provider_iptv_save_conf() == 0, "saved");
    iptv_shutdown();
    memset(&G, 0, sizeof G);
    load_conf();
    TEST_ASSERT(!strcmp(G.playlist_url, url) && !strcmp(G.last_url, url) && G.guide_n == 1 &&
                !strcmp(G.guides[0], g1), "round trip");
    FILE *f = fopen(evo_data_path(IPTV_CONF), "w");
    fprintf(f, "# c\nnoequals\nlast_url=http://old:8099/x.m3u\nplaylist=http://a:8099/x.m3u\n"
               "last_url=http://typed/x.m3u\nxmltv=\nxmltv=http://g/2.xml\n");
    fclose(f);
    TEST_ASSERT(iptv_init() == 0, "init");
    TEST_ASSERT(!G.playlist_url[0] && !strcmp(G.last_url, "http://typed/x.m3u") && G.guide_n == 1 &&
                !strcmp(iptv_get_source(), "http://typed/x.m3u") && !iptv_is_configured(), "stale ignored, last typed kept");
    TEST_ASSERT(iptv_list_catalog(NULL, 0, tv_items_cb, NULL) == -1 && iptv_search("x", 0, tv_items_cb, NULL) == -1,
                "nothing to load");
    TEST_ASSERT(provider_iptv_pin_guide("x") == 0, "pin keyed by the last typed address");
    G.last_url[0] = 0;
    TEST_ASSERT(provider_iptv_pin_guide("x") == -1 && !strcmp(iptv_get_source(), ""), "no playlist: no pin");

    provider_iptv_set_playlist("http://p/x.m3u");
    provider_iptv_set_bundle("http://b/ui");
    TEST_ASSERT(!strcmp(provider_iptv_playlist_url(), "http://p/x.m3u") && !strcmp(G.bundle_url, "http://b/ui") &&
                !strcmp(provider_iptv_playlist_name(), "http://p/x.m3u"), "setters");
    TEST_PASS();
}

static void tv_local_files(void)
{
    TEST_START("IPTV: local playlist with a sidecar guide");
    const char *m3u = "/tmp/evo_cov_iptv.m3u", *xml = "/tmp/evo_cov_iptv.xml";
    char now[32], end[32];
    long long t = (long long)time(NULL);
    tv_xmltv_time(now, sizeof now, t - 600);
    tv_xmltv_time(end, sizeof end, t + 600);
    FILE *f = fopen(m3u, "w");
    fprintf(f, "#EXTM3U\n#EXTINF:-1 tvg-id=\"loc.1\",Local One\nhttp://h/l1.ts\n");
    fclose(f);
    f = fopen(xml, "w");
    fprintf(f, "<tv><channel id=\"loc.1\"><display-name>Local One</display-name></channel>"
               "<programme start=\"%s\" stop=\"%s\" channel=\"loc.1\"><title>Local News</title></programme></tv>", now, end);
    fclose(f);

    remove(evo_data_path(GUIDE_MAP));
    G.guide_n = 0;                              /* no user guide: the sidecar is the only one */
    TEST_ASSERT(iptv_set_source(m3u) == 0 && !strcmp(iptv_get_source(), m3u), "file source");
    tv_reset();
    TEST_ASSERT(iptv_list_catalog(NULL, 0, tv_items_cb, NULL) == 0 && tv_done && tv_ok, "parsed in the call");
    TEST_ASSERT(!strcmp(G.in_use, xml) && provider_iptv_guide_age() == -1, "sidecar guide, local: no age");
    tv_reset();
    iptv_search("local", 0, tv_items_cb, NULL);
    TEST_ASSERT(tv_count == 1 && !strcmp(tv_items[0].now_title, "Local News"), "sidecar now");

    /* A file that went away. */
    remove(m3u);
    G.loaded = 0;
    TEST_ASSERT(iptv_list_catalog(NULL, 0, tv_items_cb, NULL) == -1 && iptv_search("x", 0, tv_items_cb, NULL) == -1, "gone");
    remove(xml);
    TEST_ASSERT(iptv_set_source("") == 0 && !iptv_is_configured(), "cleared");
    TEST_PASS();
}

/* A messy guide straight into the parser: names matched with tags stripped,
 * the guide id kept beside the playlist's own, programmes without a stop,
 * title or closing tag, and the earliest future programme as "next". */
static void tv_guide_edges(void)
{
    char past[32], soon[32], later[32], much[32];
    long long t = (long long)time(NULL);
    tv_xmltv_time(past, sizeof past, t - 600);
    tv_xmltv_time(soon, sizeof soon, t + 600);
    tv_xmltv_time(later, sizeof later, t + 3600);
    tv_xmltv_time(much, sizeof much, t + 7200);
    TEST_START("IPTV: guide edge cases");
    static const char m3u[] =
        "#EXTM3U\n"
        "#EXTINF:-1 tvg-id=\"has.id\",Alpha TV (HD)\nhttp://h/a.ts\n"
        "#EXTINF:-1,Beta [FHD]\nhttp://h/b.ts\n"
        "#EXTINF:-1 tvg-logo=\"http://l/g.png\",Gamma\nhttp://h/g.ts\n";
    TEST_ASSERT(parse_m3u(m3u, sizeof m3u - 1) == 3, "playlist");
    char xml[3000];
    snprintf(xml, sizeof xml,
             "<tv>"
             "<channel id=\"guide.alpha\"><display-name></display-name><display-name>Alpha TV</display-name>"
             "<icon src=\"http://i/a.png\"/></channel>"
             "<channel id=\"guide.beta\"><display-name>Beta</display-name></channel>"
             "<channel id=\"gamma.x\"><display-name>Gamma</display-name><icon src=\"http://i/g2.png\"/></channel>"
             "<programme start=\"%s\" stop=\"%s\" channel=\"guide.alpha\"><title>Alpha Now</title></programme>"
             "<programme start=\"%s\" stop=\"%s\" channel=\"guide.alpha\"><title>Alpha Much Later</title></programme>"
             "<programme start=\"%s\" stop=\"%s\" channel=\"guide.alpha\"><title>Alpha Later</title></programme>"
             "<programme start=\"%s\" channel=\" guide.beta \"><title> Beta Now </title></programme>"
             "<programme start=\"%s\" stop=\"%s\" channel=\"gamma.x\"><title></title></programme>"
             "<programme start=\"%s\" stop=\"%s\" channel=\"gamma.x\"></programme>"
             "<programme stop=\"%s\" channel=\"gamma.x\"><title>No Start</title></programme>"
             "<programme start=\"%s\" stop=\"%s\" channel=\"nobody\"><title>Unmatched</title></programme>"
             "<programme start=\"%s\" stop=\"%s\" channel=\"gamma.x\"><title>Gamma &amp; Co</title>",
             past, soon, much, much, later, much, past, past, soon, past, soon, soon, past, soon, past, soon);
    parse_xmltv(xml, strlen(xml));
    TEST_ASSERT(!strcmp(G.ch[0].tvg_id, "has.id") && G.ch[0].epg_id && !strcmp(G.ch[0].epg_id, "guide.alpha"),
                "guide id beside the playlist's");
    TEST_ASSERT(G.ch[0].logo && !strcmp(G.ch[0].logo, "http://i/a.png"), "guide icon fills an empty logo");
    TEST_ASSERT(G.ch[0].now && !strcmp(G.ch[0].now, "Alpha Now"), "now through the guide id");
    TEST_ASSERT(G.ch[0].next && !strcmp(G.ch[0].next, "Alpha Later"), "earliest future programme is next");
    TEST_ASSERT(!strcmp(G.ch[1].tvg_id, "guide.beta") && G.ch[1].now && !strcmp(G.ch[1].now, "Beta Now"),
                "name match, no stop: half an hour");
    TEST_ASSERT(!strcmp(G.ch[2].logo, "http://l/g.png") && G.ch[2].now && !strcmp(G.ch[2].now, "Gamma & Co"),
                "own logo kept, unclosed last programme");
    TEST_ASSERT(G.epg_matched == 3 && G.epg_state == EPG_OK, "three channels with data");

    /* No playlist channels loaded: nothing to do. */
    G.loaded = 0;
    parse_xmltv(xml, strlen(xml));
    TEST_PASS();
}

/* #392: the name starts after the first comma outside a quoted value. */
static void tv_m3u_names(void)
{
    TEST_START("IPTV: channel names keep their own commas (#392)");
    static const char m3u[] =
        "#EXTM3U\n"
        "#EXTINF:-1 group-title=\"Movies\",10,000 BC (2008)\nhttp://h/1.ts\n"
        "#EXTINF:-1 tvg-name=\"A, B\" group-title=\"Movies, Old\",Casablanca\nhttp://h/2.ts\n"
        "#EXTINF:-1 group-title='Kids, TV' tvg-id=\"k\",Tom's Show, Part 2\nhttp://h/3.ts\n";
    TEST_ASSERT(parse_m3u(m3u, sizeof m3u - 1) == 3, "playlist");
    const char *nm[3] = { "", "", "" };   /* by address: the list is sorted by group */
    for (int i = 0; i < 3; ++i)
        for (int k = 0; k < 3; ++k) {
            char u[32];
            snprintf(u, sizeof u, "http://h/%d.ts", k + 1);
            if (G.ch[i].url && !strcmp(G.ch[i].url, u)) nm[k] = G.ch[i].name;
        }
    TEST_ASSERT(!strcmp(nm[0], "10,000 BC (2008)"), "comma inside the name");
    TEST_ASSERT(!strcmp(nm[1], "Casablanca"), "commas inside double-quoted values");
    TEST_ASSERT(!strcmp(nm[2], "Tom's Show, Part 2"), "single-quoted value, apostrophe in the name");
    TEST_PASS();
}

static int tv_same(const char *a, const char *b) { return channel_name_match(a, b); }

/* Names in other scripts, and a channel whose own id is in the guide. */
static void tv_guide_names(void)
{
    char past[32], soon[32];
    long long t = (long long)time(NULL);
    tv_xmltv_time(past, sizeof past, t - 600);
    tv_xmltv_time(soon, sizeof soon, t + 600);
    TEST_START("IPTV: guide names in other scripts, own guide id");
    TEST_ASSERT(!tv_same("Кино 1", "Спорт 1") && !tv_same("衛視 1", "体育 1") && !tv_same("سينما 1", "رياضة 1"), "different names");
    TEST_ASSERT(tv_same("РОССИЯ 1 HD", "Россия 1") && tv_same("ЇЖА ТВ", "їжа тв") && tv_same("【НТВ】", "НТВ (Россия)"), "same names");
    TEST_ASSERT(tv_same("Canal+ Séries", "CANAL+ Sries HD") && tv_same("★ Rai 1 – 4K", "Rai 1") && tv_same("Việt 1", "vit1"), "Latin as before");

    static const char m3u[] =
        "#EXTM3U\n"
        "#EXTINF:-1 tvg-id=\"one.uk\",One\nhttp://h/b.ts\n"
        "#EXTINF:-1 tvg-id=\"two.uk\",Two\nhttp://h/c.ts\n"
        "#EXTINF:-1 tvg-id=\"kino1\",Кино 1\nhttp://h/a.ts\n"
        "#EXTINF:-1,Спорт 1\nhttp://h/d.ts\n";
    TEST_ASSERT(parse_m3u(m3u, sizeof m3u - 1) == 4, "playlist");
    char xml[2400];
    snprintf(xml, sizeof xml,
             "<tv>"
             "<channel id=\"rossiya1\"><display-name>Россия 1</display-name></channel>"
             "<channel id=\"kino1\"><display-name>Кино 1</display-name></channel>"
             "<channel id=\"one.us\"><display-name>One</display-name><icon src=\"http://i/1.png\"/></channel>"
             "<channel id=\"one.uk\"><display-name>One</display-name></channel>"
             "<channel id=\"two.uk\"><display-name>Two</display-name></channel>"
             "<channel id=\"two.us\"><display-name>Two</display-name></channel>"
             "<channel id=\"sport1\"><display-name>СПОРТ 1</display-name></channel>"
             "<programme start=\"%s\" stop=\"%s\" channel=\"kino1\"><title>Film</title></programme>"
             "<programme start=\"%s\" stop=\"%s\" channel=\"rossiya1\"><title>Wrong</title></programme>"
             "<programme start=\"%s\" stop=\"%s\" channel=\"one.uk\"><title>UK One</title></programme>"
             "<programme start=\"%s\" stop=\"%s\" channel=\"one.us\"><title>US One</title></programme>"
             "<programme start=\"%s\" stop=\"%s\" channel=\"two.uk\"><title>UK Two</title></programme>"
             "<programme start=\"%s\" stop=\"%s\" channel=\"two.us\"><title>US Two</title></programme>"
             "<programme start=\"%s\" stop=\"%s\" channel=\"sport1\"><title>Match</title></programme></tv>",
             past, soon, past, soon, past, soon, past, soon, past, soon, past, soon, past, soon);
    parse_xmltv(xml, strlen(xml));
    TEST_ASSERT(G.ch[2].now && !strcmp(G.ch[2].now, "Film"), "Cyrillic channel keeps its own guide");
    TEST_ASSERT(G.ch[0].now && !strcmp(G.ch[0].now, "UK One"), "own id wins, namesake first in the guide");
    TEST_ASSERT(G.ch[1].now && !strcmp(G.ch[1].now, "UK Two"), "own id wins, namesake after it");
    TEST_ASSERT(G.ch[0].logo && !strcmp(G.ch[0].logo, "http://i/1.png"), "icon by name still fills the logo");
    TEST_ASSERT(!strcmp(G.ch[3].tvg_id, "sport1") && G.ch[3].now && !strcmp(G.ch[3].now, "Match"), "Cyrillic name match");
    TEST_PASS();
}

void test_cov_iptv(void)
{
    char now[32], mid[32], end[32];
    long long t = (long long)time(NULL);
    tv_xmltv_time(now, sizeof now, t - 1800);
    tv_xmltv_time(mid, sizeof mid, t + 1800);
    tv_xmltv_time(end, sizeof end, t + 3600);

    tv_nroutes = 0;
    int list = tv_nroutes;
    tv_route("/list.m3u", 200, "");          /* body needs the port: filled below */
    char epg[2048];
    snprintf(epg, sizeof epg,
             "<?xml version=\"1.0\"?><tv>"
             "<channel id=\"news.one\"><display-name>News One</display-name><icon src=\"http://i/n1.png\"/></channel>"
             "<channel id=\"sport.x\"><display-name>Canal Un</display-name></channel>"
             "<programme start=\"%s\" stop=\"%s\" channel=\"news.one\"><title>Headlines</title></programme>"
             "<programme start=\"%s\" stop=\"%s\" channel=\"news.one\"><title>Weather</title></programme>"
             "<programme start=\"%s\" stop=\"%s\" channel=\"sport.x\"><title>Match</title></programme>"
             "</tv>", now, mid, mid, end, now, mid);
    tv_route("/epg.xml", 200, epg);
    char names[1024];
    snprintf(names, sizeof names,
             "<tv><programme start=\"%s\" stop=\"%s\" channel=\"Movie Max\"><title>Big Film</title></programme></tv>",
             now, mid);
    tv_route("/names.xml", 200, names);
    tv_route("/nomatch.xml", 200,
             "<tv><channel id=\"zzz\"><display-name>Nobody</display-name></channel>"
             "<programme start=\"20200101000000 +0000\" stop=\"20200101010000 +0000\" channel=\"zzz\"><title>X</title></programme></tv>");
    tv_route("/empty.m3u", 200, "");
    tv_route("/*", 404, "no");

    tv_port = stub_start(tv_routes, tv_nroutes);
    if (tv_port <= 0) {
        TEST_START("IPTV net: stub server");
        TEST_FAIL("could not start the stub server");
        return;
    }
    char m3u[2048];
    snprintf(m3u, sizeof m3u,
             "#EXTM3U url-tvg=\"http://127.0.0.1:%d/epg.xml\"\n"
             "#EXTINF:-1 group-title=\"News\" tvg-logo=\"\",News One\nhttp://h/news1.m3u8\n"
             "#EXTINF:-1 group-title=News tvg-language=english,A &lt;B&gt; &quot;C&quot; &apos;D&apos;\nhttp://h/ent.ts\n"
             "#EXTINF:-1 group-title='News' tvg-language=\"de\",Nachrichten\nhttp://h/de.ts\n"
             "#EXTGRP:Sport\n"
             "#EXTINF:-1 tvg-language=\"fr\" tvg-id=\"sport.x\",Canal Un\nhttp://h/fr.ts\n"
             "#EXTINF:-1,24H Friends\nhttp://h/friends.ts\n"
             "#EXTINF:-1,Arena | Cup Final\nhttp://h/final.ts\n"
             "#EXTINF:-1 group-title=\"Movies\",Movie Max\nhttp://h/mm.ts\n"
             "#EXTINF:-1,no address\n", tv_port);
    snprintf(tv_bodies[list], sizeof tv_bodies[list],
             "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n\r\n%s", strlen(m3u), m3u);

    tv_cleanup_files();
    tv_playlist_and_guide();
    tv_pages();
    tv_resolve();
    tv_guides();
    tv_failures_and_conf();
    tv_local_files();
    tv_guide_edges();
    tv_guide_names();
    tv_m3u_names();
    free_channels();

    tv_cleanup_files();
    iptv_shutdown();
    memset(&G, 0, sizeof G);
    evo_net_shutdown();
    stub_stop();
    tv_port = 0;
}
