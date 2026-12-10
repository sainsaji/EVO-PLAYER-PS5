/*
 * The Web section's engine: BrowserPS5 RN (github.com/ramalhoboss/BrowserPS5,
 * GPL-3.0-or-later), with EVO in the place of BrowserPS5's own title.
 *
 * BrowserPS5 is two halves. Its UIProcess (browser.elf, a payload) runs
 * WebKit, draws the whole browser - pages, tabs, menus, keyboard - into a
 * 1920 x 1080 picture and hands it over in named shared memory. Its title
 * owns the screen and the controller. Here EVO is that title: it shows the
 * picture full screen (ui_kit evo_hui_render_webframe), and sends the
 * controller as BrowserPS5's input events. The protocol is BrowserPS5's
 * poc/browser/title/link.h, written again here from that header; the pad
 * mapping follows poc/hello_page/input.c.
 *
 * Step 1 of docs/ui/browser.md: the WebProcess runs as a payload (BrowserPS5
 * falls back to that when no title hosts it on :9060), it draws on the CPU
 * (no GPU broker for it yet), and page video is decoded in the payload.
 *
 * The files: EVO carries them in /app0/assets/bps5 (tools/fetch_browserps5.sh
 * takes them from a BrowserPS5 release). browser.elf reads its engine and
 * data from fixed /user/homebrew paths, so the first open copies them there
 * (manifest.txt). BrowserPS5's own title (PPSA97024) is never installed.
 */
#include "evo_browser_engine.h"
#include "evo_browser_wire.h"
#include "evo_boot_log.h"
#include "evo_elfldr.h"
#include "evo_gpu_broker.h"
#include "evo_web_host.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>

int sceUserServiceInitialize(const void *params);
int sceUserServiceGetInitialUser(int *user_id);

/* ---- BrowserPS5's link (poc/browser/title/link.h, LINK_VERSION 1) ---- */

#define LINK_PORT 9050
#define LINK_VIEW_SHM "/bps5view"
#define LINK_MAGIC 0x42505335u
#define LINK_VERSION 1
#define LINK_WIDTH 1920
#define LINK_HEIGHT 1080
#define LINK_BUFFERS 3
#define LINK_FRAME_BYTES ((uint64_t)LINK_WIDTH * LINK_HEIGHT * 4)
#define LINK_HEADER_BYTES 4096
#define LINK_VIEW_BYTES (LINK_HEADER_BYTES + LINK_BUFFERS * LINK_FRAME_BYTES)
#define LINK_FRESH 0x100u

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t width, height, stride;
    uint32_t middle;
    uint64_t published;
} link_view_t;

#define LINK_TITLE_SHM "/bps5title"
#define LINK_TITLE_BYTES 4096
#define LINK_TITLE_WAITING 1
#define LINK_TITLE_CONNECTED 2

typedef struct {
    uint32_t magic;
    uint32_t state;
    int32_t pid;
    uint32_t direct_free_mib; /* 0: "a title before it", the browser ignores it */
    uint64_t heartbeat_ms;    /* CLOCK_MONOTONIC */
    uint32_t capture_done;
    uint32_t capture_busy;
    uint32_t ime_ready;       /* 0: the browser uses its own keyboard */
} link_title_t;

enum {
    LINK_HELLO = 1,
    LINK_INPUT,
    LINK_VSYNC,
    LINK_IME_OPEN,
    LINK_IME_DONE,
    LINK_QUIT,
    LINK_AWAY,
    LINK_ENDED,
    LINK_CURSOR,
    LINK_CONFIG,
    LINK_SOUND,
    LINK_FEEL,
    LINK_TRIGGERS,
    LINK_LIGHT,
    LINK_GAMEPAD,
    LINK_CAPTURE,
};
#define LINK_TEXT_MAX 4096

typedef struct {
    uint32_t type;
    uint32_t text_bytes;
    union {
        struct { int32_t user_id; } hello;
        struct { int32_t kind; float x, y, dx, dy; int32_t pressed; } input;
        struct { uint64_t frames; } vsync;
        struct { int32_t kind, enter; } ime_open;
        struct { int32_t ok; } ime_done;
        struct { int32_t away, test, leave; } away;
        struct { int32_t pid, for_away; } ended;
        struct { float x, y; } cursor;
        struct { int32_t cursor_percent, scroll_percent; } config;
        struct { int32_t which, percent; } sound;
        struct { int32_t large, small, ms; } feel;
        struct { int32_t mode, strength; } triggers;
        struct { int32_t on, r, g, b; } light;
        struct { int32_t on; } gamepad;
        struct { int32_t on, seconds; } capture;
    } u;
} link_msg_t;

/* poc/hello_page/input.h */
enum {
    INPUT_MOVE,
    INPUT_BUTTON_DOWN,
    INPUT_BUTTON_UP,
    INPUT_SCROLL,
    INPUT_BACK,
    INPUT_FORWARD,
    INPUT_KEYBOARD,
    INPUT_ENTER,
    INPUT_QUIT,
    INPUT_RADIAL,
    INPUT_TOUCHPAD,
    INPUT_STICK,
    INPUT_PAD,
    INPUT_KEY,
};
#define INPUT_PAD_L2_SHIFT 21
#define INPUT_PAD_R2_SHIFT 25

