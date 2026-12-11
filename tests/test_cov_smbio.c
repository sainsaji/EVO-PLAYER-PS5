/*
 * tests/test_cov_smbio.c - the smb:// URL parser behind SMB playback
 * (evo_smb_io.c's parse_smb_url): domain, user, password, host, port, share
 * and path, percent-decoding, and the URLs it refuses. The host build has no
 * libsmb2, so evo_smb_open stops after parsing; that is checked too.
 *
 * The source is included here to reach the static parser, so it is not in
 * run_tests.sh's SRCS on its own.
 */

#include "../projects/evoplayer/media/src/evo_smb_io.c"

#include <stdio.h>
#include <string.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

static void sm_parse(void)
{
    smb_parsed_url_t u;
    TEST_START("SMB io: smb:// URL parts");

    TEST_ASSERT(parse_smb_url("smb://nas/Films/Heat (1995)/heat.mkv", &u) == 0, "plain");
    TEST_ASSERT(!strcmp(u.host, "nas") && u.port == 445 && !strcmp(u.share, "Films") &&
                !strcmp(u.path, "Heat (1995)/heat.mkv") && !u.user[0] && !u.password[0] && !u.domain[0], "plain parts");

    TEST_ASSERT(parse_smb_url("smb://WORK;bob:p%40ss%3Aword@10.0.0.5:4450//My%20Share///a/b%2Fc.mkv", &u) == 0, "everything");
    TEST_ASSERT(!strcmp(u.domain, "WORK") && !strcmp(u.user, "bob") && !strcmp(u.password, "p@ss:word"), "credentials decoded");
    TEST_ASSERT(!strcmp(u.host, "10.0.0.5") && u.port == 4450, "host and port");
    TEST_ASSERT(!strcmp(u.share, "My Share") && !strcmp(u.path, "a/b/c.mkv"), "share and path decoded, extra slashes dropped");

    TEST_ASSERT(parse_smb_url("smb://guest@nas:0/Public", &u) == 0 && !strcmp(u.user, "guest") &&
                !u.password[0] && u.port == 445 && !strcmp(u.share, "Public") && !u.path[0], "user only, bad port, share only");
    TEST_ASSERT(parse_smb_url("smb://a@b@nas:99999/S/x", &u) == 0 && !strcmp(u.user, "a@b") &&
                !strcmp(u.host, "nas") && u.port == 445, "last @ splits; port out of range");

    static const char *const bad[] = {
        "http://nas/Films/x", "smb://nas", "smb://nas/", "smb:///Films/x", "smb://user@/Films/x",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i)
        TEST_ASSERT(parse_smb_url(bad[i], &u) == -1, bad[i]);
    /* A '%' without two hex digits is kept as it is. */
    TEST_ASSERT(parse_smb_url("smb://nas/100%/50%4", &u) == 0 && !strcmp(u.share, "100%") && !strcmp(u.path, "50%4"), "stray percent kept");
    TEST_ASSERT(parse_smb_url(NULL, &u) == -1 && parse_smb_url("smb://h/s", NULL) == -1, "null");

    /* Over-long parts are refused, not cut. */
    char url[2400];
    memset(url, 0, sizeof url);
    strcpy(url, "smb://");
    memset(url + 6, 'h', 1100);
    strcat(url, "/S/x");
    TEST_ASSERT(parse_smb_url(url, &u) == -1, "host part too long");
    memset(url, 0, sizeof url);
    snprintf(url, sizeof url, "smb://nas/");
    memset(url + 10, 's', 200);
    strcat(url, "/x");
    TEST_ASSERT(parse_smb_url(url, &u) == -1, "share too long");
    memset(url, 0, sizeof url);
    snprintf(url, sizeof url, "smb://");
    memset(url + 6, 'd', 200);
    strcat(url, ";u@nas/S/x");
    TEST_ASSERT(parse_smb_url(url, &u) == -1, "domain too long");
    memset(url, 0, sizeof url);
    snprintf(url, sizeof url, "smb://");
    memset(url + 6, 'u', 300);
    strcat(url, ":p@nas/S/x");
    TEST_ASSERT(parse_smb_url(url, &u) == -1, "user too long");
    memset(url, 0, sizeof url);
    snprintf(url, sizeof url, "smb://u@");
    memset(url + 8, 'n', 200);
    strcat(url, ":445/S/x");
    TEST_ASSERT(parse_smb_url(url, &u) == -1, "host with port too long");
    memset(url, 0, sizeof url);
    snprintf(url, sizeof url, "smb://u@");
    memset(url + 8, 'n', 200);
    strcat(url, "/S/x");
    TEST_ASSERT(parse_smb_url(url, &u) == -1, "host too long");
    memset(url, 0, sizeof url);
    snprintf(url, sizeof url, "smb://u:");
    memset(url + 8, 'p', 300);
    strcat(url, "@nas/S/x");
    TEST_ASSERT(parse_smb_url(url, &u) == -1, "password too long once decoded");
    memset(url, 0, sizeof url);
    snprintf(url, sizeof url, "smb://nas/S/");
    memset(url + 12, 'f', 1100);
    TEST_ASSERT(parse_smb_url(url, &u) == -1, "path too long once decoded");
    memset(url, 0, sizeof url);
    snprintf(url, sizeof url, "smb://nas/");
    memset(url + 10, 's', 128);
    TEST_ASSERT(parse_smb_url(url, &u) == -1, "share-only too long once decoded");

    /* Without libsmb2 there is nothing to open, but the URL is still checked first. */
    TEST_ASSERT(evo_smb_open(NULL) == NULL && evo_smb_open("http://x/y") == NULL &&
                evo_smb_open("smb://nas/Films/x.mkv") == NULL, "open");
    TEST_ASSERT(evo_smb_avio(NULL) == NULL, "no avio");
    evo_smb_close(NULL);
    TEST_PASS();
}

void test_cov_smbio(void)
{
    sm_parse();
}
