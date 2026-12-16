/*
 * evo_pkg_install.c - EVO's package-install helper (addons/src/evo_updater.c sends it).
 *
 * Software Update for a .pkg install: EVO downloads and verifies the release
 * .pkg into its data folder, parks (GPU idle, media released) and sends this
 * payload to the ELF loader. Two things EVO cannot do itself (FW 13.60):
 *   - call the console's installer: in EVO's sandbox libSceAppInstUtil loads
 *     but none of its symbols resolve, by name or NID;
 *   - serve the package to it: the installer closes the running EVO as soon as
 *     it takes the request, before it downloads, so a server in EVO dies first.
 *
 * Request: /data/evoplayer/evo_pkg_install_req holds the staged package path
 * (it must be EVO's own EVO-update.pkg in /data/evoplayer). This payload serves
 * that file on 127.0.0.1 with Range support (the installer refuses a plain path,
 * 0x80B2150F, and the console's web server has no Range, 0x80F00100), hands
 * http://127.0.0.1:<port>/EVO-update.pkg to sceAppInstUtilInstallByPackage and
 * writes "rc=0x<code>" to /data/evoplayer/evo_pkg_install_done. On success it
 * keeps serving until the installer has been idle for 30 s (15 min at most),
 * then exits. The log is /data/evoplayer/evo_pkg_install.log.
 *
 * The MetaInfo layout and its zeroed tail are from ps5upload's
 * payload/include/sceAppInstUtil.h: FW 13.60 reads 8 bytes past icon_url, and
 * anything but 0 there sends the request down the patch path (0x80B2116F).
 * Linked with -lSceIpmi: without it the payload hangs in the loader.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>

#define REQ_PATH  "/data/evoplayer/evo_pkg_install_req"
#define DONE_PATH "/data/evoplayer/evo_pkg_install_done"
#define LOG_PATH  "/data/evoplayer/evo_pkg_install.log"
#define STAGE_DIR "/data/evoplayer/"
#define UPD_PKG_URL_PATH "/EVO-update.pkg"

typedef struct {
    const char *uri;
    const char *ex_uri;
    const char *playgo_scenario_id;
    const char *content_id;
    const char *content_name;
    const char *icon_url;
    uint64_t    unknown_30;     /* 0: a plain install */
    uint64_t    reserved[7];
} meta_t;
_Static_assert(sizeof(meta_t) == 0x70, "MetaInfo needs its zeroed tail");

typedef struct {
    char content_id[0x30];
    int  content_type;
    int  content_platform;
} pkg_info_t;

typedef struct {
    char          languages[30][8];
    char          playgo_scenario_ids[64][3];
    char          content_ids[64][0x30];
    unsigned char unknown[6480];
} playgo_t;

int sceAppInstUtilInitialize(void);
int sceAppInstUtilInstallByPackage(meta_t *, pkg_info_t *, playgo_t *);
int sceKernelDebugOutText(int, const char *);

static meta_t     g_meta;      /* static: the installer may read them after the call */
static pkg_info_t g_info;
static playgo_t   g_playgo;
static char       g_uri[128];
static char       g_path[256];

static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static int    g_open;          /* connections being served */
static int    g_requests;      /* requests answered */
static time_t g_last;          /* when the last connection did something */

static void activity(int delta)
{
    pthread_mutex_lock(&g_mx);
    g_open += delta;
    if (delta == 0) ++g_requests;
    g_last = time(NULL);
    pthread_mutex_unlock(&g_mx);
}

static void note(const char *line)
{
    sceKernelDebugOutText(0, line);
    FILE *f = fopen(LOG_PATH, "a");
    if (f) { fputs(line, f); fclose(f); }
}

static void finish(int rc, const char *why)
{
    char line[512];
    snprintf(line, sizeof line, "evo_pkg_install: %s %s rc=0x%08x %s\n", why, g_uri,
             (unsigned)rc, g_info.content_id);
    note(line);
    FILE *f = fopen(DONE_PATH, "w");
    if (f) { fprintf(f, "rc=0x%08x\n", (unsigned)rc); fclose(f); }
}

