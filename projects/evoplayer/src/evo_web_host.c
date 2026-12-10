/* BrowserPS5's WebProcess inside EVO's title (docs/planning/webprocess-in-title.md).
 *
 * Step 3a: load the engine's libraries into the title and bind their
 * imports, without running WebKit. Only when /data/evoplayer/bps5/web-in-title
 * exists; "init" in that file also runs their initialisers. */
#include "evo_web_host.h"

#include "evo_boot_log.h"
#include "evo_elf_loader.h"
#include "evo_webkit_imports.h"
#include "evo_webkit_memory.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

int32_t sceKernelAvailableFlexibleMemorySize(size_t *available);

#define LIB_DIR "/app0/assets/bps5/root/user/homebrew/lib/"
#define TRIGGER "/data/evoplayer/bps5/web-in-title"
#define STDERR_PATH "/data/evoplayer/bps5/web-stderr.txt"

static int g_probed;

/* ---- the IPC end in a title (binary patch of the pinned engine) ----
 *
 * BrowserPS5's title calls ipc_transport_title_mode() and
 * ipc_transport_endpoint_from_line() (poc/webkit/ipc-transport). In the
 * release's libWebKitFull.so both were dropped at link time (nothing inside
 * called them), so EVO does what they do in a title: set the transport's
 * no_dup flag (dup() is refused in a title) and meet the UIProcess at once
 * through connect_now(port, secret), which dials 127.0.0.1:port, sends the
 * secret and marks the socket CONNECTED in the transport's table. Both are
 * still in the library; their places below were found by disassembly
 * (connect_now holds the "descriptor %d is past the table" note; __wrap_dup
 * starts by testing no_dup). They hold only for BrowserPS5 RN v1.0.0-rc17's
 * libWebKitFull.so.SOVERSION (165555336 bytes, sha256 f41d62be8521bb03
 * c1d393670ebcc5ff6a883128a9f54e452eea4b2b35de2aba): the size and the
 * bytes at both places are checked first, and any other build is refused
 * (the WebProcess then runs as a payload, as before). A fork of BrowserPS5
 * that exports the two functions will replace this. */

#define RC17_SIZE 165555336LL
#define RC17_CONNECT_NOW 0x5fd4050u /* static int connect_now(uint16_t port, uint64_t secret) */
#define RC17_WRAP_DUP 0x5fd4e30u    /* int __wrap_dup(int): cmpb $0, no_dup(%rip) */
#define RC17_NO_DUP 0xa0407fcu      /* static int no_dup, kept as a byte */

static const unsigned char k_connect_now_sig[] = {
    0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48,
    0x83, 0xec, 0x18, 0xe8, 0x9a, 0x2a, 0x00, 0x00, 0x89, 0xc3, 0xb8, 0xff, 0xff, 0xff,
    0xff, 0x85, 0xdb, 0x0f, 0x88, 0x54, 0x01, 0x00, 0x00, 0x81, 0xfb, 0x00};
static const unsigned char k_wrap_dup_sig[] = {0x80, 0x3d, 0xc5, 0xb9, 0x06, 0x04, 0x00, 0x74,
                                               0x59, 0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53};

typedef int (*connect_now_fn)(uint16_t port, uint64_t secret);
static connect_now_fn g_connect_now;

static long long file_size(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    const off_t end = lseek(fd, 0, SEEK_END);
    close(fd);
    return (long long)end;
}

/* Checks the build and turns the transport's title mode on. 0 when ready. */
static int ipc_title_mode(evo_elf_lib_t *webkit, const char *path)
{
    uint8_t *base = evo_elf_base(webkit);
    const long long size = file_size(path);
    if (size != RC17_SIZE || memcmp(base + RC17_CONNECT_NOW, k_connect_now_sig, sizeof k_connect_now_sig) ||
        memcmp(base + RC17_WRAP_DUP, k_wrap_dup_sig, sizeof k_wrap_dup_sig)) {
        EVO_LOGE("webhost", "the engine is not the pinned rc17 build (%lld bytes): no WebProcess in the title", size);
        return -1;
    }
    volatile uint8_t *no_dup = base + RC17_NO_DUP;
    const uint8_t was = *no_dup;
    *no_dup = 1;
    g_connect_now = (connect_now_fn)(void *)(base + RC17_CONNECT_NOW);
    EVO_LOGI("webhost", "IPC title mode on (no_dup %u -> 1, connect_now at %p)", was, (void *)g_connect_now);
    return 0;
}

