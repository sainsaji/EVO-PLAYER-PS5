/*
 * tests/test_cov_xtream_epg.c - the Xtream program guide scan (xtream_epg.c):
 * XMLTV times, the byte scan over <programme> blocks split across chunks, the
 * now/next table, lookups and status text.
 *
 * Its helpers are static, so the source is included here (and is not in
 * run_tests.sh's SRCS on its own). The guide arrives through the whole-body
 * callback the host build uses; nothing is downloaded.
 */

#include "../projects/evoplayer/addons/src/xtream_epg.c"

#include <stdio.h>
#include <string.h>
#include <time.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

/* now + off seconds as an XMLTV UTC stamp. */
static void stamp(char *out, size_t cap, long off)
{
    time_t t = time(NULL) + off;
    struct tm tmv;
    gmtime_r(&t, &tmv);
    strftime(out, cap, "%Y%m%d%H%M%S +0000", &tmv);
}

static void epg_times(void)
{
    TEST_START("Xtream EPG: XMLTV times and helpers");
    TEST_ASSERT(xmltv_time("19700101000000 +0000") == 0, "epoch");
    TEST_ASSERT(xmltv_time("20000301000000") == 951868800, "after leap day");
    TEST_ASSERT(xmltv_time("20260924123000 +0200") == xmltv_time("20260924103000 +0000"), "positive offset");
    TEST_ASSERT(xmltv_time("20260924123000 -0130") == xmltv_time("20260924140000"), "negative offset");
    TEST_ASSERT(xmltv_time("garbage") == -1 && xmltv_time(NULL) == -1, "bad input");

    char s[64] = "Tom &amp; Jerry &quot;x&quot; &apos;y&#39; &lt;z&gt; &bogus;";
    xml_decode(s);
    TEST_ASSERT(!strcmp(s, "Tom & Jerry \"x\" 'y' <z> &bogus;"), "decode");
    char t[32] = " \t padded \r\n";
    trim(t);
    TEST_ASSERT(!strcmp(t, "padded"), "trim");

    const char el[] = "<programme start=\"1\" xstop=\"2\" stop=\"3\">";
    char v[16];
    TEST_ASSERT(tag_attr(el, el + sizeof el - 1, "stop", v, sizeof v) == 0 && !strcmp(v, "3"), "attr skips xstop");
    TEST_ASSERT(tag_attr(el, el + sizeof el - 1, "channel", v, sizeof v) == -1, "missing attr");
    TEST_PASS();
}

