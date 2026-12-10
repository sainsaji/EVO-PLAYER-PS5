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
#include <fcntl.h>
#include <pthread.h>
#include <poll.h>
#include <stdarg.h>
#include <sys/select.h>
#include <sys/uio.h>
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
int evo_wk_fcntl(int fd, int cmd, ...);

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

static int g_out_fd = -1;

void evo_webkit_shims_set_output(FILE *out)
{
    evo_wk___stderrp = out;
    evo_wk___stdoutp = out;
    g_out_fd = out ? fileno(out) : -1;
}

/* The engine writes some lines straight to descriptors 1 and 2 (WebKit's
 * crash notes, the IPC transport): a title has neither, so they go to the
 * engine's output file. */
ssize_t evo_wk_write(int fd, const void *buf, size_t n)
{
    if ((fd == 1 || fd == 2) && g_out_fd >= 0) fd = g_out_fd;
    return write(fd, buf, n);
}

ssize_t evo_wk_writev(int fd, const struct iovec *iov, int count)
{
    if ((fd == 1 || fd == 2) && g_out_fd >= 0) fd = g_out_fd;
    return writev(fd, iov, count);
}

/* ---- host memory the GPU was given (RADV's userptr), to find a GPU page
 * fault: memory unmapped or mapped again while granted is logged ---- */
#define MAX_GRANTS 512
static struct {
    uintptr_t at, end;
} g_grants[MAX_GRANTS];
static int g_grant_count;
static pthread_mutex_t g_grant_mu = PTHREAD_MUTEX_INITIALIZER;

void evo_radv_note_grant(void *address, uint64_t bytes, int32_t result)
{
    static int said;
    if (said++ < 40 || result)
        EVO_LOGI("webkit", "GPU grant %p + %llu KB: %s", address, (unsigned long long)(bytes >> 10),
                 result ? "refused" : "ok");
    if (result) return;
    pthread_mutex_lock(&g_grant_mu);
    if (g_grant_count < MAX_GRANTS) {
        g_grants[g_grant_count].at = (uintptr_t)address;
        g_grants[g_grant_count].end = (uintptr_t)address + bytes;
        g_grant_count++;
    }
    pthread_mutex_unlock(&g_grant_mu);
}

static void check_granted(const char *what, void *addr, size_t len)
{
    const uintptr_t a = (uintptr_t)addr, e = a + len;
    pthread_mutex_lock(&g_grant_mu);
    for (int i = 0; i < g_grant_count; i++) {
        if (a < g_grants[i].end && e > g_grants[i].at) {
            static int said;
            if (said++ < 20)
                EVO_LOGW("webkit", "%s %p + %zu KB overlaps GPU-granted %p + %llu KB", what, addr, len >> 10,
                         (void *)g_grants[i].at, (unsigned long long)((g_grants[i].end - g_grants[i].at) >> 10));
            g_grants[i] = g_grants[--g_grant_count]; /* the grant goes with the mapping */
            i--;
        }
    }
    pthread_mutex_unlock(&g_grant_mu);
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
    if (addr && (flags & MAP_FIXED)) check_granted("mmap MAP_FIXED", addr, len);
    return evo_webkit_mmap(addr, len, prot, flags, fd, off);
}

void *evo_wk___wrap_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
    if (addr && (flags & MAP_FIXED)) check_granted("mmap MAP_FIXED", addr, len);
    return evo_webkit_mmap(addr, len, prot, flags, fd, off);
}

int evo_wk_munmap(void *addr, size_t len)
{
    check_granted("munmap", addr, len);
    return evo_webkit_munmap(addr, len);
}

int evo_wk_sceKernelReserveVirtualRange(void **addr, size_t len, int flags, size_t alignment)
{
    return evo_webkit_reserve_virtual_range(addr, len, flags, alignment);
}

int evo_wk_kernel_mprotect(pid_t pid, void *addr, size_t len, int prot)
{
    if (pid != getpid() && pid != -1) return -1; /* -1: this process (WebKit's mprotect wrapper) */
    return sceKernelMprotect(addr, len, prot) == 0 ? 0 : -1;
}

/* ---- the engine's own system calls ----
 *
 * The payload-built libraries carry a few functions that run the syscall
 * instruction themselves (the SDK's libc.a stubs: libEGL's mmap and shm*,
 * WebKit's link, dup, readlink, fstatfs, thr_self, ppoll, an mprotect and two
 * generic syscall()s). A payload may; an app module may not: the system ends
 * it at once (0xa002030a SYSTEM_ILLEGAL_FUNCTION_CALL, EVO on 2026-12-05 the
 * moment zink mapped its first buffer). evo_web_host.c patches each entry to
 * jump here; these go through libkernel. */