/* ipc_transport_endpoint_from_line() in a title: "BPS5RV1 <port> <secret hex>". */
int evo_web_host_endpoint_from_line(const char *line)
{
    unsigned port = 0;
    unsigned long long secret = 0;
    if (!g_connect_now || strncmp(line, "BPS5RV1 ", 8) || strlen(line) >= 64 ||
        sscanf(line + 8, "%u %llx", &port, &secret) != 2 || !port || port > 65535) {
        errno = EINVAL;
        return -1;
    }
    return g_connect_now((uint16_t)port, (uint64_t)secret);
}

/* ---- the engine's own syscall instructions (rc17 builds only) ----
 *
 * An app module that runs the syscall instruction outside libkernel is ended
 * by the system (0xa002030a SYSTEM_ILLEGAL_FUNCTION_CALL: EVO, 2026-12-05,
 * when zink mapped its first buffer through libEGL's own mmap). These are
 * every place in the two payload-built libraries that does (llvm-objdump
 * scan, output/bps5/scan_syscall.sh; RADV, built here, has none). Each entry
 * is checked byte for byte, then overwritten with a jump to EVO's version
 * (evo_webkit_shims.c), before any initialiser runs. */

int32_t sceKernelMprotect(const void *address, size_t length, int protection);
int evo_wk_sys_enosys(void);
int evo_wk_sys_eperm(void);
void *evo_wk_sys_shmat(void);
int evo_wk_sys_dup(int fd);
int evo_wk_sys_fchown(void);
int evo_wk_sys_mprotect(void *addr, size_t len, int prot);
int evo_wk_sys_thr_self(long *id);
int evo_wk_sys_clock_nanosleep(void);
int evo_wk_sys_ppoll(void);
int evo_wk_sys_pipe2(void);
long evo_wk_sys_syscall(void);
void *evo_wk_mmap(void);
int evo_wk_readlink(void);

#define EGL_RC17_SIZE 22278392LL

typedef struct {
    uint32_t off;
    unsigned char sig[7];
    void *to;
    const char *what;
} raw_sys_patch_t;

static int apply_raw_patches(evo_elf_lib_t *lib, const raw_sys_patch_t *p, int n, int prot_after, const char *name)
{
    uint8_t *base = evo_elf_base(lib);
    for (int i = 0; i < n; i++)
        if (memcmp(base + p[i].off, p[i].sig, sizeof p[i].sig)) {
            EVO_LOGE("webhost", "%s: %s at +0x%x is not the expected code: no WebProcess in the title", name, p[i].what,
                     p[i].off);
            return -1;
        }
    for (int i = 0; i < n; i++) {
        uint8_t *at = base + p[i].off;
        uint8_t *page = (uint8_t *)((uintptr_t)at & ~(uintptr_t)0x3fff);
        const size_t span = (size_t)((at + 16 - page + 0x3fff) & ~(size_t)0x3fff);
        if (sceKernelMprotect(page, span, 7) != 0) {
            EVO_LOGE("webhost", "%s: no write access to patch %s", name, p[i].what);
            return -1;
        }
        const uint64_t to = (uint64_t)(uintptr_t)p[i].to;
        at[0] = 0xff; /* jmp *0(%rip) */
        at[1] = 0x25;
        memset(at + 2, 0, 4);
        memcpy(at + 6, &to, 8);
        sceKernelMprotect(page, span, prot_after);
    }
    EVO_LOGI("webhost", "%s: %d syscall instruction place(s) now go through EVO", name, n);
    return 0;
}

#define MOVRAX(n) {0x48, 0xc7, 0xc0, (unsigned char)((n) & 0xff), (unsigned char)((n) >> 8), 0, 0}
#define GENERIC_SIG {0x48, 0x89, 0xf8, 0x48, 0x89, 0xf7, 0x48}

