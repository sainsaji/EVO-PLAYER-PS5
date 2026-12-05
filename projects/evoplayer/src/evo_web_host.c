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

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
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
    for (int i = 0; i < 2; i++) evo_elf_run_init(loaded[i]);
    EVO_LOGI("webhost", "3a: initialisers done, flexible %ld MB free", flexible_mb());
    if (ipc_title_mode(loaded[1], libs[1][0]) != 0) return;
    /* A meeting nobody answers: connect_now must come back with -1, not crash. */
    errno = 0;
    const int end = evo_web_host_endpoint_from_line("BPS5RV1 1 1234abcd\n");
    EVO_LOGI("webhost", "connect_now test (port 1, nobody there): %d, errno %d (expect -1, refused)", end, errno);
    if (end >= 0) close(end);
}