int evo_wk_sys_enosys(void)
{
    errno = ENOSYS;
    return -1;
}

int evo_wk_sys_eperm(void)
{
    errno = EPERM;
    return -1;
}

void *evo_wk_sys_shmat(void)
{
    errno = ENOSYS;
    return (void *)-1;
}

int evo_wk_sys_dup(int fd)
{
    return dup(fd);
}

int evo_wk_sys_fchown(void)
{
    return 0;
}

int evo_wk_sys_mprotect(void *addr, size_t len, int prot)
{
    if (sceKernelMprotect(addr, len, prot) == 0) return 0;
    errno = EACCES;
    return -1;
}

int evo_wk_sys_thr_self(long *id)
{
    if (id) *id = (long)((uintptr_t)pthread_self() & 0x7fffffff);
    return 0;
}

int evo_wk_sys_clock_nanosleep(clockid_t clock, int flags, const struct timespec *req, struct timespec *rem)
{
    struct timespec wait = *req;
    if (flags & 1) { /* TIMER_ABSTIME */
        struct timespec now;
        clock_gettime(clock, &now);
        long long ns = (long long)(req->tv_sec - now.tv_sec) * 1000000000LL + (req->tv_nsec - now.tv_nsec);
        if (ns <= 0) return 0;
        wait.tv_sec = (time_t)(ns / 1000000000LL);
        wait.tv_nsec = (long)(ns % 1000000000LL);
        rem = NULL;
    }
    return nanosleep(&wait, rem);
}

int evo_wk_sys_ppoll(struct pollfd *fds, nfds_t count, const struct timespec *timeout, const void *sigmask)
{
    (void)sigmask;
    int ms = -1;
    if (timeout) {
        const long long total = (long long)timeout->tv_sec * 1000 + (timeout->tv_nsec + 999999) / 1000000;
        ms = total > 0x7fffffff ? 0x7fffffff : (int)total;
    }
    return poll(fds, count, ms);
}

int evo_wk_sys_pipe2(int fds[2], int flags)
{
    if (pipe(fds)) return -1;
    for (int i = 0; i < 2; i++) {
        if ((flags & O_CLOEXEC) && fcntl(fds[i], F_SETFD, FD_CLOEXEC) < 0) goto fail;
        if ((flags & O_NONBLOCK) && evo_wk_fcntl(fds[i], F_SETFL, fcntl(fds[i], F_GETFL) | O_NONBLOCK) < 0) goto fail;
    }
    return 0;
fail: {
    const int err = errno;
    close(fds[0]);
    close(fds[1]);
    errno = err;
    return -1;
}
}

/* atexit and __cxa_atexit: libkernel ties each to the module holding the
 * function, and a library EVO loaded itself is no module there (a NULL
 * module read, 2026-12-05, the moment WebProcessMain began). The engine is
 * never unloaded, and its destructors must not run at EVO's exit anyway
 * (its threads are parked, not ended): nothing is kept. */
int evo_wk___cxa_atexit(void (*fn)(void *), void *arg, void *dso)
{
    (void)fn;
    (void)arg;
    (void)dso;
    return 0;
}

int evo_wk_atexit(void (*fn)(void))
{
    (void)fn;
    return 0;
}

/* pthread_key_create: libkernel looks up the module that holds the key's
 * destructor, and the engine's are in no module it knows (a read of NULL +
 * 0x70 inside pthread_key_create, 2026-12-05, from compiler-rt's emutls as
 * WebProcessMain began). So each key the engine makes with a destructor gets
 * one of EVO's own: slot i's trampoline calls the engine's destructor i. */
#define KEY_SLOTS 128
static void (*g_key_dtor[KEY_SLOTS])(void *);
static int g_key_slots;
static pthread_mutex_t g_key_mu = PTHREAD_MUTEX_INITIALIZER;

#define KEY_TRAMP(g, j) \
    static void key_tramp_##g##_##j(void *v) { g_key_dtor[(g) * 8 + (j)](v); }
#define KEY_TRAMP8(g) KEY_TRAMP(g, 0) KEY_TRAMP(g, 1) KEY_TRAMP(g, 2) KEY_TRAMP(g, 3) \
    KEY_TRAMP(g, 4) KEY_TRAMP(g, 5) KEY_TRAMP(g, 6) KEY_TRAMP(g, 7)
