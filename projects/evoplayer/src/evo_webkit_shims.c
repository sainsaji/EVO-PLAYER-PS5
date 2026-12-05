/* EVO's own versions of what BrowserPS5's engine libraries import and a
 * title does not have, or must not get as it is (evo_webkit_imports.c binds
 * them as evo_wk_<name>; docs/planning/webprocess-in-title.md).
 *
 * getenv_np, clock_gettime_np and pthread_setname_np follow BrowserPS5's
 * poc/webkit_title/posix.c (GPL-3.0-or-later, (C) 2026 BrowserPS5
 * contributors), rewritten here. */
#include "evo_boot_log.h"
#include "evo_elf_loader.h"
#include "evo_webkit_imports.h"
#include "evo_webkit_memory.h"

#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <pthread_np.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

int32_t sceKernelMprotect(const void *address, size_t length, int protection);

void *evo_webkit_import_lookup(const char *name, int *found)
{
    /* The table is sorted by name (tools/gen_webkit_imports.py). */
    int lo = 0, hi = evo_webkit_import_count - 1;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        const int c = strcmp(name, evo_webkit_imports[mid].name);
        if (!c) {
            *found = 1;
            return evo_webkit_imports[mid].addr;
        }
        if (c < 0) hi = mid - 1;
        else lo = mid + 1;
    }
    *found = 0;
    return NULL;
}

/* ---- stdio: a title has no stderr or stdout (NULL FILE pointers) ---- */

FILE *evo_wk___stderrp;
FILE *evo_wk___stdoutp;

void evo_webkit_shims_set_output(FILE *out)
{
    evo_wk___stderrp = out;
    evo_wk___stdoutp = out;
}

/* ---- Vulkan: RADV loaded in the title (what BrowserPS5's title_vulkan.c gives
 * zink: the title's own RADV, no layers, no loader) ---- */

typedef void *(*proc_addr_fn)(void *, const char *);
static proc_addr_fn g_icd_gipa, g_dev_gpa;

void evo_webkit_shims_set_vulkan(void *icd_get_instance_proc_addr, void *get_device_proc_addr)
{
    g_icd_gipa = (proc_addr_fn)icd_get_instance_proc_addr;
    g_dev_gpa = (proc_addr_fn)get_device_proc_addr;
}

static int enumerate_instance_layers(uint32_t *count, void *properties)
{
    (void)properties;
    *count = 0;
    return 0; /* VK_SUCCESS */
}

void *evo_wk_vkGetInstanceProcAddr(void *instance, const char *name)
{
    if (name && !strcmp(name, "vkGetInstanceProcAddr")) return (void *)evo_wk_vkGetInstanceProcAddr;
    if (name && !strcmp(name, "vkEnumerateInstanceLayerProperties")) return (void *)enumerate_instance_layers;
    return g_icd_gipa ? g_icd_gipa(instance, name) : NULL;
}

void *evo_wk_vkGetDeviceProcAddr(void *device, const char *name)
{
    return g_dev_gpa ? g_dev_gpa(device, name) : NULL;
}

/* ---- VideoOut: RADV's VideoOut WSI must never open a second VideoOut in
 * EVO (EVO owns the screen); every call is refused ---- */

#define VO_REFUSED ((int)0x80290001) /* SCE_VIDEO_OUT_ERROR_INVALID_VALUE */

static int vo_refuse(const char *what)
{
    EVO_LOGW("webkit", "%s refused: the engine may not use VideoOut in EVO", what);
    return VO_REFUSED;
}