static int patch_raw_syscalls(evo_elf_lib_t *egl, const char *egl_path, evo_elf_lib_t *webkit)
{
    if (file_size(egl_path) != EGL_RC17_SIZE) {
        EVO_LOGE("webhost", "libEGL.so.1 is not the pinned rc17 build: no WebProcess in the title");
        return -1;
    }
    const raw_sys_patch_t egl_p[] = {
        {0x7cf240, MOVRAX(228), (void *)evo_wk_sys_shmat, "shmat"},
        {0x7cf250, MOVRAX(230), (void *)evo_wk_sys_enosys, "shmdt"},
        {0x7cf260, MOVRAX(231), (void *)evo_wk_sys_enosys, "shmget"},
        {0x7cf270, MOVRAX(512), (void *)evo_wk_sys_enosys, "shmctl"},
        {0x7cf280, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41}, (void *)evo_wk_mmap, "mmap"},
    };
    const raw_sys_patch_t wk_p[] = {
        {0x1520510, GENERIC_SIG, (void *)evo_wk_sys_syscall, "syscall"},
        {0x1520530, GENERIC_SIG, (void *)evo_wk_sys_syscall, "__syscall"},
        {0x1520550, MOVRAX(9), (void *)evo_wk_sys_eperm, "link"},
        {0x1520560, MOVRAX(41), (void *)evo_wk_sys_dup, "dup"},
        {0x1520570, MOVRAX(57), (void *)evo_wk_sys_eperm, "symlink"},
        {0x1520580, MOVRAX(58), (void *)evo_wk_readlink, "readlink"},
        {0x1520590, MOVRAX(123), (void *)evo_wk_sys_fchown, "fchown"},
        {0x15205a0, MOVRAX(244), (void *)evo_wk_sys_clock_nanosleep, "clock_nanosleep"},
        {0x15205b0, MOVRAX(247), (void *)evo_wk_sys_enosys, "clock_getcpuclockid2"},
        {0x15205c0, MOVRAX(397), (void *)evo_wk_sys_enosys, "fstatfs"},
        {0x15205d0, MOVRAX(432), (void *)evo_wk_sys_thr_self, "thr_self"},
        {0x15205e0, MOVRAX(545), (void *)evo_wk_sys_ppoll, "ppoll"},
        {0x15205f0, MOVRAX(547), (void *)evo_wk_sys_enosys, "utimensat"},
        {0x2d9550, {0x55, 0x48, 0x89, 0xe5, 0x53, 0x50, 0x89}, (void *)evo_wk_sys_mprotect, "mprotect"},
    };
    if (apply_raw_patches(egl, egl_p, (int)(sizeof egl_p / sizeof egl_p[0]), 7, "libEGL.so.1")) return -1;
    return apply_raw_patches(webkit, wk_p, (int)(sizeof wk_p / sizeof wk_p[0]), 7, "libWebKitFull");
}

static long flexible_mb(void)
{
    size_t free_bytes = 0;
    sceKernelAvailableFlexibleMemorySize(&free_bytes);
    return (long)(free_bytes >> 20);
}

static void probe_dup(void)
{
    int fd = open(TRIGGER, O_RDONLY);
    if (fd < 0) return;
    errno = 0;
    int copy = dup(fd);
    EVO_LOGI("webhost", "dup() in the title: %s (errno %d)", copy >= 0 ? "works" : "refused", copy >= 0 ? 0 : errno);
    if (copy >= 0) close(copy);
    close(fd);
}

/* ---- RADV in the title: list the GPU (an instance only: nothing is submitted) ---- */

#define RADV_PATH "/app0/assets/radv/libvulkan_radeon_evo.so"

typedef struct {
    int sType;
    const void *pNext;
    const char *app;
    uint32_t app_version;
    const char *engine;
    uint32_t engine_version;
    uint32_t api_version;
} vk_app_info_t;
typedef struct {
    int sType;
    const void *pNext;
    uint32_t flags;
    const vk_app_info_t *app;
    uint32_t layer_count;
    const char *const *layers;
    uint32_t extension_count;
    const char *const *extensions;
} vk_instance_info_t;

void *evo_wk_vkGetInstanceProcAddr(void *instance, const char *name);