KEY_TRAMP8(0) KEY_TRAMP8(1) KEY_TRAMP8(2) KEY_TRAMP8(3) KEY_TRAMP8(4) KEY_TRAMP8(5) KEY_TRAMP8(6) KEY_TRAMP8(7)
KEY_TRAMP8(8) KEY_TRAMP8(9) KEY_TRAMP8(10) KEY_TRAMP8(11) KEY_TRAMP8(12) KEY_TRAMP8(13) KEY_TRAMP8(14) KEY_TRAMP8(15)
#define KEY_REF8(g) key_tramp_##g##_0, key_tramp_##g##_1, key_tramp_##g##_2, key_tramp_##g##_3, \
    key_tramp_##g##_4, key_tramp_##g##_5, key_tramp_##g##_6, key_tramp_##g##_7
static void (*const g_key_tramp[KEY_SLOTS])(void *) = {
    KEY_REF8(0), KEY_REF8(1), KEY_REF8(2), KEY_REF8(3), KEY_REF8(4), KEY_REF8(5), KEY_REF8(6), KEY_REF8(7),
    KEY_REF8(8), KEY_REF8(9), KEY_REF8(10), KEY_REF8(11), KEY_REF8(12), KEY_REF8(13), KEY_REF8(14), KEY_REF8(15)};

/* libkernel also looks up the module of pthread_key_create's CALLER (its
 * return address): the call must come from EVO's code, never as a tail jump
 * that leaves the engine's return address in place. */
static int key_create_here(pthread_key_t *key, void (*dtor)(void *)) __attribute__((noinline));
static int key_create_here(pthread_key_t *key, void (*dtor)(void *))
{
    int rc = pthread_key_create(key, dtor);
    __asm__ volatile("" : "+r"(rc)); /* no tail call */
    return rc;
}

/* pthread_setspecific, getspecific and key_delete check the caller's module
 * against the key's too (WebKit's emutls: a NULL module read with the call's
 * return address in rdi, 2026-12-05): called from EVO, never tail-jumped. */
__attribute__((noinline)) int evo_wk_pthread_setspecific(pthread_key_t key, const void *value)
{
    int rc = pthread_setspecific(key, value);
    __asm__ volatile("" : "+r"(rc));
    return rc;
}

__attribute__((noinline)) void *evo_wk_pthread_getspecific(pthread_key_t key)
{
    void *v = pthread_getspecific(key);
    __asm__ volatile("" : "+r"(v));
    return v;
}

__attribute__((noinline)) int evo_wk_pthread_key_delete(pthread_key_t key)
{
    int rc = pthread_key_delete(key);
    __asm__ volatile("" : "+r"(rc));
    return rc;
}

int evo_wk_pthread_key_create(pthread_key_t *key, void (*dtor)(void *))
{
    if (!dtor) return key_create_here(key, NULL);
    pthread_mutex_lock(&g_key_mu);
    const int slot = g_key_slots < KEY_SLOTS ? g_key_slots++ : -1;
    if (slot >= 0) g_key_dtor[slot] = dtor;
    pthread_mutex_unlock(&g_key_mu);
    if (slot < 0) {
        static int said;
        if (!said++) EVO_LOGW("webkit", "pthread_key_create: no destructor slot left: key made without one");
        return key_create_here(key, NULL);
    }
    return key_create_here(key, g_key_tramp[slot]);
}