static int send_all(int fd, const char *p, size_t n)
{
    while (n) {
        const ssize_t k = send(fd, p, n, 0);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return -1;
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

/* The value of header `name` in an HTTP head (case-insensitive name). */
static int find_header(const char *head, const char *name, char *out, size_t cap)
{
    const size_t nl = strlen(name);
    for (const char *p = strstr(head, "\r\n"); p; p = strstr(p + 2, "\r\n")) {
        const char *l = p + 2;
        if (strncasecmp(l, name, nl) != 0 || l[nl] != ':') continue;
        l += nl + 1;
        while (*l == ' ') ++l;
        size_t i = 0;
        while (l[i] && l[i] != '\r' && i + 1 < cap) { out[i] = l[i]; ++i; }
        out[i] = '\0';
        return 1;
    }
    return 0;
}

static int parse_u64(const char **s, uint64_t *v)
{
    if (**s < '0' || **s > '9') return 0;
    uint64_t x = 0;
    while (**s >= '0' && **s <= '9') x = x * 10 + (uint64_t)(*(*s)++ - '0');
    *v = x;
    return 1;
}

/* One request on a connection: 0 to keep the connection, -1 to drop it. */
static int serve_request(int c, const char *head, char *buf, size_t cap)
{
    char line[160];
    const int is_head = strncmp(head, "HEAD ", 5) == 0;
    const char *path = is_head ? head + 5 : strncmp(head, "GET ", 4) == 0 ? head + 4 : NULL;
    const size_t pl = strlen(UPD_PKG_URL_PATH);
    if (!path || strncmp(path, UPD_PKG_URL_PATH, pl) != 0 || (path[pl] != ' ' && path[pl] != '?')) {
        static const char nf[] = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n";
        return send_all(c, nf, sizeof nf - 1) == 0 ? 0 : -1;
    }
    const int fd = open(g_path, O_RDONLY);
    struct stat sb;
    if (fd < 0 || fstat(fd, &sb) != 0 || sb.st_size <= 0) {
        if (fd >= 0) close(fd);
        static const char ise[] = "HTTP/1.1 500 Error\r\nContent-Length: 0\r\n\r\n";
        send_all(c, ise, sizeof ise - 1);
        return -1;
    }
    const uint64_t size = (uint64_t)sb.st_size;
    uint64_t start = 0, end = size - 1;
    int ranged = 0;
    char rng[64];
    if (find_header(head, "Range", rng, sizeof rng) && strncmp(rng, "bytes=", 6) == 0) {
        const char *r = rng + 6;
        uint64_t a = 0, b = 0;
        if (*r == '-') {                      /* the last N bytes */
            ++r;
            if (parse_u64(&r, &b) && b > 0) { start = b >= size ? 0 : size - b; ranged = 1; }
        } else if (parse_u64(&r, &a) && *r == '-') {
            ++r;
            start = a;
            if (parse_u64(&r, &b) && b < end) end = b;
            ranged = 1;
        }
        if (ranged && (start >= size || start > end)) {
            close(fd);
            const int n = snprintf(line, sizeof line,
                                   "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */%llu\r\n"
                                   "Content-Length: 0\r\n\r\n", (unsigned long long)size);
            return send_all(c, line, (size_t)n) == 0 ? 0 : -1;
        }
    }
    const uint64_t len = end - start + 1;
    int n;
    if (ranged)
        n = snprintf(buf, cap,
                     "HTTP/1.1 206 Partial Content\r\nContent-Type: application/octet-stream\r\n"
                     "Accept-Ranges: bytes\r\nContent-Range: bytes %llu-%llu/%llu\r\nContent-Length: %llu\r\n\r\n",
                     (unsigned long long)start, (unsigned long long)end, (unsigned long long)size,
                     (unsigned long long)len);
    else
        n = snprintf(buf, cap,
                     "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                     "Accept-Ranges: bytes\r\nContent-Length: %llu\r\n\r\n", (unsigned long long)len);
    if (send_all(c, buf, (size_t)n) != 0) { close(fd); return -1; }
    if (is_head) { close(fd); return 0; }
    if (lseek(fd, (off_t)start, SEEK_SET) != (off_t)start) { close(fd); return -1; }
    uint64_t left = len;
    while (left) {
        const size_t want = left < cap ? (size_t)left : cap;
        const ssize_t got = read(fd, buf, want);
        if (got <= 0 || send_all(c, buf, (size_t)got) != 0) { close(fd); return -1; }
        left -= (uint64_t)got;
    }
    close(fd);
    return 0;
}

static void *pkg_conn_thread(void *arg)
{
    const int c = (int)(intptr_t)arg;
    struct timeval tv = { 30, 0 };
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    activity(+1);
    enum { BODY_CAP = 64 * 1024 };
    char *body = (char *)malloc(BODY_CAP);
    char head[4096];
    size_t have = 0;
    while (body) {
        /* Read until a whole head is in; keep what follows for the next request. */
        char *end = NULL;
        while (!(end = (have ? strstr(head, "\r\n\r\n") : NULL))) {
            if (have + 1 >= sizeof head) goto out;
            const ssize_t k = recv(c, head + have, sizeof head - 1 - have, 0);
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) goto out;
            have += (size_t)k;
            head[have] = '\0';
        }
        const size_t used = (size_t)(end - head) + 4;
        const char keep = head[used];
        head[used] = '\0';
        if (serve_request(c, head, body, BODY_CAP) != 0) break;
        activity(0);
        head[used] = keep;
        memmove(head, head + used, have - used);
        have -= used;
        head[have] = '\0';
    }
out:
    free(body);
    close(c);
    activity(-1);
    return NULL;
}

static void *pkg_accept_thread(void *arg)
{
    const int lfd = (int)(intptr_t)arg;
    for (;;) {
        const int c = accept(lfd, NULL, NULL);
        if (c < 0) {
            if (errno == EINTR) continue;
            break;
        }
        pthread_t t;
        if (pthread_create(&t, NULL, pkg_conn_thread, (void *)(intptr_t)c) != 0) {
            close(c);
            continue;
        }
        pthread_detach(t);
    }
    return NULL;
}

/* Serve the package on 127.0.0.1; returns the port, or 0. */
static int start_pkg_server(void)
{
    const int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) return 0;
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    socklen_t al = sizeof a;
    if (bind(lfd, (struct sockaddr *)&a, sizeof a) != 0 || listen(lfd, 8) != 0
        || getsockname(lfd, (struct sockaddr *)&a, &al) != 0) {
        close(lfd);
        return 0;
    }
    pthread_t t;
    if (pthread_create(&t, NULL, pkg_accept_thread, (void *)(intptr_t)lfd) != 0) {
        close(lfd);
        return 0;
    }
    pthread_detach(t);
    return ntohs(a.sin_port);
}


int main(void)
{
    FILE *f = fopen(REQ_PATH, "r");
    if (!f || !fgets(g_path, sizeof g_path, f)) {
        if (f) fclose(f);
        finish(-1, "no request");
        return 1;
    }
    fclose(f);
    unlink(REQ_PATH);
    g_path[strcspn(g_path, "\r\n")] = '\0';
    /* Only EVO's own staged package, nothing else on the console. */
    struct stat sb;
    if (strncmp(g_path, STAGE_DIR, sizeof STAGE_DIR - 1) != 0 || strstr(g_path, "..")
        || strcmp(g_path + strlen(g_path) - strlen(UPD_PKG_URL_PATH), UPD_PKG_URL_PATH) != 0
        || stat(g_path, &sb) != 0 || !S_ISREG(sb.st_mode)) {
        finish(-1, "refused");
        return 1;
    }

    const int port = start_pkg_server();
    if (!port) {
        finish(-1, "no server");
        return 1;
    }
    snprintf(g_uri, sizeof g_uri, "http://127.0.0.1:%d%s", port, UPD_PKG_URL_PATH);
    int rc = sceAppInstUtilInitialize();
    if (rc) {
        finish(rc, "init");
        return 1;
    }
    memset(&g_meta, 0, sizeof g_meta);
    g_meta.uri = g_uri;
    g_meta.ex_uri = "";
    g_meta.playgo_scenario_id = "";
    g_meta.content_id = "";
    g_meta.content_name = "EVO Player";
    g_meta.icon_url = "";
    pthread_mutex_lock(&g_mx);
    g_last = time(NULL);      /* start the idle clock */
    pthread_mutex_unlock(&g_mx);
    rc = sceAppInstUtilInstallByPackage(&g_meta, &g_info, &g_playgo);
    finish(rc, "install");
    if (rc) return 1;

    /* Serve until the installer has had the package and gone quiet. */
    for (int s = 0; s < 15 * 60; ++s) {
        sleep(1);
        pthread_mutex_lock(&g_mx);
        const int idle = g_open == 0 && time(NULL) - g_last >= 30;
        const int served = g_requests;
        pthread_mutex_unlock(&g_mx);
        if (idle) {
            char line[96];
            snprintf(line, sizeof line, "evo_pkg_install: served %d requests, idle - done\n", served);
            note(line);
            return 0;
        }
    }
    note("evo_pkg_install: still busy after 15 min - leaving\n");
    return 0;
}