static void radv_smoke_test(void)
{
    typedef int (*create_fn)(const vk_instance_info_t *, const void *, void **);
    typedef int (*enum_fn)(void *, uint32_t *, void **);
    typedef void (*props_fn)(void *, void *);
    typedef void (*destroy_fn)(void *, const void *);
    create_fn create = (create_fn)evo_wk_vkGetInstanceProcAddr(NULL, "vkCreateInstance");
    if (!create) {
        EVO_LOGE("webhost", "3c: RADV gives no vkCreateInstance");
        return;
    }
    const vk_app_info_t app = {0, NULL, "EVO", 1, "EVO", 1, (1u << 22) | (3u << 12)};
    const vk_instance_info_t info = {1, NULL, 0, &app, 0, NULL, 0, NULL};
    void *instance = NULL;
    int rc = create(&info, NULL, &instance);
    if (rc || !instance) {
        EVO_LOGE("webhost", "3c: vkCreateInstance: %d", rc);
        return;
    }
    enum_fn enumerate = (enum_fn)evo_wk_vkGetInstanceProcAddr(instance, "vkEnumeratePhysicalDevices");
    props_fn props = (props_fn)evo_wk_vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties");
    destroy_fn destroy = (destroy_fn)evo_wk_vkGetInstanceProcAddr(instance, "vkDestroyInstance");
    void *devs[4] = {0};
    uint32_t n = 4;
    rc = enumerate ? enumerate(instance, &n, devs) : -1;
    if (rc == 0 && n > 0 && props) {
        static unsigned char p[4096]; /* VkPhysicalDeviceProperties: deviceName at 20 */
        memset(p, 0, sizeof p);
        props(devs[0], p);
        uint32_t api;
        memcpy(&api, p, 4);
        EVO_LOGI("webhost", "3c: RADV in the title: %u device(s), \"%s\", Vulkan %u.%u", n, (const char *)p + 20,
                 api >> 22, (api >> 12) & 0x3ff);
    } else {
        EVO_LOGE("webhost", "3c: vkEnumeratePhysicalDevices: %d (%u devices)", rc, n);
    }
    if (destroy) destroy(instance, NULL);
}

/* ---- 3c: the WebProcess in the title ----
 *
 * BrowserPS5's poc/browser/title/web_host.cpp, written again for EVO. The
 * UIProcess's process launcher asks 127.0.0.1:9060 first (web_host_proto.h):
 * "BPS5WEB1 <id> BPS5RV1 <port> <secret>\n", answered "OK <pid>\n" (it runs
 * here) or "NO <why>\n" (the launcher starts it as a payload, as before). A
 * media title may not listen, so EVO keeps a call open to browser.elf's relay
 * on 9160 (poc/common/title_link.h): one byte 'T' on it means a launcher came,
 * and from then on the relay passes the bytes between the two. The first
 * request gets the WebProcess in EVO, every later one NO. */

#define WEB_HOST_PORT 9060
#define TITLE_LINK_OFFSET 100
#define TITLE_LINK_HELLO 'T'
#define WEB_MAGIC "BPS5WEB1 "
#define WEB_LINE_MAX 160
#define WEB_STACK_BYTES (16u << 20)
#define WEB_HOME "/data/evoplayer/bps5/web"
#define WEB_FONTS_CONF WEB_HOME "/fonts.conf"

typedef int (*web_main_fn)(int, char **);
typedef void (*set_conn_fn)(int);
static web_main_fn g_web_main;
static set_conn_fn g_set_conn;
static int g_web_started;
static char g_identifier[32];
static char g_connection[16];

/* The title cannot read /user: the fonts EVO carries in /app0, the console's
 * own for Chinese, Japanese and Korean, a cache in /data. */
static void write_fonts_conf(void)
{
    mkdir("/data/evoplayer/bps5", 0755);
    mkdir(WEB_HOME, 0700);
    mkdir(WEB_HOME "/fontcache", 0700);
    FILE *f = fopen(WEB_FONTS_CONF, "w");
    if (!f) {
        EVO_LOGE("webhost", "3c: %s: errno %d", WEB_FONTS_CONF, errno);
        return;
    }
    fputs("<?xml version=\"1.0\"?>\n<!DOCTYPE fontconfig SYSTEM \"urn:fontconfig:fonts.dtd\">\n<fontconfig>\n"
          "  <dir>/app0/assets/bps5/root/user/homebrew/share/fonts</dir>\n"
          "  <dir>/data/homebrew/PPSA97024/fonts</dir>\n"
          "  <dir>/preinst/common/font</dir>\n"
          "  <cachedir>" WEB_HOME "/fontcache</cachedir>\n"
          "  <alias><family>sans-serif</family><prefer><family>DejaVu Sans</family></prefer></alias>\n"
          "  <alias><family>serif</family><prefer><family>DejaVu Serif</family></prefer></alias>\n"
          "  <alias><family>monospace</family><prefer><family>DejaVu Sans Mono</family></prefer></alias>\n"
          "</fontconfig>\n",
          f);
    fclose(f);
}