/* syscall(number, ...): the calls the engine is known to make, by number. */
long evo_wk_sys_syscall(long number, long a1, long a2, long a3, long a4, long a5)
{
    switch (number) {
    case 41: return dup((int)a1);
    case 73: return evo_wk_munmap((void *)a1, (size_t)a2);
    case 74: return evo_wk_sys_mprotect((void *)a1, (size_t)a2, (int)a3);
    case 432: return evo_wk_sys_thr_self((long *)a1);
    case 477: return (long)evo_wk_mmap((void *)a1, (size_t)a2, (int)a3, (int)a4, (int)a5, 0);
    case 542: return evo_wk_sys_pipe2((int *)a1, (int)a2);
    case 545: return evo_wk_sys_ppoll((struct pollfd *)a1, (nfds_t)a2, (const struct timespec *)a3, (const void *)a4);
    default: break;
    }
    static int said;
    if (said++ < 16) EVO_LOGW("webkit", "syscall(%ld) from the engine: refused (ENOSYS)", number);
    errno = ENOSYS;
    return -1;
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

/* ---- the engine's threads: counted, so EVO's close can stop them ----
 *
 * Every thread the engine makes goes through here. Before EVO drains the GPU
 * and closes, evo_webkit_shims_freeze() parks each of them where it is (a
 * signal whose handler parks), so no WebKit, Mesa or RADV thread submits GPU
 * work while the title goes (BrowserPS5's web_host_freeze(); a kill while
 * the GPU still submits panicked the console, 2026-09-18). */

#define MAX_ENGINE_THREADS 1024
#define FREEZE_SIGNAL SIGXCPU

typedef struct {
    void *(*start)(void *);
    void *arg;
} engine_start_t;

static pthread_t g_threads[MAX_ENGINE_THREADS];
static int g_thread_count;
static pthread_mutex_t g_threads_mu = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_frozen;

static void note_engine_thread(pthread_t t)
{
    pthread_mutex_lock(&g_threads_mu);
    if (g_thread_count < MAX_ENGINE_THREADS) g_threads[g_thread_count++] = t;
    pthread_mutex_unlock(&g_threads_mu);
}

static void *engine_thread_entry(void *p)
{
    engine_start_t s = *(engine_start_t *)p;
    free(p);
    note_engine_thread(pthread_self());
    if (g_frozen) park("freeze", 0);
    return s.start(s.arg);
}

int evo_wk_pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*start)(void *), void *arg)
{
    engine_start_t *s = malloc(sizeof *s);
    if (!s) return EAGAIN;
    s->start = start;
    s->arg = arg;
    const int rc = pthread_create(thread, attr, engine_thread_entry, s);
    if (rc) free(s);
    return rc;
}

void evo_webkit_shims_note_thread(void)
{
    note_engine_thread(pthread_self());
}

static void frozen(int sig)
{
    (void)sig;
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, NULL);
    for (;;) sleep(3600);
}

int evo_webkit_shims_freeze(void)
{
    struct sigaction act;
    memset(&act, 0, sizeof act);
    act.sa_handler = frozen;
    sigemptyset(&act.sa_mask);
    sigaction(FREEZE_SIGNAL, &act, NULL);
    g_frozen = 1;
    const pthread_t self = pthread_self();
    int stopped = 0;
    pthread_mutex_lock(&g_threads_mu);
    for (int i = 0; i < g_thread_count; i++)
        if (!pthread_equal(g_threads[i], self) && pthread_kill(g_threads[i], FREEZE_SIGNAL) == 0) stopped++;
    pthread_mutex_unlock(&g_threads_mu);
    if (stopped) usleep(100000);
    return stopped;
}

/* ---- sockets in a title ----
 *
 * WebKit's Connection::open() makes its IPC end non-blocking (fcntl F_SETFL
 * O_NONBLOCK) and quietly gives up when that fails; a title may refuse it
 * (F_SETFL goes through a socket ioctl). The transport reads the mode back
 * with F_GETFL. So a refused O_NONBLOCK is kept here and answered on
 * F_GETFL (BrowserPS5's __wrap_fcntl with ipc_transport_keep_nonblock). */

#define KEPT_FDS 4096
static unsigned char g_kept_nonblock[KEPT_FDS];

int evo_wk_fcntl(int fd, int cmd, ...)
{
    va_list ap;
    va_start(ap, cmd);
    const long arg = va_arg(ap, long);
    va_end(ap);
    if ((cmd != F_GETFL && cmd != F_SETFL) || fd < 0 || fd >= KEPT_FDS) return fcntl(fd, cmd, arg);
    if (cmd == F_GETFL) {
        int flags = fcntl(fd, F_GETFL);
        if (flags == -1) return -1;
        return g_kept_nonblock[fd] ? flags | O_NONBLOCK : flags;
    }
    if (fcntl(fd, F_SETFL, arg) == 0) {
        g_kept_nonblock[fd] = 0;
        return 0;
    }
    const int saved = errno;
    if (arg & ~(long)(O_NONBLOCK | O_ACCMODE)) {
        errno = saved;
        return -1;
    }
    static int said;
    if (said++ < 8)
        EVO_LOGI("webkit", "fcntl F_SETFL 0x%lx on %d refused (errno %d): O_NONBLOCK kept for F_GETFL", arg, fd, saved);
    g_kept_nonblock[fd] = (arg & O_NONBLOCK) != 0;
    return 0;
}

/* WebKit's SocketMonitor calls select() again at once after an error: a
 * pause after each, so a refused select() cannot spin. */
int evo_wk_select(int nfds, fd_set *r, fd_set *w, fd_set *e, struct timeval *t)
{
    const int ret = select(nfds, r, w, e, t);
    if (ret < 0 && errno != EINTR) {
        const int saved = errno;
        usleep(10000);
        errno = saved;
    }
    return ret;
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
