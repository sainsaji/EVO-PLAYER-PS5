/* The engine's anonymous memory on direct memory (step 3b of
 * docs/planning/webprocess-in-title.md).
 *
 * In a title, anonymous mmap() takes flexible memory (1 GiB for EVO, shared
 * with the player), while about 11 GB of direct memory are free. WebKit maps
 * its heaps with mmap() (libpas; JavaScriptCore's vss reserves with
 * PROT_NONE, then commits pages inside the reservation at fixed addresses).
 * So, for the engine's libraries only (evo_webkit_imports.c binds their
 * __wrap_mmap, munmap and sceKernelReserveVirtualRange here):
 *
 *   - PROT_NONE: a virtual range only (sceKernelReserveVirtualRange);
 *   - readable or writable, anywhere: direct memory allocated and mapped;
 *   - at a fixed place: direct memory mapped into the gaps, and pages that
 *     are already ours zeroed (a commit over its own earlier pages);
 *   - munmap(), or a range reserved over mapped pages: their direct memory
 *     goes back.
 * File mappings, and anything that fails here, go to the kernel's mmap().
 *
 * The scheme is BrowserPS5's poc/webkit_title/title_memory.c (GPL-3.0-or-
 * later, (C) 2026 BrowserPS5 contributors), rewritten for EVO, including two
 * of its hard-won fixes: neighbours that continue in both address and
 * direct memory are joined (65536 ranges were not enough page by page), and
 * munmap() unmaps and forgets under one lock (another thread's mmap() could
 * get the same addresses in between, and the forget then freed its memory). */
#include "evo_webkit_memory.h"

#include "evo_boot_log.h"

#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

int32_t sceKernelAllocateDirectMemory(int64_t search_start, int64_t search_end, size_t length,
                                      size_t alignment, int memory_type, int64_t *physical_start);
int32_t sceKernelReleaseDirectMemory(int64_t start, size_t length);
int32_t sceKernelMapDirectMemory(void **address, size_t length, int protection, int flags,
                                 int64_t direct_start, size_t alignment);
int64_t sceKernelGetDirectMemorySize(void);
int32_t sceKernelMprotect(const void *address, size_t length, int protection);
int32_t sceKernelReserveVirtualRange(void **address, size_t length, int flags, size_t alignment);

#define PAGE ((size_t)0x4000)
#define KMAP_FIXED 0x10
#define DIRECT_TYPE 0 /* as BrowserPS5's title: plain write-back CPU memory */
#define MAX_RANGES 65536

typedef struct {
    uintptr_t start;
    size_t len;
    int64_t phys; /* direct memory under start, contiguous */
} range_t;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static range_t g_r[MAX_RANGES]; /* sorted by start, never overlapping */
static size_t g_n;
static evo_webkit_memory_stats_t g_st;
static int g_warns;

#define WARN(...)                                                                                                  \
    do {                                                                                                           \
        if (g_warns++ < 12) EVO_LOGW("webmem", __VA_ARGS__);                                                       \
    } while (0)

static size_t page_up(size_t n)
{
    return (n + PAGE - 1) & ~(PAGE - 1);
}

