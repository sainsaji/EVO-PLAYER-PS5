/*
 * tests/test_cov_bundle.c - evo_provider_bundle.c: the SHA-256 the plugin
 * Marketplace checks zips with, and a provider's cache directory. The path
 * rules themselves are tested in test_runner.c
 * (test_provider_bundle_path_safety).
 *
 * The source is included here to reach sha256_buf and its pieces, so it is
 * not in run_tests.sh's SRCS on its own.
 */

#include "../projects/evoplayer/addons/src/evo_provider_bundle.c"

#include <stdio.h>
#include <string.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

static void bp_sha256(void)
{
    char h[65];
    TEST_START("Bundle: SHA-256 known answers");
    sha256_buf("", 0, h);
    TEST_ASSERT(!strcmp(h, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"), "empty");
    sha256_buf("abc", 3, h);
    TEST_ASSERT(!strcmp(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "abc");
    const char *two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha256_buf(two, strlen(two), h);
    TEST_ASSERT(!strcmp(h, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"), "two blocks");

    /* Fed in odd-sized pieces it must give the one-shot answer. */
    static char big[1000];
    memset(big, 'a', sizeof big);
    char one[65], pieces[65];
    sha256_buf(big, sizeof big, one);
    sha256_t s;
    sha256_init(&s);
    for (size_t off = 0, step = 1; off < sizeof big; off += step, step = step * 3 % 97 + 1)
        sha256_update(&s, big + off, (off + step > sizeof big) ? sizeof big - off : step);
    sha256_hex(&s, pieces);
    TEST_ASSERT(!strcmp(one, pieces) &&
                !strcmp(one, "41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3"), "1000 x 'a' in pieces");
    TEST_PASS();
}

static void bp_dirs(void)
{
    char path[512];
    struct stat st;
    TEST_START("Bundle: cache directory and parent dirs");
    TEST_ASSERT(evo_bundle_dir("bad id!") == NULL, "invalid id accepted");
    TEST_ASSERT(evo_bundle_path("covbundle", "art/x/a.png", path, sizeof path) == 0, "path");
    TEST_ASSERT(evo_bundle_ensure_parent_dirs(path) == 0, "mkdir -p");
    *strrchr(path, '/') = 0;
    TEST_ASSERT(stat(path, &st) == 0 && S_ISDIR(st.st_mode), "directory exists");
    TEST_PASS();
}

void test_cov_bundle(void)
{
    bp_sha256();
    bp_dirs();
}
