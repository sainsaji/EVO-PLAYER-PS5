/*
 * tests/test_cov_osubs.c - subtitles found online by Stremio addons
 * (evo_online_subs.c): the per-item list (key, duplicates, address checks,
 * pending count), labels, the kept copy of the active file, and both
 * downloads - blocking and the picker's background one - from the local stub.
 */

#include "evo_online_subs.h"
#include "evo_data_path.h"
#include "evo_net.h"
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

static const char *OS_SRT = "1\n00:00:01,000 --> 00:00:02,000\nHello there\n";

static int os_read(const char *path, char *out, size_t cap)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(out, 1, cap - 1, f);
    out[n] = 0;
    fclose(f);
    return 1;
}

static void os_list(void)
{
    char key[64], label[64];
    evo_osub_t s;
    TEST_START("Online subs: list per item, labels, pending");
    evo_osubs_begin("tt1:movie");
    evo_osubs_key(key, sizeof key);
    TEST_ASSERT(!strcmp(key, "tt1:movie") && evo_osubs_count() == 0 && evo_osubs_active() == -1, "begun");

    evo_osubs_add("tt1:movie", "https://s/en.srt", "eng", "OpenSubtitles");
    evo_osubs_add("tt1:movie", "https://s/en.srt", "eng", "Dup");          /* same address */
    evo_osubs_add("tt1:movie", "http://s/fr.srt", "fre", "");               /* no source name */
    evo_osubs_add("tt1:movie", "http://s/xx.srt", "zz-unknown", NULL);
    evo_osubs_add("tt2:movie", "http://s/other.srt", "eng", "X");          /* another item */
    evo_osubs_add("tt1:movie", "ftp://s/a.srt", "eng", "X");               /* not http */
    evo_osubs_add("tt1:movie", NULL, "eng", "X");
    char longurl[EVO_OSUB_URL + 8];
    memset(longurl, 'a', sizeof longurl);
    memcpy(longurl, "http://", 7);
    longurl[sizeof longurl - 1] = 0;
    evo_osubs_add("tt1:movie", longurl, "eng", "X");                       /* too long */
    TEST_ASSERT(evo_osubs_count() == 3, "three kept");

    TEST_ASSERT(evo_osubs_get(0, &s) && !strcmp(s.url, "https://s/en.srt") && !strcmp(s.lang, "eng") &&
                !strcmp(s.source, "OpenSubtitles"), "first");
    TEST_ASSERT(evo_osubs_get(1, &s) && !strcmp(s.lang, "fra") && !strcmp(s.source, "Addon"), "french, default source");
    TEST_ASSERT(evo_osubs_get(2, &s) && !s.lang[0] && !strcmp(s.lang_tag, "zz-unknown"), "unknown tag");
    TEST_ASSERT(!evo_osubs_get(3, &s) && !evo_osubs_get(-1, &s) && !evo_osubs_get(0, NULL), "out of range");

    evo_osubs_label(0, label, sizeof label);
    TEST_ASSERT(!strcmp(label, "English"), "label English");
    evo_osubs_label(1, label, sizeof label);
    TEST_ASSERT(!strcmp(label, "Fran\xC3\xA7" "ais"), "native name");
    evo_osubs_label(2, label, sizeof label);
    TEST_ASSERT(!strcmp(label, "zz-unknown"), "unknown: the tag");
    evo_osubs_label(9, label, sizeof label);
    TEST_ASSERT(!strcmp(label, "ONLINE"), "no such entry");
    evo_osubs_label(0, NULL, 4);
    evo_osubs_key(NULL, 4);

    evo_osubs_set_active(1);
    TEST_ASSERT(evo_osubs_active() == 1, "active");

    /* Pending lookups: wait returns once none are left or on time-out. */
    evo_osubs_pending("tt1:movie", 1);
    evo_osubs_pending("tt2:movie", 5);                    /* another item: ignored */
    TEST_ASSERT(evo_osubs_wait("tt1:movie", 60) == 3, "times out with what it has");
    evo_osubs_pending("tt1:movie", -4);                   /* clamps at 0 */
    TEST_ASSERT(evo_osubs_wait("tt1:movie", 5000) == 3, "nothing pending: at once");
    TEST_ASSERT(evo_osubs_wait("tt2:movie", 5000) == 0, "another item: none");
    TEST_PASS();
}