int evo_wk_sceVideoOutOpen(void) { return vo_refuse("sceVideoOutOpen"); }
int evo_wk_sceVideoOutConfigureOutput(void) { return vo_refuse("sceVideoOutConfigureOutput"); }
int evo_wk_sceVideoOutGetFlipStatus(void) { return vo_refuse("sceVideoOutGetFlipStatus"); }
int evo_wk_sceVideoOutIsOutputSupported(void) { return vo_refuse("sceVideoOutIsOutputSupported"); }
int evo_wk_sceVideoOutRegisterBuffers2(void) { return vo_refuse("sceVideoOutRegisterBuffers2"); }
int evo_wk_sceVideoOutSetBufferAttribute2(void) { return vo_refuse("sceVideoOutSetBufferAttribute2"); }
int evo_wk_sceVideoOutSetFlipRate(void) { return vo_refuse("sceVideoOutSetFlipRate"); }
int evo_wk_sceVideoOutSubmitFlip(void) { return vo_refuse("sceVideoOutSubmitFlip"); }
int evo_wk_sceVideoOutWaitVblank(void) { return vo_refuse("sceVideoOutWaitVblank"); }

/* ---- the dynamic linker, answered from evo_elf_loader ---- */

static const char *t_dlerror;

void *evo_wk___dlopen(const char *path, int mode)
{
    (void)mode;
    if (!path) return (void *)-2; /* the whole program: RTLD_DEFAULT */
    evo_elf_lib_t *lib = evo_elf_find(path);
    if (!lib) {
        t_dlerror = "evo: no such library in the title";
        EVO_LOGI("webkit", "dlopen(%s): not loaded in the title", path);
    }
    return lib;
}

int evo_wk___dlclose(void *handle)
{
    (void)handle;
    return 0;
}

const char *evo_wk___dlerror(void)
{
    const char *e = t_dlerror;
    t_dlerror = NULL;
    return e;
}

void *evo_wk___dlsym(void *handle, const char *name)
{
    evo_elf_lib_t *lib = (handle == (void *)-2 || handle == (void *)-1 || !handle) ? NULL : (evo_elf_lib_t *)handle;
    void *p = evo_elf_sym(lib, name);
    if (!p) {
        int found = 0;
        p = evo_webkit_import_lookup(name, &found);
    }
    if (!p) t_dlerror = "evo: no such symbol";
    return p;
}

typedef struct {
    const char *dli_fname;
    void *dli_fbase;
    const char *dli_sname;
    void *dli_saddr;
} evo_dl_info_t;

int evo_wk___dladdr(const void *addr, evo_dl_info_t *info)
{
    const char *lib, *sym;
    void *base, *at;
    if (!info || !evo_elf_addr_info(addr, &lib, &base, &sym, &at)) return 0;
    info->dli_fname = lib;
    info->dli_fbase = base;
    info->dli_sname = sym;
    info->dli_saddr = at;
    return 1;
}

/* ---- memory: anonymous maps on direct memory (evo_webkit_memory.c) ---- */

void *evo_wk_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
    return evo_webkit_mmap(addr, len, prot, flags, fd, off);
}

void *evo_wk___wrap_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
    return evo_webkit_mmap(addr, len, prot, flags, fd, off);
}

int evo_wk_munmap(void *addr, size_t len)
{
    return evo_webkit_munmap(addr, len);
}

int evo_wk_sceKernelReserveVirtualRange(void **addr, size_t len, int flags, size_t alignment)
{
    return evo_webkit_reserve_virtual_range(addr, len, flags, alignment);
}

int evo_wk_kernel_mprotect(pid_t pid, void *addr, size_t len, int prot)
{
    if (pid != getpid()) return -1;
    return sceKernelMprotect(addr, len, prot) == 0 ? 0 : -1;
}

/* ---- the end of a WebKit thread: park it, never end the title ---- */

static void park(const char *why, int code) __attribute__((noreturn));
static void park(const char *why, int code)
{
    EVO_LOGW("webkit", "%s(%d) from an engine thread: the thread parks, EVO goes on", why, code);
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, NULL);
    for (;;) sleep(3600);
}

void evo_wk_exit(int code)
{
    park("exit", code);
}

void evo_wk__exit(int code)
{
    park("_exit", code);
}

/* ---- signals: EVO's crash handlers stay ---- */

static int is_crash_signal(int sig)
{
    return sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE || sig == SIGABRT || sig == SIGSYS ||
           sig == SIGTRAP;
}