/* The first range that ends after addr. */
static size_t first_after(uintptr_t addr)
{
    size_t lo = 0, hi = g_n;
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (g_r[mid].start + g_r[mid].len <= addr) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static void count_in(size_t len)
{
    g_st.direct_bytes += len;
    if (g_st.direct_bytes > g_st.peak_bytes) g_st.peak_bytes = g_st.direct_bytes;
}

static int add_range(uintptr_t start, size_t len, int64_t phys)
{
    const size_t at = first_after(start);
    if (at > 0) {
        range_t *p = &g_r[at - 1];
        if (p->start + p->len == start && p->phys + (int64_t)p->len == phys) {
            p->len += len;
            if (at < g_n && p->start + p->len == g_r[at].start && p->phys + (int64_t)p->len == g_r[at].phys) {
                p->len += g_r[at].len;
                memmove(&g_r[at], &g_r[at + 1], (g_n - at - 1) * sizeof(range_t));
                g_n--;
            }
            g_st.joined++;
            count_in(len);
            return 1;
        }
    }
    if (at < g_n && start + len == g_r[at].start && phys + (int64_t)len == g_r[at].phys) {
        g_r[at].start = start;
        g_r[at].phys = phys;
        g_r[at].len += len;
        g_st.joined++;
        count_in(len);
        return 1;
    }
    if (g_n == MAX_RANGES) return 0;
    memmove(&g_r[at + 1], &g_r[at], (g_n - at) * sizeof(range_t));
    g_r[at].start = start;
    g_r[at].len = len;
    g_r[at].phys = phys;
    g_n++;
    count_in(len);
    return 1;
}

/* Forgets [start, start + len) and gives its direct memory back. The pages
 * must already be unmapped or reserved over. */
static void drop_range(uintptr_t start, size_t len)
{
    const uintptr_t end = start + len;
    size_t i = first_after(start);
    while (i < g_n && g_r[i].start < end) {
        range_t *r = &g_r[i];
        const uintptr_t r_end = r->start + r->len;
        const uintptr_t a = r->start > start ? r->start : start;
        const uintptr_t b = r_end < end ? r_end : end;
        sceKernelReleaseDirectMemory(r->phys + (int64_t)(a - r->start), b - a);
        g_st.direct_bytes -= b - a;
        if (a == r->start && b == r_end) {
            memmove(&g_r[i], &g_r[i + 1], (g_n - i - 1) * sizeof(range_t));
            g_n--;
        } else if (a == r->start) {
            r->phys += (int64_t)(b - r->start);
            r->len = r_end - b;
            r->start = b;
            i++;
        } else if (b == r_end) {
            r->len = a - r->start;
            i++;
        } else {
            /* A cut in the middle leaves two ranges. */
            const range_t tail = {b, r_end - b, r->phys + (int64_t)(b - r->start)};
            r->len = a - r->start;
            if (g_n == MAX_RANGES) {
                sceKernelReleaseDirectMemory(tail.phys, tail.len);
                g_st.direct_bytes -= tail.len;
                return;
            }
            memmove(&g_r[i + 2], &g_r[i + 1], (g_n - i - 1) * sizeof(range_t));
            g_r[i + 1] = tail;
            g_n++;
            return;
        }
    }
}

/* Direct memory mapped at addr (exactly there when fixed), or NULL. */
static void *map_direct(void *addr, size_t len, int prot, int fixed)
{
    static int64_t total;
    if (!total) total = sceKernelGetDirectMemorySize();
    int64_t phys = 0;
    int rc = sceKernelAllocateDirectMemory(0, total, len, PAGE, DIRECT_TYPE, &phys);
    if (rc) {
        g_st.alloc_failures++;
        WARN("no direct memory for %zu KiB (0x%x, %zu MB mapped)", len >> 10, (unsigned)rc, g_st.direct_bytes >> 20);
        return NULL;
    }
    void *at = fixed ? addr : NULL;
    rc = sceKernelMapDirectMemory(&at, len, prot, fixed ? KMAP_FIXED : 0, phys, PAGE);
    if (rc || (fixed && at != addr)) {
        g_st.map_failures++;
        WARN("mapping %zu KiB of direct memory at %p failed (0x%x)", len >> 10, addr, (unsigned)rc);
        if (!rc) munmap(at, len);
        sceKernelReleaseDirectMemory(phys, len);
        return NULL;
    }
    /* Anonymous memory must read as zero, and direct memory does not always:
     * EVO gets back what it released earlier with the old bytes in it (seen
     * on the console 2026-12-05; BrowserPS5's fresh title saw zeros). */
    if (prot & PROT_WRITE) {
        memset(at, 0, len);
    } else {
        sceKernelMprotect(at, len, prot | PROT_WRITE);
        memset(at, 0, len);
        sceKernelMprotect(at, len, prot);
    }
    /* Entries still under addresses the kernel gave out are stale (unmapped
     * some way not seen here): they go first. */
    const size_t i = first_after((uintptr_t)at);
    if (i < g_n && g_r[i].start < (uintptr_t)at + len) {
        g_st.stale++;
        drop_range((uintptr_t)at, len);
    }
    if (!add_range((uintptr_t)at, len, phys)) {
        g_st.table_full++;
        WARN("the range table is full (%d)", MAX_RANGES);
        munmap(at, len);
        sceKernelReleaseDirectMemory(phys, len);
        return NULL;
    }
    return at;
}

/* [start, start + len) at a fixed place: pages already ours are zeroed,
 * direct memory goes into the gaps. 0 when a gap could not be filled. */
static int commit_fixed(uintptr_t start, size_t len, int prot)
{
    const uintptr_t end = start + len;
    uintptr_t at = start;
    while (at < end) {
        const size_t i = first_after(at);
        if (i < g_n && g_r[i].start <= at) {
            const uintptr_t r_end = g_r[i].start + g_r[i].len;
            const uintptr_t stop = r_end < end ? r_end : end;
            sceKernelMprotect((void *)at, stop - at, prot | PROT_WRITE);
            memset((void *)at, 0, stop - at);
            if (!(prot & PROT_WRITE)) sceKernelMprotect((void *)at, stop - at, prot);
            at = stop;
            continue;
        }
        const uintptr_t stop = i < g_n && g_r[i].start < end ? g_r[i].start : end;
        if (!map_direct((void *)at, stop - at, prot, 1)) return 0;
        at = stop;
    }
    return 1;
}

void *evo_webkit_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
    if (!(flags & MAP_ANON) || !len) return mmap(addr, len, prot, flags, fd, off);
    const size_t size = page_up(len);
    const int fixed = (flags & MAP_FIXED) != 0;
    void *result = MAP_FAILED;
    pthread_mutex_lock(&g_mu);
    if (prot == PROT_NONE) {
        void *at = fixed ? addr : NULL;
        if (!sceKernelReserveVirtualRange(&at, size, fixed ? KMAP_FIXED : 0, 0)) {
            if (fixed) drop_range((uintptr_t)addr, size);
            result = at;
        }
    } else if (fixed) {
        if (commit_fixed((uintptr_t)addr, size, prot)) result = addr;
    } else {
        void *at = map_direct(NULL, size, prot, 0);
        if (at) result = at;
    }
    if (result == MAP_FAILED) g_st.fallbacks++;
    pthread_mutex_unlock(&g_mu);
    if (result == MAP_FAILED) result = mmap(addr, len, prot, flags, fd, off);
    return result;
}