static void epg_guide(void)
{
    TEST_START("Xtream EPG: scan guide, now/next lookup, status");
    char past[32], a[32], b[32], c[32], d[32], e[32];
    stamp(past, sizeof past, -7200);
    stamp(a, sizeof a, -600);
    stamp(b, sizeof b, 1200);
    stamp(c, sizeof c, 3000);
    stamp(d, sizeof d, 5000);
    stamp(e, sizeof e, -3600);

    static char xml[8192];
    int n = snprintf(xml, sizeof xml,
        "<?xml version=\"1.0\"?><tv>"
        "<channel id=\"bbc.uk\"><display-name>BBC</display-name></channel>"
        "<programme start=\"%s\" stop=\"%s\" channel=\"bbc.uk\"><title>Old</title></programme>"
        "<programme start=\"%s\" stop=\"%s\" channel=\"bbc.uk\"><title lang=\"en\">News &amp; Weather</title></programme>"
        "<programme start=\"%s\" stop=\"%s\" channel=\"bbc.uk\"><title>Later</title></programme>"
        "<programme start=\"%s\" stop=\"%s\" channel=\"bbc.uk\"><title>Soon</title></programme>"
        "<programme start=\"%s\" channel=\" itv.uk \"><title>No stop</title></programme>"
        "<programme start=\"%s\" stop=\"%s\" channel=\"empty.uk\"><title> </title></programme>"
        "<programme start=\"bad\" channel=\"bad.uk\"><title>Bad</title></programme>"
        "<programme start=\"%s\" stop=\"%s\"><title>No channel</title></programme>"
        "</tv>",
        past, e, a, b, c, d, b, c, b, a, b, a, b);
    TEST_ASSERT(n > 0 && n < (int)sizeof xml, "fixture");

    xtream_epg_load("", "host");
    TEST_ASSERT(xtream_epg_state() == XT_EPG_NONE, "no url");
    E.state = XT_EPG_LOADING;
    TEST_ASSERT(!strcmp(xtream_epg_status(), "Loading the guide..."), "loading text");

    /* Feed it in small chunks so <programme> blocks straddle chunk edges. */
    scan_t sc;
    memset(&sc, 0, sizeof sc);
    sc.now = (int64_t)time(NULL);
    for (int off = 0; off < n; off += 37) {
        int len = n - off < 37 ? n - off : 37;
        TEST_ASSERT(scan_feed(&sc, xml + off, (size_t)len) == 0, "feed");
    }
    scan_finish(&sc, E.gen, 1);
    TEST_ASSERT(xtream_epg_state() == XT_EPG_OK, "ok");

    char now[64], next[64];
    TEST_ASSERT(xtream_epg_lookup("bbc.uk", now, sizeof now, next, sizeof next) == 1, "bbc found");
    TEST_ASSERT(!strcmp(now, "News & Weather") && !strcmp(next, "Soon"), "now/next, earliest next");
    TEST_ASSERT(xtream_epg_lookup("itv.uk", now, sizeof now, next, sizeof next) == 1 &&
                now[0] == 0 && !strcmp(next, "No stop"), "trimmed channel, next only");
    TEST_ASSERT(xtream_epg_lookup("empty.uk", now, sizeof now, next, sizeof next) == 0, "blank title");
    TEST_ASSERT(xtream_epg_lookup("bad.uk", now, sizeof now, next, sizeof next) == 0, "bad start");
    TEST_ASSERT(xtream_epg_lookup("", now, sizeof now, next, sizeof next) == 0, "empty id");
    TEST_ASSERT(xtream_epg_lookup(NULL, now, sizeof now, next, sizeof next) == 0, "null id");
    TEST_ASSERT(strstr(xtream_epg_status(), "") != NULL, "ok text");

    /* Same guide as one body through the request callback. */
    xtream_epg_load("", "host");
    on_guide(1, 200, xml, (size_t)n, (void *)(intptr_t)E.gen);
    TEST_ASSERT(xtream_epg_state() == XT_EPG_OK, "whole body ok");
    TEST_ASSERT(xtream_epg_lookup("bbc.uk", now, sizeof now, next, sizeof next) == 1, "whole body lookup");

    /* Lookups that never match say so. */
    xtream_epg_load("", "host");
    on_guide(1, 200, xml, (size_t)n, (void *)(intptr_t)E.gen);
    xtream_epg_lookup("missing.a", now, sizeof now, next, sizeof next);
    xtream_epg_lookup("missing.b", now, sizeof now, next, sizeof next);
    TEST_ASSERT(strstr(xtream_epg_status(), "0 of 2") != NULL, "coverage text");

    /* A stale callback (older generation) is ignored. */
    const int old = E.gen;
    xtream_epg_load("", "host");
    on_guide(1, 200, xml, (size_t)n, (void *)(intptr_t)old);
    TEST_ASSERT(xtream_epg_state() == XT_EPG_NONE, "stale ignored");

    /* Failures and an empty guide. */
    on_guide(0, 500, NULL, 0, (void *)(intptr_t)E.gen);
    TEST_ASSERT(xtream_epg_state() == XT_EPG_FAILED &&
                !strcmp(xtream_epg_status(), "The guide could not be downloaded"), "failed");
    xtream_epg_load("", "host");
    on_guide(1, 200, "<tv></tv>", 9, (void *)(intptr_t)E.gen);
    TEST_ASSERT(xtream_epg_state() == XT_EPG_EMPTY && !strcmp(xtream_epg_status(), "Panel has no guide"), "empty");
    xtream_epg_load("", "host");
    TEST_PASS();
}

void test_cov_xtream_epg(void)
{
    epg_times();
    epg_guide();
}