int evo_wk_sigaction(int sig, const struct sigaction *act, struct sigaction *old)
{
    if (act && is_crash_signal(sig)) {
        EVO_LOGI("webkit", "the engine's handler for signal %d was not installed (EVO's crash handler stays)", sig);
        if (old) memset(old, 0, sizeof *old);
        return 0;
    }
    return sigaction(sig, act, old);
}

void (*evo_wk_signal(int sig, void (*handler)(int)))(int)
{
    if (is_crash_signal(sig)) {
        EVO_LOGI("webkit", "the engine's signal(%d) was not installed (EVO's crash handler stays)", sig);
        return SIG_DFL;
    }
    return signal(sig, handler);
}

/* ---- small libc pieces a title lacks ---- */

const char *evo_wk___inet_ntop(int af, const void *src, char *dst, socklen_t size)
{
    return inet_ntop(af, src, dst, size);
}

void evo_wk___lsan_ignore_object(const void *p)
{
    (void)p;
}

int evo_wk__ioctl(int fd, unsigned long request, void *arg)
{
    return ioctl(fd, request, arg);
}

int evo_wk__Unwind_Backtrace(void *fn, void *arg)
{
    (void)fn;
    (void)arg;
    return 5; /* _URC_END_OF_STACK */
}

char *evo_wk_basename(const char *path)
{
    static char out[256];
    if (!path || !*path) return strcpy(out, ".");
    size_t end = strlen(path);
    while (end > 1 && path[end - 1] == '/') end--;
    size_t start = end;
    while (start > 0 && path[start - 1] != '/') start--;
    size_t n = end - start;
    if (n >= sizeof out) n = sizeof out - 1;
    memcpy(out, path + start, n);
    out[n] = 0;
    return out;
}

int evo_wk_clock_gettime_np(clockid_t clock, struct timespec *ts)
{
    return clock_gettime(clock, ts);
}

int evo_wk_getenv_np(const char *name, char *value, size_t size)
{
    const char *found = getenv(name);
    if (!found) return ENOENT;
    if (strlen(found) >= size) return ERANGE;
    strcpy(value, found);
    return 0;
}

int evo_wk_getifaddrs(void **out)
{
    if (out) *out = NULL;
    errno = ENOSYS;
    return -1;
}

void evo_wk_freeifaddrs(void *p)
{
    (void)p;
}

void *evo_wk_memrchr(const void *s, int c, size_t n)
{
    const unsigned char *p = (const unsigned char *)s + n;
    while (n--)
        if (*--p == (unsigned char)c) return (void *)p;
    return NULL;
}

int evo_wk_pthread_mutex_timedlock(pthread_mutex_t *m, const struct timespec *deadline)
{
    for (;;) {
        const int rc = pthread_mutex_trylock(m);
        if (rc != EBUSY) return rc;
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        if (now.tv_sec > deadline->tv_sec || (now.tv_sec == deadline->tv_sec && now.tv_nsec >= deadline->tv_nsec))
            return ETIMEDOUT;
        usleep(100);
    }
}

int evo_wk_pthread_setname_np(const char *name)
{
    pthread_set_name_np(pthread_self(), name);
    return 0;
}

static int t_net_errno;

int *evo_wk_sceNetErrnoLoc(void)
{
    t_net_errno = errno;
    return &t_net_errno;
}

int evo_wk_statvfs(const char *path, void *out)
{
    (void)path;
    (void)out;
    errno = ENOSYS;
    return -1;
}

int evo_wk_unsetenv(const char *name)
{
    return setenv(name, "", 1);
}

/* ---- libc pieces RADV imports that a title lacks: refused, or small versions ---- */

void evo_wk___assert(const char *func, const char *file, int line, const char *expr)
{
    EVO_LOGE("webkit", "assertion failed in the engine: %s (%s:%d, %s)", expr ? expr : "?", file ? file : "?", line,
             func ? func : "?");
    park("__assert", line);
}