static void os_remember(void)
{
    char path[512], label[64], text[256];
    TEST_START("Online subs: the kept copy of the active file");
    const char *src = "/tmp/evo_cov_osub.srt";
    FILE *f = fopen(src, "wb");
    fputs(OS_SRT, f);
    fclose(f);

    evo_osubs_remember(src, "English");
    TEST_ASSERT(evo_osubs_remembered(path, sizeof path, label, sizeof label), "kept");
    TEST_ASSERT(!strcmp(path, evo_data_path("online_sub_active.srt")) && !strcmp(label, "English"), "where and label");
    TEST_ASSERT(os_read(path, text, sizeof text) && !strcmp(text, OS_SRT), "copied");

    evo_osubs_remember(path, "Again");                    /* the kept file itself */
    TEST_ASSERT(evo_osubs_remembered(NULL, 0, label, sizeof label) && !strcmp(label, "Again"), "kept file re-used");
    evo_osubs_remember("/tmp/evo_cov_osub_missing.srt", "X");
    TEST_ASSERT(!evo_osubs_remembered(path, sizeof path, NULL, 0), "missing source: nothing kept");
    evo_osubs_remember(NULL, NULL);
    TEST_ASSERT(!evo_osubs_remembered(path, sizeof path, label, sizeof label), "null");

    evo_osubs_remember(src, "Keep");
    evo_osubs_begin("tt9");                               /* a new item forgets it */
    TEST_ASSERT(!evo_osubs_remembered(path, sizeof path, label, sizeof label), "forgotten on begin");
    remove(src);
    remove(evo_data_path("online_sub_active.srt"));
    TEST_PASS();
}

static void os_downloads(int port)
{
    char url[128], text[256];
    int idx = -1, failed = -1;
    TEST_START("Online subs: blocking and background downloads");
    evo_osubs_begin("tt3");
    snprintf(url, sizeof url, "http://127.0.0.1:%d/sub.srt", port);
    evo_osubs_add("tt3", url, "eng", "A");
    snprintf(url, sizeof url, "http://127.0.0.1:%d/tiny.srt", port);
    evo_osubs_add("tt3", url, "eng", "B");
    snprintf(url, sizeof url, "http://127.0.0.1:%d/gone.srt", port);
    evo_osubs_add("tt3", url, "eng", "C");

    const char *p = evo_osubs_fetch_sync(0);
    TEST_ASSERT(p && !strcmp(p, evo_data_path("online_sub.srt")) && os_read(p, text, sizeof text) &&
                !strcmp(text, OS_SRT), "fetched");
    TEST_ASSERT(evo_osubs_fetch_sync(1) == NULL, "too short to be a subtitle");
    TEST_ASSERT(evo_osubs_fetch_sync(2) == NULL, "404");
    TEST_ASSERT(evo_osubs_fetch_sync(7) == NULL, "no such entry");

    /* The picker's download runs on a thread; take_ready reports it once. */
    TEST_ASSERT(evo_osubs_take_ready(&idx, &failed) == NULL && failed == 0, "nothing yet");
    TEST_ASSERT(evo_osubs_fetch_async(0) == 0, "started");
    for (int t = 0; t < 400 && evo_osubs_fetching(); t++) usleep(5 * 1000);
    TEST_ASSERT(!evo_osubs_fetching(), "finished");
    p = evo_osubs_take_ready(&idx, &failed);
    TEST_ASSERT(p && idx == 0 && failed == 0 && !strcmp(p, evo_data_path("online_sub_pick.srt")) &&
                os_read(p, text, sizeof text) && !strcmp(text, OS_SRT), "ready once");
    TEST_ASSERT(evo_osubs_take_ready(&idx, &failed) == NULL && failed == 0, "taken");

    TEST_ASSERT(evo_osubs_fetch_async(2) == 0, "failing one started");
    for (int t = 0; t < 400 && evo_osubs_fetching(); t++) usleep(5 * 1000);
    idx = -1;
    TEST_ASSERT(evo_osubs_take_ready(&idx, &failed) == NULL && failed == 1 && idx == 2, "failure reported");
    TEST_ASSERT(evo_osubs_fetch_async(9) == -1, "no such entry");

    remove(evo_data_path("online_sub.srt"));
    remove(evo_data_path("online_sub_pick.srt"));
    evo_osubs_begin("");
    TEST_PASS();
}

void test_cov_osubs(void)
{
    static char sub[256], tiny[128];
    static stub_route routes[2];
    snprintf(sub, sizeof sub, "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n\r\n%s", strlen(OS_SRT), OS_SRT);
    snprintf(tiny, sizeof tiny, "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nabc");
    routes[0] = (stub_route){ "GET", "/sub.srt", sub, 0, 0 };
    routes[1] = (stub_route){ "GET", "/tiny.srt", tiny, 0, 0 };

    os_list();
    os_remember();
    int port = stub_start(routes, 2);
    if (port <= 0) {
        TEST_START("Online subs: stub server");
        TEST_FAIL("could not start the stub server");
        return;
    }
    os_downloads(port);
    stub_stop();
}