int evo_webkit_munmap(void *addr, size_t len)
{
    pthread_mutex_lock(&g_mu);
    const int rc = munmap(addr, len);
    if (!rc) drop_range((uintptr_t)addr, page_up(len));
    pthread_mutex_unlock(&g_mu);
    return rc;
}

int evo_webkit_reserve_virtual_range(void **addr, size_t len, int flags, size_t alignment)
{
    void *wanted = *addr;
    pthread_mutex_lock(&g_mu);
    const int rc = sceKernelReserveVirtualRange(addr, len, flags, alignment);
    if (!rc && (flags & KMAP_FIXED)) drop_range((uintptr_t)wanted, page_up(len));
    pthread_mutex_unlock(&g_mu);
    return rc;
}

void evo_webkit_memory_stats(evo_webkit_memory_stats_t *out)
{
    pthread_mutex_lock(&g_mu);
    *out = g_st;
    out->ranges = g_n;
    pthread_mutex_unlock(&g_mu);
}

/* ---- self-test (step 3b on the console; WebKit itself not running) ---- */

#define CHECK(cond, what)                                                                                          \
    do {                                                                                                           \
        if (!(cond)) {                                                                                             \
            EVO_LOGE("webmem", "self-test failed: %s", what);                                                      \
            return -1;                                                                                             \
        }                                                                                                          \
    } while (0)

