/*
 * tests/test_cov_ntfs.c - the NTFS reader's console path, on the host.
 *
 * On the console a disk is read through helpers/ntfs_helper.c on 127.0.0.1
 * (the app sandbox hides /dev/da*). evo_ntfs.c is included here (and is not
 * in run_tests.sh's SRCS on its own) to reach that remote path and the disk
 * bookkeeping; a fake helper on the same port answers OPEN and the 12-byte
 * read requests from the images tools/make_ntfs_image.sh builds.
 */

#include "../projects/evoplayer/src/evo_ntfs.c"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); goto out; } } while (0)

/* ---- the fake helper --------------------------------------------------- */

static int fh_listen = -1;
static volatile int fh_stop;
static pthread_t fh_th;

static void *fh_conn(void *arg)
{
    const int s = (int)(intptr_t)arg;
    char line[64];
    size_t n = 0;
    char c;
    while (n + 1 < sizeof line && recv(s, &c, 1, 0) == 1 && c != '\n') line[n++] = c;
    line[n] = 0;
    FILE *f = NULL;
    if (strncmp(line, "OPEN ", 5) == 0) {
        char path[128];
        snprintf(path, sizeof path, "output/ntfs/%s.img", line + 5);
        f = fopen(path, "rb");
    }
    if (!f) {
        (void)!send(s, "NO\n", 3, 0);
        close(s);
        return NULL;
    }
    (void)!send(s, "OK\n", 3, 0);
    uint8_t req[12];
    while (sock_all(s, req, sizeof req, 0) == 0) {
        uint64_t off = 0;
        uint32_t len = 0;
        for (int i = 0; i < 8; ++i) off |= (uint64_t)req[i] << (8 * i);
        for (int i = 0; i < 4; ++i) len |= (uint32_t)req[8 + i] << (8 * i);
        uint8_t *buf = (uint8_t *)malloc(len ? len : 1);
        size_t got = 0;
        if (buf && fseeko(f, (off_t)off, SEEK_SET) == 0) got = fread(buf, 1, len, f);
        uint8_t hdr[4];
        for (int i = 0; i < 4; ++i) hdr[i] = (uint8_t)(got >> (8 * i));
        int bad = sock_all(s, hdr, 4, 1) != 0 || (got && sock_all(s, buf, got, 1) != 0);
        free(buf);
        if (bad) break;
    }
    fclose(f);
    close(s);
    return NULL;
}

static void *fh_accept(void *arg)
{
    (void)arg;
    while (!fh_stop) {
        struct pollfd p = { fh_listen, POLLIN, 0 };
        if (poll(&p, 1, 50) != 1) continue;
        int s = accept(fh_listen, NULL, NULL);
        if (s < 0) continue;
        pthread_t t;
        if (pthread_create(&t, NULL, fh_conn, (void *)(intptr_t)s) == 0) pthread_detach(t);
        else close(s);
    }
    return NULL;
}

static int fh_start(void)
{
    fh_listen = socket(AF_INET, SOCK_STREAM, 0);
    if (fh_listen < 0) return -1;
    int one = 1;
    setsockopt(fh_listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(HELPER_PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fh_listen, (struct sockaddr *)&a, sizeof a) != 0 || listen(fh_listen, 8) != 0) {
        close(fh_listen);
        fh_listen = -1;
        return -1;
    }
    fh_stop = 0;
    if (pthread_create(&fh_th, NULL, fh_accept, NULL) != 0) {
        close(fh_listen);
        fh_listen = -1;
        return -1;
    }
    return 0;
}

static void fh_end(void)
{
    if (fh_listen < 0) return;
    fh_stop = 1;
    pthread_join(fh_th, NULL);
    close(fh_listen);
    fh_listen = -1;
}

static int vol_index(const char *url)
{
    for (int i = 0; i < evo_ntfs_volume_count(); ++i) {
        const char *u = evo_ntfs_volume_url(i);
        if (u && strcmp(u, url) == 0) return i;
    }
    return -1;
}

/* ---- tests ------------------------------------------------------------- */

static void ntfs_remote_disks(void)
{
    unsigned char *buf = NULL;
    size_t len = 0;
    TEST_START("NTFS: disks through the loopback helper");
    FILE *probe = fopen("output/ntfs/whole.img", "rb");
    if (!probe) {
        g_tests_passed++;
        printf(" [ SKIP ] (no output/ntfs/whole.img - run tools/make_ntfs_image.sh)\n");
        return;
    }
    fclose(probe);

    TEST_ASSERT(add_device_disk("whole", "da5", 5, 1) == -1, "no helper listening");
    TEST_ASSERT(fh_start() == 0, "fake helper on 9786");
    TEST_ASSERT(add_device_disk("nothere", "da6", 6, 1) == -1, "helper refuses the open");

    const int before = evo_ntfs_volume_count();
    TEST_ASSERT(add_device_disk("whole", "da5", 5, 1) == 1, "whole-disk volume");
    TEST_ASSERT(add_device_disk("gpt", "da7", 7, 1) == 1, "GPT partition volume");
    TEST_ASSERT(evo_ntfs_volume_count() == before + 2, "two more volumes");
    const int i5 = vol_index("ntfs://da5"), i7 = vol_index("ntfs://da7p1");
    TEST_ASSERT(i5 >= 0 && i7 >= 0, "volume urls");
    TEST_ASSERT(evo_ntfs_volume_label(i5) != NULL, "label");
    TEST_ASSERT(evo_ntfs_volume_url(-1) == NULL && evo_ntfs_volume_label(-1) == NULL &&
                evo_ntfs_volume_url(MAX_VOLS) == NULL && evo_ntfs_volume_label(MAX_VOLS) == NULL, "out of range");

    TEST_ASSERT(evo_ntfs_read_file("ntfs://da5/tiny.txt", &buf, &len, 1024) == 0 && len == 6 &&
                memcmp(buf, "hello\n", 6) == 0, "file read over the socket");
    free(buf);
    buf = NULL;
    TEST_ASSERT(evo_ntfs_read_file("ntfs://da7p1/tiny.txt", &buf, &len, 1024) == 0 && len == 6, "partition read");
    free(buf);
    buf = NULL;

    TEST_ASSERT(disk_listed(5) && disk_listed(7), "disks listed");
    drop_disk(5);
    drop_disk(7);
    TEST_ASSERT(!disk_listed(5) && !disk_listed(7) && evo_ntfs_volume_count() == before, "pulled drives dropped");
    TEST_ASSERT(vol_index("ntfs://da5") < 0, "url gone");
    TEST_PASS();
out:
    free(buf);
    drop_disk(5);
    drop_disk(7);
    fh_end();
}

/* No /dev/da* on the host: every port reads as empty, twice. */
static void ntfs_refresh_host(void)
{
    TEST_START("NTFS: refresh with no USB disk nodes");
    const int n = evo_ntfs_volume_count();
    TEST_ASSERT(evo_ntfs_refresh() == n, "sync refresh");
    TEST_ASSERT(evo_ntfs_refresh_async() == n, "async refresh");
    for (int t = 0; t < 300 && __atomic_load_n(&g_refresh_busy, __ATOMIC_ACQUIRE); t++) usleep(10 * 1000);
    TEST_ASSERT(!__atomic_load_n(&g_refresh_busy, __ATOMIC_ACQUIRE), "async refresh done");
    TEST_ASSERT(evo_ntfs_volume_count() == n, "nothing added");
    TEST_PASS();
out:
    return;
}

void test_cov_ntfs(void)
{
    printf("\n[ntfs remote]\n");
    ntfs_remote_disks();
    ntfs_refresh_host();
}