static void *web_process(void *arg)
{
    (void)arg;
    evo_webkit_shims_note_thread();
    char program[] = "WebProcess";
    char *argv[] = {program, g_identifier, g_connection, NULL};
    EVO_LOGI("webhost", "3c: WebProcess %s starts in the title (connection %s), flexible %ld MB free", g_identifier,
             g_connection, flexible_mb());
    const int code = g_web_main(3, argv);
    /* Never let this thread end: ending it runs WebKit's main-thread teardown
     * with its other threads still there (BrowserPS5 2026-11-06: an assert,
     * then a kill of the title with the GPU open). */
    EVO_LOGW("webhost", "3c: WebProcessMain returned %d: its thread parks", code);
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, NULL);
    for (;;) sleep(3600);
    return NULL;
}

static void answer(int s, const char *line)
{
    (void)!write(s, line, strlen(line));
}

/* One request on a connection the relay passed on. */
static void serve(int s)
{
    char line[WEB_LINE_MAX];
    size_t got = 0;
    while (got + 1 < sizeof line) {
        struct pollfd p = {s, POLLIN, 0};
        if (poll(&p, 1, 5000) != 1 || read(s, line + got, 1) != 1) break;
        if (line[got++] == '\n') break;
    }
    line[got] = 0;
    const size_t magic = strlen(WEB_MAGIC);
    char id[32];
    int offset = 0;
    if (got < magic || strncmp(line, WEB_MAGIC, magic) || sscanf(line + magic, "%31s %n", id, &offset) != 1 ||
        !offset) {
        EVO_LOGW("webhost", "3c: a request that is not ours (%zu bytes)", got);
        answer(s, "NO not a request\n");
        return;
    }
    if (g_web_started) {
        EVO_LOGI("webhost", "3c: WebProcess %s: one runs in EVO already, the launcher starts it", id);
        answer(s, "NO one runs in the title already\n");
        return;
    }
    errno = 0;
    const int fd = evo_web_host_endpoint_from_line(line + magic + offset);
    if (fd < 0) {
        char no[96];
        snprintf(no, sizeof no, "NO meeting the UIProcess: errno %d\n", errno);
        EVO_LOGE("webhost", "3c: WebProcess %s: %s", id, no + 3);
        answer(s, no);
        return;
    }
    snprintf(g_identifier, sizeof g_identifier, "%s", id);
    snprintf(g_connection, sizeof g_connection, "%d", fd);
    g_set_conn(fd);
    setenv("HOME", WEB_HOME, 1);
    setenv("FONTCONFIG_FILE", WEB_FONTS_CONF, 1);
    setenv("GST_DEBUG", "0", 0);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, WEB_STACK_BYTES);
    pthread_t thread;
    const int err = pthread_create(&thread, &attr, web_process, NULL);
    pthread_attr_destroy(&attr);
    if (err) {
        EVO_LOGE("webhost", "3c: WebProcess %s: no thread (%d)", id, err);
        close(fd);
        answer(s, "NO no thread for it\n");
        return;
    }
    pthread_detach(thread);
    g_web_started = 1;
    char ok[32];
    snprintf(ok, sizeof ok, "OK %d\n", (int)getpid());
    answer(s, ok);
    EVO_LOGI("webhost", "3c: WebProcess %s runs in EVO (IPC end %d)", id, fd);
}

/* A call to the relay, held until a launcher comes (title_link_dial()). */
static int link_dial(void)
{
    for (;;) {
        const int s = socket(AF_INET, SOCK_STREAM, 0);
        if (s < 0) {
            usleep(200000);
            continue;
        }
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_port = htons(WEB_HOST_PORT + TITLE_LINK_OFFSET);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (connect(s, (struct sockaddr *)&a, sizeof a)) { /* connect-ok: loopback, browser.elf's relay */
            close(s);
            usleep(200000);
            continue;
        }
        const int yes = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
        char hello = 0;
        if (read(s, &hello, 1) == 1 && hello == TITLE_LINK_HELLO) return s;
        close(s);
        usleep(200000);
    }
}

static void *host(void *arg)
{
    (void)arg;
    EVO_LOGI("webhost", "3c: EVO hosts the WebProcess: calling browser.elf's relay on %d",
             WEB_HOST_PORT + TITLE_LINK_OFFSET);
    for (;;) {
        const int s = link_dial();
        serve(s);
        close(s);
    }
    return NULL;
}

