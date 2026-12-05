/* The engine's anonymous memory on direct memory (evo_webkit_memory.c). */
#pragma once

#include <stddef.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    size_t direct_bytes;   /* direct memory mapped now */
    size_t peak_bytes;     /* the most at once */
    size_t ranges;         /* entries in the table */
    size_t joined;         /* mappings joined to a neighbour */
    size_t fallbacks;      /* anonymous maps left to the kernel (flexible memory) */
    size_t alloc_failures; /* sceKernelAllocateDirectMemory refused */
    size_t map_failures;   /* sceKernelMapDirectMemory refused or moved */
    size_t table_full;
    size_t stale;          /* entries found under fresh addresses */
} evo_webkit_memory_stats_t;

void *evo_webkit_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off);
int evo_webkit_munmap(void *addr, size_t len);
int evo_webkit_reserve_virtual_range(void **addr, size_t len, int flags, size_t alignment);
void evo_webkit_memory_stats(evo_webkit_memory_stats_t *out);

/* Exercises the scheme the way libpas and JSC use it; logs one line. */
int evo_webkit_memory_selftest(void);

#ifdef __cplusplus
}
#endif