/* libScePad's bits, as in EVO's PadButtons and BrowserPS5's input.c. */
#define PAD_L3 0x00000002u
#define PAD_R3 0x00000004u
#define PAD_OPTIONS 0x00000008u
#define PAD_UP 0x00000010u
#define PAD_RIGHT 0x00000020u
#define PAD_DOWN 0x00000040u
#define PAD_LEFT 0x00000080u
#define PAD_L2 0x00000100u
#define PAD_R2 0x00000200u
#define PAD_L1 0x00000400u
#define PAD_R1 0x00000800u
#define PAD_TRIANGLE 0x00001000u
#define PAD_CIRCLE 0x00002000u
#define PAD_CROSS 0x00004000u
#define PAD_SQUARE 0x00008000u
#define PAD_TOUCHPAD 0x00100000u
#define PAD_INTERCEPTED 0x80000000u

#define DEAD_ZONE 24
#define CURSOR_SPEED 22.0f
#define SCROLL_SPEED 60.0f
#define DPAD_STEP 120.0f

/* ---- files ---- */

#define BPS5_ASSETS "/app0/assets/bps5"
#define BPS5_ELF BPS5_ASSETS "/browser.elf"
#define BPS5_MANIFEST BPS5_ASSETS "/manifest.txt"
#define BPS5_RUN_LOG "/data/evoplayer/bps5/browser-run.txt"

/* ---- state ---- */

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_send_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_busy;           /* the start worker runs */
static int g_ready;          /* connected, frames flow */
static int g_stop;           /* soft close or leave asked */
static int g_ended;          /* the browser closed the link (its quit) */
static char g_fail[160];
static int g_sock = -1;      /* the link, EVO's end */
static link_view_t *g_view;
static link_title_t *g_title;
static unsigned g_front = 2; /* the UIProcess writes 0, 1 is in the middle */
static unsigned char *g_rgba;
static unsigned long long g_shown, g_taken;
static long long g_copy_us;
static int g_heart_run;

/* the cursor (the title's, input.c) */
static float g_cx = LINK_WIDTH / 2.0f, g_cy = LINK_HEIGHT / 2.0f;
static float g_cursor_speed = CURSOR_SPEED, g_scroll_speed = SCROLL_SPEED;
static int g_raw, g_raw_fresh;
static uint32_t g_old_buttons;

static long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000L;
}

static void set_fail(const char *why)
{
    pthread_mutex_lock(&g_mu);
    snprintf(g_fail, sizeof g_fail, "%s", why);
    pthread_mutex_unlock(&g_mu);
    EVO_LOGE("bps5", "%s", why);
}

static int stopping(void)
{
    pthread_mutex_lock(&g_mu);
    const int s = g_stop;
    pthread_mutex_unlock(&g_mu);
    return s;
}

/* ---- staging: /app0/assets/bps5 -> /user/homebrew ---- */

static int mkdirs_for(const char *path)
{
    char p[512];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; ++s) {
        if (*s != '/') continue;
        *s = 0;
        if (mkdir(p, 0777) != 0 && errno != EEXIST) {
            *s = '/';
            return -1;
        }
        *s = '/';
    }
    return 0;
}

static int copy_file(const char *from, const char *to)
{
    char tmp[600];
    snprintf(tmp, sizeof tmp, "%s.evo-tmp", to);
    FILE *in = fopen(from, "rb");
    if (!in) return -1;
    if (mkdirs_for(to) != 0) {
        fclose(in);
        return -1;
    }
    FILE *out = fopen(tmp, "wb");
    if (!out) {
        fclose(in);
        return -1;
    }
    static unsigned char buf[1 << 20];
    size_t n;
    int bad = 0;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) {
        if (fwrite(buf, 1, n, out) != n || stopping()) {
            bad = 1;
            break;
        }
    }
    if (ferror(in)) bad = 1;
    fclose(in);
    if (fclose(out) != 0) bad = 1;
    if (bad || rename(tmp, to) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* Sends a payload ELF from the image to the ELF loader. */
static int send_elf_file(const char *path, int keep_socket)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    const long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *elf = len > 0 ? (unsigned char *)malloc((size_t)len) : NULL;
    const int ok = elf && fread(elf, 1, (size_t)len, f) == (size_t)len;
    fclose(f);
    if (!ok) {
        free(elf);
        return -1;
    }
    const int s = evo_loopback_connect(EVO_ELFLDR_PORT, 10000);
    if (s < 0) {
        free(elf);
        return -2;
    }
    const int r = evo_sock_send_all(s, elf, (size_t)len);
    free(elf);
    if (r != 0) {
        close(s);
        return -1;
    }
    if (keep_socket) return s;
    close(s);
    return 0;
}

/*
 * manifest.txt: one line per file, "<o|s> <bytes> <absolute path>".
 * o: BrowserPS5's own file, copied when missing or of another size.
 * s: shared with other homebrew (Mesa's libraries, certificates, fonts in
 *    /user/homebrew): copied only when missing, as BrowserPS5's installer does.
 *
 * EVO's title may not write /user (EACCES with the sandbox open), so what is
 * missing goes to BPS5_STAGE first, and the stager payload (helpers/
 * bps5_stage.c, root) moves it into place.
 */
#define BPS5_STAGE "/data/evoplayer/bps5/stage"
#define BPS5_STAGER BPS5_ASSETS "/stage.elf"