int evo_webkit_memory_selftest(void)
{
    evo_webkit_memory_stats_t s0, s1;
    evo_webkit_memory_stats(&s0);
    /* 1. a heap anywhere: direct memory, zeroed, writable */
    const size_t heap = (size_t)64 << 20;
    unsigned char *h = (unsigned char *)evo_webkit_mmap(NULL, heap, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    CHECK(h != MAP_FAILED, "64 MB anonymous map");
    CHECK(h[0] == 0 && h[heap - 1] == 0, "fresh memory is zero");
    memset(h, 0x5a, heap);
    evo_webkit_memory_stats(&s1);
    CHECK(s1.direct_bytes - s0.direct_bytes == heap && s1.fallbacks == s0.fallbacks, "the heap is direct memory");
    /* 2. JSC's way: reserve, then commit 16 KiB pages at fixed places */
    const size_t span = (size_t)32 << 20;
    unsigned char *r = (unsigned char *)evo_webkit_mmap(NULL, span, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
    CHECK(r != MAP_FAILED, "32 MB reservation");
    for (int i = 0; i < 256; i++) {
        void *p = evo_webkit_mmap(r + (size_t)i * PAGE, PAGE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_FIXED,
                                  -1, 0);
        CHECK(p == r + (size_t)i * PAGE, "fixed commit of one page");
        r[(size_t)i * PAGE + 7] = 0xa5;
    }
    void *again = evo_webkit_mmap(r, PAGE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0);
    CHECK(again == r && r[7] == 0, "a commit over its own page zeroes it");
    /* decommit the middle (vss: a PROT_NONE map over committed pages) */
    void *dec = evo_webkit_mmap(r + 64 * PAGE, 64 * PAGE, PROT_NONE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0);
    CHECK(dec == r + 64 * PAGE, "decommit in the middle");
    evo_webkit_memory_stats(&s1);
    CHECK(s1.direct_bytes - s0.direct_bytes == heap + 192 * PAGE, "decommit gave the memory back");
    /* 3. a JIT pool: direct memory made read+write+execute runs code */
    unsigned char *jit = (unsigned char *)evo_webkit_mmap(NULL, (size_t)16 << 20, PROT_READ | PROT_WRITE,
                                                          MAP_ANON | MAP_PRIVATE, -1, 0);
    CHECK(jit != MAP_FAILED, "16 MB JIT pool");
    CHECK(sceKernelMprotect(jit, (size_t)16 << 20, PROT_READ | PROT_WRITE | PROT_EXEC) == 0, "pool made RWX");
    static const unsigned char code[] = {0xb8, 0x2a, 0x00, 0x00, 0x00, 0xc3}; /* mov eax, 42; ret */
    memcpy(jit + 4096, code, sizeof code);
    const int got = ((int (*)(void))(void *)(jit + 4096))();
    CHECK(got == 42, "code written into the pool runs");
    jit[4097] = 0x07; /* rewritten in place: mov eax, 7 */
    CHECK(((int (*)(void))(void *)(jit + 4096))() == 7, "code rewritten in place runs");
    /* 4. everything back */
    CHECK(evo_webkit_munmap(jit, (size_t)16 << 20) == 0, "unmap the pool");
    CHECK(evo_webkit_munmap(r, span) == 0, "unmap the reservation");
    CHECK(evo_webkit_munmap(h, heap) == 0, "unmap the heap");
    evo_webkit_memory_stats(&s1);
    CHECK(s1.direct_bytes == s0.direct_bytes && s1.ranges == s0.ranges, "all direct memory returned");
    EVO_LOGI("webmem", "self-test passed: heap, page-by-page commits (%zu joined), decommit, JIT pool runs code, "
             "all returned; peak %zu MB, %zu fallbacks", s1.joined - s0.joined, s1.peak_bytes >> 20, s1.fallbacks);
    return 0;
}