static void web_host_start(void)
{
    write_fonts_conf();
    pthread_t thread;
    if (pthread_create(&thread, NULL, host, NULL) == 0) pthread_detach(thread);
}

int evo_web_host_freeze(void)
{
    if (!g_web_started) return 0;
    const int stopped = evo_webkit_shims_freeze();
    EVO_LOGI("webhost", "3d: %d thread(s) of the engine stopped for EVO's close", stopped);
    return stopped;
}

void evo_web_host_probe(void)
{
    if (g_probed) return;
    char mode[32] = "";
    int fd = open(TRIGGER, O_RDONLY);
    if (fd < 0) return;
    ssize_t n = read(fd, mode, sizeof mode - 1);
    close(fd);
    mode[n > 0 ? n : 0] = 0;
    g_probed = 1;
    const int run_init = strstr(mode, "init") != NULL;
    EVO_LOGI("webhost", "3a: loading the engine into the title (%s), flexible %ld MB free",
             run_init ? "with initialisers" : "no initialisers", flexible_mb());
    probe_dup();
    evo_webkit_memory_selftest(); /* step 3b */
    FILE *out = fopen(STDERR_PATH, "w");
    if (out) setvbuf(out, NULL, _IOLBF, 0);
    evo_webkit_shims_set_output(out);
    /* RADV first: libEGL's zink asks for Vulkan through the shim. */
    {
        char err[200] = "";
        evo_elf_stats_t st;
        evo_elf_lib_t *radv = evo_elf_load(RADV_PATH, "libvulkan_radeon_evo.so", evo_webkit_import_lookup, &st, err,
                                           sizeof err);
        if (!radv) {
            EVO_LOGE("webhost", "3c: %s", err);
            return;
        }
        evo_elf_run_init(radv);
        evo_webkit_shims_set_vulkan(evo_elf_sym(radv, "vk_icdGetInstanceProcAddr"),
                                    evo_elf_sym(radv, "vk_common_GetDeviceProcAddr"));
        radv_smoke_test();
        if (strstr(mode, "gputest")) { /* EXPERIMENT: RADV GPU work without WebKit */
            void evo_radv_fill_test(void);
            evo_radv_fill_test();
            return;
        }
    }
    static const char *const libs[][2] = {
        {LIB_DIR "libEGL.so.1", "libEGL.so.1"},
        {LIB_DIR "libWebKitFull.so.SOVERSION", "libWebKitFull.so.SOVERSION"},
    };
    evo_elf_lib_t *loaded[2] = {0};
    for (int i = 0; i < 2; i++) {
        char err[200] = "";
        evo_elf_stats_t st;
        loaded[i] = evo_elf_load(libs[i][0], libs[i][1], evo_webkit_import_lookup, &st, err, sizeof err);
        if (!loaded[i]) {
            EVO_LOGE("webhost", "3a: %s", err);
            return;
        }
    }
    void *main_fn = evo_elf_sym(loaded[1], "_ZN6WebKit14WebProcessMainEiPPc");
    void *set_conn = evo_elf_sym(loaded[1], "_ZN11PlayStation23setConnectionIdentifierEi");
    EVO_LOGI("webhost", "3a: WebProcessMain at %p, setConnectionIdentifier at %p, flexible %ld MB free", main_fn,
             set_conn, flexible_mb());
    if (!run_init) return;
    if (patch_raw_syscalls(loaded[0], libs[0][0], loaded[1]) != 0) return;
    for (int i = 0; i < 2; i++) evo_elf_run_init(loaded[i]);
    EVO_LOGI("webhost", "3a: initialisers done, flexible %ld MB free", flexible_mb());
    if (ipc_title_mode(loaded[1], libs[1][0]) != 0) return;
    if (strstr(mode, "run")) { /* 3c */
        g_web_main = (web_main_fn)main_fn;
        g_set_conn = (set_conn_fn)set_conn;
        if (!g_web_main || !g_set_conn) {
            EVO_LOGE("webhost", "3c: WebProcessMain or setConnectionIdentifier missing");
            return;
        }
        web_host_start();
        return;
    }
    /* A meeting nobody answers: connect_now must come back with -1, not crash. */
    errno = 0;
    const int end = evo_web_host_endpoint_from_line("BPS5RV1 1 1234abcd\n");
    EVO_LOGI("webhost", "connect_now test (port 1, nobody there): %d, errno %d (expect -1, refused)", end, errno);
    if (end >= 0) close(end);
}