/* EVO's title cannot even stat /user, so it remembers what it put there: a
 * copy of the manifest, written once the stager reported no failure. */
#define BPS5_STAGED "/data/evoplayer/bps5/staged-manifest.txt"

static int same_file(const char *a, const char *b)
{
    FILE *fa = fopen(a, "rb"), *fb = fopen(b, "rb");
    int same = fa && fb;
    while (same) {
        const int ca = fgetc(fa), cb = fgetc(fb);
        if (ca != cb) same = 0;
        if (ca == EOF || cb == EOF) break;
    }
    if (fa) fclose(fa);
    if (fb) fclose(fb);
    return same;
}

static int stage_files_once(void);

static int stage_files(void)
{
    if (same_file(BPS5_MANIFEST, BPS5_STAGED)) {
        EVO_LOGI("bps5", "stage: in place since the last open (%s)", BPS5_STAGED);
        return 0;
    }
    const int r = stage_files_once();
    if (r == 0 && copy_file(BPS5_MANIFEST, BPS5_STAGED) != 0)
        EVO_LOGW("bps5", "stage: could not remember the staged manifest (errno %d)", errno);
    return r;
}

static int stage_files_once(void)
{
    FILE *m = fopen(BPS5_MANIFEST, "r");
    if (!m) {
        set_fail("The browser is not in this build of EVO (assets/bps5 is missing)");
        return -1;
    }
    char line[640];
    int staged = 0, kept = 0, failed = 0;
    long long bytes = 0;
    const long long t0 = mono_ms();
    FILE *list = NULL;
    while (fgets(line, sizeof line, m)) {
        char mode = 0;
        long long size = 0;
        char path[512];
        if (sscanf(line, "%c %lld %511s", &mode, &size, path) != 3 || path[0] != '/') continue;
        struct stat st;
        if (stat(path, &st) == 0 && (mode == 's' || (long long)st.st_size == size)) {
            ++kept;
            continue;
        }
        char from[600], to[600];
        snprintf(from, sizeof from, "%s/root%s", BPS5_ASSETS, path);
        snprintf(to, sizeof to, "%s%s", BPS5_STAGE, path);
        if (stat(to, &st) != 0 || (long long)st.st_size != size) {
            if (copy_file(from, to) != 0) {
                ++failed;
                EVO_LOGE("bps5", "stage: could not copy %s to %s (errno %d)", path, BPS5_STAGE, errno);
                if (stopping()) break;
                continue;
            }
        }
        if (!list) {
            mkdirs_for(BPS5_STAGE "/list.txt");
            unlink(BPS5_STAGE "/done.txt");
            list = fopen(BPS5_STAGE "/list.txt", "w");
        }
        if (list) fprintf(list, "%c %lld %s\n", mode, size, path);
        ++staged;
        bytes += size;
    }
    fclose(m);
    if (list) fclose(list);
    EVO_LOGI("bps5", "stage: %d to move (%lld MB), %d already in place, %d failed, %lld ms", staged, bytes >> 20,
             kept, failed, mono_ms() - t0);
    if (failed) {
        set_fail("The browser's files could not be copied to /data/evoplayer");
        return -1;
    }
    if (!staged) return 0;

    const int r = send_elf_file(BPS5_STAGER, 0);
    if (r != 0) {
        set_fail(r == -2 ? "The ELF loader does not answer on port 9021" : "The browser's stager could not be sent");
        return -1;
    }
    const long long until = mono_ms() + 180000;
    while (mono_ms() < until && !stopping()) {
        FILE *d = fopen(BPS5_STAGE "/done.txt", "r");
        if (d) {
            int c = 0, f = 0;
            const int n = fscanf(d, "ok %d %d", &c, &f);
            fclose(d);
            EVO_LOGI("bps5", "stager: %d moved, %d failed, %lld ms in all", c, f, mono_ms() - t0);
            if (n != 2 || f != 0) {
                set_fail("The browser's files could not be put in /user/homebrew (see stage-log.txt)");
                return -1;
            }
            return 0;
        }
        usleep(200000);
    }
    if (!stopping()) set_fail("The browser's stager did not finish in 3 minutes");
    return -1;
}

/* ---- the title's state, which the browser reads before it opens a title ---- */

static void *heartbeat_thread(void *arg)
{
    (void)arg;
    while (__atomic_load_n(&g_heart_run, __ATOMIC_ACQUIRE)) {
        if (g_title) __atomic_store_n(&g_title->heartbeat_ms, (uint64_t)mono_ms(), __ATOMIC_RELEASE);
        usleep(100000);
    }
    return NULL;
}