int evo_wk___xuname(int namesize, void *buf)
{
    static const char *const fields[5] = {"FreeBSD", "ps5", "11.0", "EVO", "amd64"};
    char *p = (char *)buf;
    for (int i = 0; i < 5; i++) snprintf(p + (size_t)i * (size_t)namesize, (size_t)namesize, "%s", fields[i]);
    return 0;
}

static int refused(int err)
{
    errno = err;
    return -1;
}

int evo_wk_dirfd(void *dir) { (void)dir; return refused(ENOTSUP); }
int evo_wk_fstatat(int fd, const char *path, void *st, int flag) { (void)fd; (void)path; (void)st; (void)flag; return refused(ENOSYS); }
int evo_wk_mkstemps(char *tmpl, int suffix) { (void)tmpl; (void)suffix; return refused(ENOSYS); }
int evo_wk_readlink(const char *path, char *buf, size_t size) { (void)path; (void)buf; (void)size; return refused(EINVAL); }
int evo_wk_pclose(void *f) { (void)f; return refused(ECHILD); }
void evo_wk_openlog(const char *ident, int option, int facility) { (void)ident; (void)option; (void)facility; }
void evo_wk_rewinddir(void *dir) { (void)dir; }
void *evo_wk_popen(const char *cmd, const char *mode) { (void)cmd; (void)mode; errno = ENOSYS; return NULL; }
void *evo_wk_open_memstream(char **buf, size_t *size) { (void)buf; (void)size; errno = ENOSYS; return NULL; }
int evo_wk_posix_fallocate(int fd, off_t off, off_t len) { (void)fd; (void)off; (void)len; return ENOSYS; }
int evo_wk_regcomp(void *re, const char *pattern, int flags) { (void)re; (void)pattern; (void)flags; return 12; /* REG_ESPACE */ }
int evo_wk_regexec(const void *re, const char *s, size_t n, void *m, int flags) { (void)re; (void)s; (void)n; (void)m; (void)flags; return 1; /* REG_NOMATCH */ }
void evo_wk_regfree(void *re) { (void)re; }

int evo_wk_getpwuid_r(unsigned uid, void *pwd, char *buf, size_t size, void **result)
{
    (void)uid; (void)pwd; (void)buf; (void)size;
    *result = NULL;
    return ENOENT;
}

struct tm *evo_wk_localtime_r(const time_t *t, struct tm *out)
{
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    struct tm *got = localtime(t);
    if (got) *out = *got;
    pthread_mutex_unlock(&mu);
    return got ? out : NULL;
}

/* FreeBSD's qsort_r: the thunk comes first in the comparison. A heapsort. */
static void swap_bytes(unsigned char *a, unsigned char *b, size_t n)
{
    while (n--) {
        const unsigned char t = *a;
        *a++ = *b;
        *b++ = t;
    }
}

void evo_wk_qsort_r(void *base, size_t n, size_t size, void *thunk, int (*cmp)(void *, const void *, const void *))
{
    unsigned char *a = (unsigned char *)base;
    if (n < 2) return;
    for (size_t start = n / 2; start-- > 0;) {
        for (size_t root = start;;) {
            size_t child = 2 * root + 1;
            if (child >= n) break;
            if (child + 1 < n && cmp(thunk, a + child * size, a + (child + 1) * size) < 0) child++;
            if (cmp(thunk, a + root * size, a + child * size) >= 0) break;
            swap_bytes(a + root * size, a + child * size, size);
            root = child;
        }
    }
    for (size_t end = n - 1; end > 0; end--) {
        swap_bytes(a, a + end * size, size);
        for (size_t root = 0;;) {
            size_t child = 2 * root + 1;
            if (child >= end) break;
            if (child + 1 < end && cmp(thunk, a + child * size, a + (child + 1) * size) < 0) child++;
            if (cmp(thunk, a + root * size, a + child * size) >= 0) break;
            swap_bytes(a + root * size, a + child * size, size);
            root = child;
        }
    }
}