static int title_state_open(void)
{
    if (!g_title) {
        const int fd = shm_open(LINK_TITLE_SHM, O_RDWR | O_CREAT, 0666);
        if (fd < 0) {
            EVO_LOGE("bps5", "shm_open(%s): errno %d", LINK_TITLE_SHM, errno);
            return -1;
        }
        if (ftruncate(fd, LINK_TITLE_BYTES) != 0) {
            EVO_LOGE("bps5", "ftruncate(%s): errno %d", LINK_TITLE_SHM, errno);
            close(fd);
            return -1;
        }
        void *p = mmap(NULL, LINK_TITLE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (p == MAP_FAILED) {
            EVO_LOGE("bps5", "mmap(%s): errno %d", LINK_TITLE_SHM, errno);
            return -1;
        }
        g_title = (link_title_t *)p;
    }
    memset(g_title, 0, sizeof *g_title);
    g_title->state = LINK_TITLE_WAITING;
    g_title->pid = getpid();
    g_title->heartbeat_ms = (uint64_t)mono_ms();
    __atomic_store_n(&g_title->magic, LINK_MAGIC, __ATOMIC_RELEASE);
    if (!__atomic_load_n(&g_heart_run, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_heart_run, 1, __ATOMIC_RELEASE);
        pthread_t t;
        if (pthread_create(&t, NULL, heartbeat_thread, NULL) == 0) pthread_detach(t);
    }
    return 0;
}

/* The title is gone for the browser: no magic, no heartbeat. */
static void title_state_close(void)
{
    __atomic_store_n(&g_heart_run, 0, __ATOMIC_RELEASE);
    if (g_title) {
        __atomic_store_n(&g_title->magic, 0u, __ATOMIC_RELEASE);
        g_title->state = 0;
    }
}

/* ---- the browser's output (elfldr keeps its stdout on our connection) ---- */

static void *output_thread(void *arg)
{
    const int s = (int)(intptr_t)arg;
    mkdirs_for(BPS5_RUN_LOG);
    FILE *log = fopen(BPS5_RUN_LOG, "w");
    static char buf[8192];
    char line[512];
    size_t ll = 0;
    int lines = 0;
    size_t total = 0;
    for (;;) {
        const ssize_t n = recv(s, buf, sizeof buf, 0);
        if (n == 0) break;
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
            break;
        }
        total += (size_t)n;
        if (log) {
            fwrite(buf, 1, (size_t)n, log);
            fflush(log);
        }
        /* The first lines also go to evo.log, to see a start that fails. */
        for (ssize_t i = 0; i < n && lines < 60; ++i) {
            if (buf[i] == '\n' || ll + 1 >= sizeof line) {
                line[ll] = 0;
                if (ll) EVO_LOGI("bps5", "browser: %s", line);
                ll = 0;
                ++lines;
            } else if (buf[i] != '\r') {
                line[ll++] = buf[i];
            }
        }
    }
    EVO_LOGI("bps5", "the browser's output ended after %zu bytes", total);
    if (log) fclose(log);
    close(s);
    return NULL;
}

static int send_browser(void)
{
    const int s = send_elf_file(BPS5_ELF, 1);
    if (s < 0) {
        set_fail(s == -2 ? "The ELF loader does not answer on port 9021" : "browser.elf could not be sent");
        return -1;
    }
    EVO_LOGI("bps5", "sent browser.elf to elfldr; output -> %s", BPS5_RUN_LOG);
    struct timeval tv = {1, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    pthread_t t;
    if (pthread_create(&t, NULL, output_thread, (void *)(intptr_t)s) == 0)
        pthread_detach(t);
    else
        close(s);
    return 0;
}

/* ---- the link ---- */

static int send_msg(const link_msg_t *msg, const char *text)
{
    pthread_mutex_lock(&g_send_mu);
    const int s = g_sock;
    int r = -1;
    if (s >= 0) {
        r = evo_sock_send_all(s, msg, sizeof *msg);
        if (r == 0 && msg->text_bytes) r = evo_sock_send_all(s, text, msg->text_bytes);
    }
    pthread_mutex_unlock(&g_send_mu);
    return r;
}

static void send_input(int kind, float dx, float dy, int pressed)
{
    link_msg_t m;
    memset(&m, 0, sizeof m);
    m.type = LINK_INPUT;
    m.u.input.kind = kind;
    m.u.input.x = g_cx;
    m.u.input.y = g_cy;
    m.u.input.dx = dx;
    m.u.input.dy = dy;
    m.u.input.pressed = pressed;
    send_msg(&m, NULL);
}

static int connect_ui(int seconds)
{
    const long long give_up = mono_ms() + seconds * 1000LL;
    while (!stopping()) {
        const int s = evo_loopback_connect(LINK_PORT, 5000);
        if (s >= 0) {
            const int one = 1;
            setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
            /* The reader blocks on it; a 1 s timeout lets it see a stop. */
            struct timeval tv = {1, 0};
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            return s;
        }
        if (mono_ms() >= give_up) break;
        usleep(100000);
    }
    return -1;
}

static link_view_t *map_view(void)
{
    for (int tries = 0; tries < 100 && !stopping(); ++tries) {
        const int fd = shm_open(LINK_VIEW_SHM, O_RDWR, 0);
        if (fd >= 0) {
            void *p = mmap(NULL, LINK_VIEW_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            close(fd);
            if (p != MAP_FAILED) {
                link_view_t *v = (link_view_t *)p;
                if (__atomic_load_n(&v->magic, __ATOMIC_ACQUIRE) == LINK_MAGIC && v->version == LINK_VERSION)
                    return v;
                munmap(p, LINK_VIEW_BYTES);
            }
        }
        usleep(100000);
    }
    return NULL;
}

/* 0: read, 1: nothing yet while asked to stop, -1: closed or error */
static int recv_exact(int s, void *buf, size_t n)
{
    size_t got = 0;
    while (got < n) {
        const ssize_t r = recv(s, (char *)buf + got, n - got, 0);
        if (r == 0) return -1;
        if (r < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                if (stopping() && got == 0) return 1;
                continue;
            }
            return -1;
        }
        got += (size_t)r;
    }
    return 0;
}

static void *reader_thread(void *arg)
{
    const int s = (int)(intptr_t)arg;
    static char text[LINK_TEXT_MAX + 1];
    link_msg_t msg;
    long long stop_seen = 0;
    for (;;) {
        const int r = recv_exact(s, &msg, sizeof msg);
        if (r < 0) break;
        if (r == 1) {
            /* asked to leave: give the browser 8 s for its own quit */
            if (!stop_seen) stop_seen = mono_ms();
            if (mono_ms() - stop_seen > 8000) {
                EVO_LOGW("bps5", "the browser did not quit in 8 s: closing the link");
                break;
            }
            continue;
        }
        if (msg.text_bytes > LINK_TEXT_MAX || (msg.text_bytes && recv_exact(s, text, msg.text_bytes) != 0)) break;
        text[msg.text_bytes] = 0;
        if (msg.type == LINK_QUIT) {
            EVO_LOGI("bps5", "the browser is closing");
            break;
        }
        switch (msg.type) {
        case LINK_ENDED:
            EVO_LOGI("bps5", "WebProcess %d ended (for_away %d)", msg.u.ended.pid, msg.u.ended.for_away);
            /* Its GPU client goes once the process is gone (BrowserPS5's title
             * waits 250 ms for the launcher's kill to land first). */
            if (msg.u.ended.pid == (int32_t)getpid()) break; /* EVO's own (step 3): no GPU client */
            usleep(250000);
            evo_gpu_broker_tcp_close_client("its WebProcess ended");
            break;
        case LINK_CURSOR:
            g_cx = msg.u.cursor.x < 0 ? 0 : msg.u.cursor.x > LINK_WIDTH - 1 ? LINK_WIDTH - 1 : msg.u.cursor.x;
            g_cy = msg.u.cursor.y < 0 ? 0 : msg.u.cursor.y > LINK_HEIGHT - 1 ? LINK_HEIGHT - 1 : msg.u.cursor.y;
            break;
        case LINK_CONFIG: {
            int c = msg.u.config.cursor_percent, sp = msg.u.config.scroll_percent;
            c = c < 25 ? 25 : c > 400 ? 400 : c;
            sp = sp < 25 ? 25 : sp > 400 ? 400 : sp;
            g_cursor_speed = CURSOR_SPEED * c / 100.0f;
            g_scroll_speed = SCROLL_SPEED * sp / 100.0f;
            EVO_LOGI("bps5", "stick speeds: cursor %d%%, scrolling %d%%", c, sp);
            break;
        }
        case LINK_GAMEPAD:
            if (msg.u.gamepad.on && !g_raw) g_raw_fresh = 1;
            g_raw = msg.u.gamepad.on ? 1 : 0;
            EVO_LOGI("bps5", "game mode %s", g_raw ? "on" : "off");
            break;
        case LINK_IME_OPEN: {
            /* ime_ready is 0, so this should not come; say no, and the
             * browser uses its own keyboard. */
            link_msg_t d;
            memset(&d, 0, sizeof d);
            d.type = LINK_IME_DONE;
            send_msg(&d, NULL);
            break;
        }
        case LINK_SOUND:
        case LINK_FEEL:
        case LINK_TRIGGERS:
        case LINK_LIGHT:
        case LINK_CAPTURE:
            break; /* not yet: sounds, rumble, triggers, light bar, capture */
        default:
            EVO_LOGI("bps5", "link message %u not handled", msg.type);
            break;
        }
    }
    pthread_mutex_lock(&g_send_mu);
    if (g_sock == s) g_sock = -1;
    pthread_mutex_unlock(&g_send_mu);
    close(s);
    /* A WebProcess inside EVO stops where it is first: none of its threads
     * submits GPU work after this. */
    evo_web_host_freeze();
    /* No more GPU clients, and the last one closed (its work drained) before
     * EVO counts the browser as stopped. */
    evo_gpu_broker_tcp_stop();
    pthread_mutex_lock(&g_mu);
    g_ready = 0;
    g_ended = 1;
    pthread_mutex_unlock(&g_mu);
    title_state_close();
    EVO_LOGI("bps5", "link closed after %llu vsyncs, %llu frames taken", g_shown, g_taken);
    return NULL;
}

static void *start_worker(void *arg)
{
    (void)arg;
    const long long t0 = mono_ms();
    int s = -1;
    link_view_t *v = NULL;
    if (stage_files() != 0) goto out;
    evo_web_host_probe(); /* step 3a, only with its trigger file */
    if (title_state_open() != 0) {
        set_fail("The browser's state could not be shared (shm_open)");
        goto out;
    }
    /* The page process's GPU: EVO's broker, reached through browser.elf's
     * relay of port 9040 (without it, Mesa falls back to softpipe). */
    if (evo_gpu_broker_tcp_start(9040) != 0)
        EVO_LOGW("bps5", "no GPU broker: the pages draw on the CPU");
    if (send_browser() != 0) goto fail_title;
    s = connect_ui(60);
    if (s < 0) {
        if (!stopping()) set_fail("The browser did not start (no answer on port 9050 in 60 s)");
        goto fail_title;
    }
    EVO_LOGI("bps5", "connected to the browser after %lld ms", mono_ms() - t0);
    v = map_view();
    if (!v) {
        if (!stopping()) set_fail("The browser's picture (shared memory) could not be opened");
        goto fail_sock;
    }
    if (!g_rgba) g_rgba = (unsigned char *)malloc(LINK_FRAME_BYTES);
    if (!g_rgba) {
        set_fail("No memory for the browser's picture");
        goto fail_sock;
    }
    pthread_mutex_lock(&g_send_mu);
    g_sock = s;
    pthread_mutex_unlock(&g_send_mu);
    g_view = v;
    g_front = 2;
    g_title->state = LINK_TITLE_CONNECTED;
    {
        int user = -1;
        sceUserServiceInitialize(NULL);
        sceUserServiceGetInitialUser(&user);
        link_msg_t hello;
        memset(&hello, 0, sizeof hello);
        hello.type = LINK_HELLO;
        hello.u.hello.user_id = user;
        send_msg(&hello, NULL);
        pthread_t t;
        if (pthread_create(&t, NULL, reader_thread, (void *)(intptr_t)s) != 0) {
            set_fail("The browser's link thread could not be made");
            goto out;
        }
        pthread_detach(t);
        pthread_mutex_lock(&g_mu);
        g_ready = 1;
        pthread_mutex_unlock(&g_mu);
        EVO_LOGI("bps5", "ready after %lld ms (user 0x%x)", mono_ms() - t0, user);
    }
    goto out;
fail_sock:
    close(s);
fail_title:
    title_state_close();
out:
    pthread_mutex_lock(&g_mu);
    g_busy = 0;
    pthread_mutex_unlock(&g_mu);
    return NULL;
}

/* ---- the engine seam (evo_browser_engine.h) ---- */

void evo_browser_open(void)
{
    pthread_mutex_lock(&g_mu);
    const int active = g_busy || g_ready;
    if (!active) {
        g_busy = 1;
        g_stop = 0;
        g_ended = 0;
        g_fail[0] = 0;
    }
    pthread_mutex_unlock(&g_mu);
    if (active) return;
    g_cx = LINK_WIDTH / 2.0f;
    g_cy = LINK_HEIGHT / 2.0f;
    g_raw = g_raw_fresh = 0;
    g_old_buttons = 0;
    EVO_LOGI("bps5", "opening BrowserPS5");
    pthread_t t;
    if (pthread_create(&t, NULL, start_worker, NULL) != 0) {
        pthread_mutex_lock(&g_mu);
        g_busy = 0;
        pthread_mutex_unlock(&g_mu);
        set_fail("The browser's start thread could not be made");
        return;
    }
    pthread_detach(t);
}

evo_browser_state_t evo_browser_state(char *why, int why_cap)
{
    pthread_mutex_lock(&g_mu);
    evo_browser_state_t st;
    if (g_fail[0])
        st = EVO_BROWSER_FAILED;
    else if (g_ready)
        st = EVO_BROWSER_READY;
    else if (g_busy)
        st = EVO_BROWSER_STARTING;
    else
        st = EVO_BROWSER_OFF;
    if (why && why_cap > 0) snprintf(why, (size_t)why_cap, "%s", g_fail);
    pthread_mutex_unlock(&g_mu);
    return st;
}

int evo_browser_bps5_take_ended(void)
{
    pthread_mutex_lock(&g_mu);
    const int e = g_ended;
    g_ended = 0;
    pthread_mutex_unlock(&g_mu);
    return e;
}

int evo_browser_bps5_owns_pad(void)
{
    pthread_mutex_lock(&g_mu);
    const int r = g_ready && !g_stop;
    pthread_mutex_unlock(&g_mu);
    return r;
}

int evo_browser_frame_shown(void)
{
    pthread_mutex_lock(&g_mu);
    const int r = g_ready && g_view != NULL;
    pthread_mutex_unlock(&g_mu);
    return r;
}

int evo_browser_spike_overlay(void) { return evo_browser_frame_shown(); }

/* The newest picture as RGBA (BrowserPS5 draws B G R A), and the VSYNC the
 * browser paces itself with: one per EVO frame. */
int evo_browser_frame_acquire(evo_browser_frame_t *out)
{
    if (!evo_browser_frame_shown() || !g_rgba) return 0;
    link_view_t *v = g_view;
    /* EVO's loop can run far faster than the screen when little changes
     * (~1000 calls a second seen): the browser paces itself on VSYNC, so at
     * most one per 60 Hz frame. */
    static long long last_vsync;
    const long long now = mono_ms();
    if (now - last_vsync >= 16) {
        last_vsync = now;
        ++g_shown;
        link_msg_t vs;
        memset(&vs, 0, sizeof vs);
        vs.type = LINK_VSYNC;
        vs.u.vsync.frames = g_shown;
        send_msg(&vs, NULL);
    }

    const uint32_t mid = __atomic_load_n(&v->middle, __ATOMIC_ACQUIRE);
    if (!(mid & LINK_FRESH)) return 0;
    g_front = __atomic_exchange_n(&v->middle, g_front, __ATOMIC_ACQ_REL) & ~LINK_FRESH;
    ++g_taken;
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    const uint32_t *src = (const uint32_t *)((const char *)v + LINK_HEADER_BYTES + g_front * LINK_FRAME_BYTES);
    uint32_t *dst = (uint32_t *)g_rgba;
    const size_t n = (size_t)LINK_WIDTH * LINK_HEIGHT;
    for (size_t i = 0; i < n; ++i) {
        const uint32_t p = src[i];
        dst[i] = (p & 0xff00ff00u) | ((p >> 16) & 0xffu) | ((p & 0xffu) << 16);
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    g_copy_us += (long long)(b.tv_sec - a.tv_sec) * 1000000LL + (b.tv_nsec - a.tv_nsec) / 1000L;
    memset(out, 0, sizeof *out);
    out->buf = 0;
    out->seq = (unsigned)g_taken;
    out->pixels = g_rgba;
    out->width = LINK_WIDTH;
    out->height = LINK_HEIGHT;
    out->stride = LINK_WIDTH * 4;
    out->nrects = 1;
    out->rects[0][2] = LINK_WIDTH;
    out->rects[0][3] = LINK_HEIGHT;
    return 1;
}

void evo_browser_frame_release(int buf) { (void)buf; }

void evo_browser_frame_note_copy(long long copy_us, long long bytes)
{
    static long long last_ms, upload_us, frames, swap_last;
    (void)bytes;
    upload_us += copy_us;
    ++frames;
    const long long now = mono_ms();
    if (!last_ms) last_ms = now;
    if (now - last_ms >= 10000) {
        EVO_LOGI("bps5", "frames: %lld new in %.1f s, swap %.2f ms + upload %.2f ms each; %llu vsyncs", frames,
                 (now - last_ms) / 1000.0, frames ? (g_copy_us - swap_last) / 1000.0 / frames : 0.0,
                 frames ? upload_us / 1000.0 / frames : 0.0, g_shown);
        swap_last = g_copy_us;
        last_ms = now;
        upload_us = 0;
        frames = 0;
    }
}

/* -1..1 with a dead zone, squared (input.c axis()). */
static float axis(uint8_t v)
{
    const int d = (int)v - 128;
    if (d > -DEAD_ZONE && d < DEAD_ZONE) return 0;
    float f = (float)((d < 0 ? -d : d) - DEAD_ZONE) / (128 - DEAD_ZONE);
    if (f > 1) f = 1;
    return d < 0 ? -f * f : f * f;
}

static float raw_axis(uint8_t v)
{
    const float f = ((int)v - 128) / 127.0f;
    if (f > -0.06f && f < 0.06f) return 0;
    return f < -1 ? -1 : f > 1 ? 1 : f;
}

/* One controller poll, from EVO's frame loop (input.c input_thread()). */
void evo_browser_bps5_pad(uint32_t buttons, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry, uint8_t l2, uint8_t r2)
{
    if (!evo_browser_bps5_owns_pad()) return;
    uint32_t now = buttons;
    if (now & PAD_INTERCEPTED) {
        now = 0;
        lx = ly = rx = ry = 128;
        l2 = r2 = 0;
    }
    const uint32_t pressed = now & ~g_old_buttons;
    const uint32_t released = g_old_buttons & ~now;

    if (g_raw) {
        static uint32_t last_bits;
        static int last_axes[4];
        if (pressed & PAD_TOUCHPAD) send_input(INPUT_TOUCHPAD, 0, 0, 0);
        const float axes[4] = {raw_axis(lx), raw_axis(ly), raw_axis(rx), raw_axis(ry)};
        const uint32_t bits = (now & 0x0000fffeu) | (uint32_t)(l2 >> 4) << INPUT_PAD_L2_SHIFT |
                              (uint32_t)(r2 >> 4) << INPUT_PAD_R2_SHIFT;
        int changed = g_raw_fresh || bits != last_bits;
        g_raw_fresh = 0;
        for (int i = 0; i < 4; ++i) {
            const int q = (int)(axes[i] * 64);
            if (q != last_axes[i]) {
                last_axes[i] = q;
                changed = 1;
            }
        }
        if (changed) {
            last_bits = bits;
            link_msg_t m;
            memset(&m, 0, sizeof m);
            m.type = LINK_INPUT;
            m.u.input.kind = INPUT_PAD;
            m.u.input.x = axes[0];
            m.u.input.y = axes[1];
            m.u.input.dx = axes[2];
            m.u.input.dy = axes[3];
            m.u.input.pressed = (int32_t)bits;
            send_msg(&m, NULL);
        }
        g_old_buttons = now;
        return;
    }

    const float mx = axis(lx) * g_cursor_speed, my = axis(ly) * g_cursor_speed;
    if (mx || my) {
        g_cx += mx;
        g_cy += my;
        g_cx = g_cx < 0 ? 0 : g_cx > LINK_WIDTH - 1 ? LINK_WIDTH - 1 : g_cx;
        g_cy = g_cy < 0 ? 0 : g_cy > LINK_HEIGHT - 1 ? LINK_HEIGHT - 1 : g_cy;
        send_input(INPUT_MOVE, 0, 0, !!(now & PAD_CROSS));
    }
    if (pressed & PAD_CROSS) send_input(INPUT_BUTTON_DOWN, 0, 0, 1);
    if (released & PAD_CROSS) send_input(INPUT_BUTTON_UP, 0, 0, 0);

    const float sx = axis(rx) * g_scroll_speed, sy = axis(ry) * g_scroll_speed;
    if (sx || sy) send_input(INPUT_SCROLL, sx, sy, 0);
    float px = 0, py = 0;
    if (pressed & PAD_UP) py -= DPAD_STEP;
    if (pressed & PAD_DOWN) py += DPAD_STEP;
    if (pressed & PAD_LEFT) px -= DPAD_STEP;
    if (pressed & PAD_RIGHT) px += DPAD_STEP;
    if (px || py) send_input(INPUT_SCROLL, px, py, 1);

    if (pressed & PAD_CIRCLE) send_input(INPUT_BACK, 0, 0, 0);
    if (pressed & PAD_L1) send_input(INPUT_BACK, -1, 0, 0);
    if (pressed & PAD_R1) send_input(INPUT_FORWARD, 0, 0, 0);
    if (pressed & PAD_TRIANGLE) send_input(INPUT_KEYBOARD, 0, 0, 0);
    if (pressed & PAD_SQUARE) send_input(INPUT_ENTER, 0, 0, 0);
    {
        /* square held repeats, as a key held on a keyboard (INPUT_SQUARE_REPEAT):
         * after ~450 ms, then every ~64 ms, at 60 polls a second */
        static unsigned polls;
        if (now & PAD_SQUARE) {
            ++polls;
            if (polls >= 28 && (polls - 28) % 4 == 0) send_input(INPUT_ENTER, 1, 0, 0);
        } else {
            polls = 0;
        }
    }
    if (pressed & PAD_L2) send_input(INPUT_RADIAL, -1, 0, 1);
    if (released & PAD_L2) send_input(INPUT_RADIAL, -1, 0, 0);
    if (pressed & PAD_R2) send_input(INPUT_RADIAL, 1, 0, 1);
    if (released & PAD_R2) send_input(INPUT_RADIAL, 1, 0, 0);
    if (pressed & PAD_TOUCHPAD) send_input(INPUT_TOUCHPAD, 0, 0, 0);
    if (pressed & PAD_L3) send_input(INPUT_STICK, -1, 0, 1);
    if (pressed & PAD_R3) send_input(INPUT_STICK, 1, 0, 1);
    if (pressed & PAD_OPTIONS) send_input(INPUT_QUIT, 0, 0, 0);
    g_old_buttons = now;
}

/* Soft close: ask the browser to quit its own clean way (LINK_AWAY leave),
 * as BrowserPS5's title does when the home screen comes over it. */
void evo_browser_engine_stop(void)
{
    pthread_mutex_lock(&g_mu);
    const int was = g_stop;
    g_stop = 1;
    const int ready = g_ready;
    pthread_mutex_unlock(&g_mu);
    if (was || !ready) return;
    link_msg_t m;
    memset(&m, 0, sizeof m);
    m.type = LINK_AWAY;
    m.u.away.away = 1;
    m.u.away.leave = 1;
    send_msg(&m, NULL);
    EVO_LOGI("bps5", "asked the browser to quit (soft close)");
}

/* Before EVO parks: the browser gone and no GPU client left. On a timeout the
 * GPU client is closed anyway (its work drained) so nothing submits after the
 * park. */
int evo_browser_engine_wait_stopped(int timeout_ms)
{
    const long long until = mono_ms() + timeout_ms;
    for (;;) {
        pthread_mutex_lock(&g_mu);
        const int done = !g_busy && !g_ready;
        pthread_mutex_unlock(&g_mu);
        if (done && evo_gpu_broker_tcp_idle()) return 1;
        if (mono_ms() >= until) {
            EVO_LOGW("bps5", "soft close: the browser did not stop in %d ms: closing its GPU client", timeout_ms);
            evo_web_host_freeze();
            evo_gpu_broker_tcp_stop();
            return 0;
        }
        usleep(20000);
    }
}

int evo_browser_engine_running(void)
{
    pthread_mutex_lock(&g_mu);
    const int r = g_ready;
    pthread_mutex_unlock(&g_mu);
    return r;
}

/* The old spike's boot trigger: nothing starts at boot now. */
void evo_browser_engine_boot(void) {}
int evo_browser_engine_start(const char *broker_elf_path)
{
    (void)broker_elf_path;
    evo_browser_open();
    return 0;
}

/* EVO's own browser chrome drove these; BrowserPS5 has its own, so they do
 * nothing. */
void evo_browser_load(const char *url) { (void)url; }
void evo_browser_nav(int op) { (void)op; }
void evo_browser_pointer(int x, int y, int action, int button)
{
    (void)x; (void)y; (void)action; (void)button;
}
void evo_browser_scroll(int x, int y, int dx, int dy)
{
    (void)x; (void)y; (void)dx; (void)dy;
}
void evo_browser_key(unsigned key_code, unsigned modifiers, int pressed, const char *text)
{
    (void)key_code; (void)modifiers; (void)pressed; (void)text;
}
void evo_browser_text(const char *utf8) { (void)utf8; }
void evo_browser_resize(int width, int height) { (void)width; (void)height; }
void evo_browser_set_visible(int visible) { (void)visible; }
int evo_browser_poll_event(evo_browser_event_t *ev)
{
    (void)ev;
    return 0;
}
