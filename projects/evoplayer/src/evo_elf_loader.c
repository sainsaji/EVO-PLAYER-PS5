/* A small ELF shared-object loader for EVO's title (evo_elf_loader.h). */
#include "evo_elf_loader.h"

#include "evo_boot_log.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int32_t sceKernelAllocateDirectMemory(int64_t search_start, int64_t search_end, size_t length,
                                      size_t alignment, int memory_type, int64_t *physical_start);
int32_t sceKernelReleaseDirectMemory(int64_t start, size_t length);
int32_t sceKernelMapDirectMemory(void **address, size_t length, int protection, int flags,
                                 int64_t direct_start, size_t alignment);
int64_t sceKernelGetDirectMemorySize(void);
int32_t sceKernelMprotect(const void *address, size_t length, int protection);
int32_t sceKernelMunmap(void *address, size_t length);

#define PROT_R 0x01
#define PROT_W 0x02
#define PROT_X 0x04
#define DIRECT_TYPE_CPU 12
#define PAGE ((uint64_t)0x4000)
#define SPAN_ALIGN ((uint64_t)0x200000)

/* ---- ELF64 (only what is read) ---- */
typedef struct {
    unsigned char ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} ehdr_t;
typedef struct {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
} phdr_t;
typedef struct {
    uint32_t name, type;
    uint64_t flags, addr, offset, size;
    uint32_t link, info;
    uint64_t addralign, entsize;
} shdr_t;
typedef struct {
    uint32_t name;
    unsigned char info, other;
    uint16_t shndx;
    uint64_t value, size;
} sym_t;
typedef struct {
    uint64_t offset, info;
    int64_t addend;
} rela_t;
typedef struct {
    int64_t tag;
    uint64_t val;
} dyn_t;

#define PT_LOAD 1
#define PT_DYNAMIC 2
#define PT_TLS 7
#define PF_X 1
#define PF_W 2
#define SHT_DYNSYM 11
#define DT_NULL 0
#define DT_PLTRELSZ 2
#define DT_STRTAB 5
#define DT_SYMTAB 6
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_INIT 12
#define DT_JMPREL 23
#define DT_INIT_ARRAY 25
#define DT_INIT_ARRAYSZ 27
#define R_X86_64_NONE 0
#define R_X86_64_64 1
#define R_X86_64_GLOB_DAT 6
#define R_X86_64_JUMP_SLOT 7
#define R_X86_64_RELATIVE 8
#define STB_WEAK 2

struct evo_elf_lib {
    char name[64];
    uint8_t *base;
    uint64_t span;
    int64_t phys;
    const sym_t *syms;
    uint32_t nsyms;
    const char *strtab;
    uint64_t init, init_array, init_array_sz;
    int inited;
    evo_elf_lib_t *next;
};

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static evo_elf_lib_t *g_libs; /* in load order */

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int read_at(int fd, void *buf, uint64_t len, uint64_t off)
{
    uint8_t *p = (uint8_t *)buf;
    while (len) {
        size_t step = len > (4u << 20) ? (4u << 20) : (size_t)len;
        ssize_t got = pread(fd, p, step, (off_t)off);
        if (got <= 0) return -1;
        p += got;
        off += (uint64_t)got;
        len -= (uint64_t)got;
    }
    return 0;
}

static void *lib_export(const evo_elf_lib_t *lib, const char *name)
{
    for (uint32_t i = 1; i < lib->nsyms; i++) {
        const sym_t *s = &lib->syms[i];
        if (!s->shndx || !s->name) continue;
        const unsigned bind = s->info >> 4;
        if (bind != 1 && bind != STB_WEAK) continue;
        if (!strcmp(lib->strtab + s->name, name)) return lib->base + s->value;
    }
    return NULL;
}

void *evo_elf_sym(evo_elf_lib_t *lib, const char *name)
{
    if (lib) return lib_export(lib, name);
    pthread_mutex_lock(&g_mu);
    void *found = NULL;
    for (evo_elf_lib_t *l = g_libs; l && !found; l = l->next) found = lib_export(l, name);
    pthread_mutex_unlock(&g_mu);
    return found;
}

uint8_t *evo_elf_base(evo_elf_lib_t *lib)
{
    return lib ? lib->base : NULL;
}

evo_elf_lib_t *evo_elf_find(const char *name)
{
    const char *slash = strrchr(name, '/');
    const char *base = slash ? slash + 1 : name;
    pthread_mutex_lock(&g_mu);
    evo_elf_lib_t *l = g_libs;
    for (; l; l = l->next)
        if (!strcmp(l->name, base) || (strlen(base) > 6 && !strncmp(l->name, base, strlen(base)))) break;
    pthread_mutex_unlock(&g_mu);
    return l;
}

int evo_elf_addr_info(const void *addr, const char **lib_name, void **lib_base, const char **sym_name,
                      void **sym_addr)
{
    const uint8_t *a = (const uint8_t *)addr;
    pthread_mutex_lock(&g_mu);
    evo_elf_lib_t *l = g_libs;
    for (; l; l = l->next)
        if (a >= l->base && a < l->base + l->span) break;
    pthread_mutex_unlock(&g_mu);
    if (!l) return 0;
    *lib_name = l->name;
    *lib_base = l->base;
    *sym_name = NULL;
    *sym_addr = NULL;
    const uint8_t *best = NULL;
    for (uint32_t i = 1; i < l->nsyms; i++) {
        const sym_t *s = &l->syms[i];
        if (!s->shndx || !s->name) continue;
        const uint8_t *p = l->base + s->value;
        if (p <= a && p > best) {
            best = p;
            *sym_name = l->strtab + s->name;
            *sym_addr = (void *)p;
        }
    }
    return 1;
}

static void fail(char *err, int cap, const char *fmt, const char *a, long long b)
{
    if (err && cap > 0) snprintf(err, (size_t)cap, fmt, a, b);
}

/* The value an import gets: an earlier library's export, then resolve. */
static void *bind_import(const char *name, int weak, evo_elf_resolve_fn resolve, evo_elf_stats_t *st)
{
    st->imports++;
    for (evo_elf_lib_t *l = g_libs; l; l = l->next) {
        void *p = lib_export(l, name);
        if (p) {
            st->from_libs++;
            return p;
        }
    }
    int found = 0;
    void *p = resolve ? resolve(name, &found) : NULL;
    if (found) return p;
    if (weak) {
        st->weak_null++;
        return NULL;
    }
    if (st->unbound++ < 24) EVO_LOGW("elf", "unbound import: %s", name);
    return NULL;
}

static int apply(evo_elf_lib_t *lib, const rela_t *r, uint64_t count, evo_elf_resolve_fn resolve,
                 evo_elf_stats_t *st, char *err, int cap)
{
    for (uint64_t i = 0; i < count; i++) {
        const uint32_t type = (uint32_t)r[i].info;
        const uint32_t si = (uint32_t)(r[i].info >> 32);
        uint64_t *where = (uint64_t *)(lib->base + r[i].offset);
        if ((uint8_t *)where < lib->base || (uint8_t *)where + 8 > lib->base + lib->span) {
            fail(err, cap, "%s: relocation outside the image (%lld)", lib->name, (long long)i);
            return -1;
        }
        if (type == R_X86_64_RELATIVE) {
            *where = (uint64_t)(lib->base + r[i].addend);
        } else if (type == R_X86_64_GLOB_DAT || type == R_X86_64_JUMP_SLOT || type == R_X86_64_64) {
            if (si >= lib->nsyms) {
                fail(err, cap, "%s: relocation names symbol %lld, past the table", lib->name, (long long)si);
                return -1;
            }
            const sym_t *s = &lib->syms[si];
            uint64_t value;
            if (s->shndx) {
                value = (uint64_t)(lib->base + s->value);
            } else {
                value = (uint64_t)bind_import(lib->strtab + s->name, (s->info >> 4) == STB_WEAK, resolve, st);
            }
            *where = type == R_X86_64_64 ? value + (uint64_t)r[i].addend : value;
        } else if (type != R_X86_64_NONE) {
            fail(err, cap, "%s: relocation type %lld is not handled", lib->name, (long long)type);
            return -1;
        }
        st->relocs++;
    }
    return 0;
}

evo_elf_lib_t *evo_elf_load(const char *path, const char *name, evo_elf_resolve_fn resolve,
                            evo_elf_stats_t *stats, char *err, int err_cap)
{
    evo_elf_stats_t local;
    evo_elf_stats_t *st = stats ? stats : &local;
    memset(st, 0, sizeof *st);
    const long long t0 = now_ms();
    evo_elf_lib_t *lib = NULL;
    phdr_t *ph = NULL;
    shdr_t *sh = NULL;
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fail(err, err_cap, "%s: open failed (errno %lld)", path, errno);
        return NULL;
    }
    ehdr_t eh;
    if (read_at(fd, &eh, sizeof eh, 0) || memcmp(eh.ident, "\x7f" "ELF", 4) || eh.ident[4] != 2 ||
        eh.type != 3 || eh.machine != 62 || eh.phentsize != sizeof(phdr_t)) {
        fail(err, err_cap, "%s: not an x86-64 ELF shared object%.0lld", path, 0);
        goto bad;
    }
    ph = (phdr_t *)calloc(eh.phnum, sizeof *ph);
    if (!ph || read_at(fd, ph, (uint64_t)eh.phnum * sizeof *ph, eh.phoff)) {
        fail(err, err_cap, "%s: program headers unreadable%.0lld", path, 0);
        goto bad;
    }
    uint64_t top = 0, dyn_vaddr = 0, dyn_size = 0;
    for (int i = 0; i < eh.phnum; i++) {
        if (ph[i].type == PT_TLS) {
            fail(err, err_cap, "%s: has a TLS segment (not handled)%.0lld", path, 0);
            goto bad;
        }
        if (ph[i].type == PT_LOAD && ph[i].vaddr + ph[i].memsz > top) top = ph[i].vaddr + ph[i].memsz;
        if (ph[i].type == PT_DYNAMIC) {
            dyn_vaddr = ph[i].vaddr;
            dyn_size = ph[i].memsz;
        }
    }
    if (!top || !dyn_vaddr) {
        fail(err, err_cap, "%s: no loadable segments or no dynamic section%.0lld", path, 0);
        goto bad;
    }
    lib = (evo_elf_lib_t *)calloc(1, sizeof *lib);
    if (!lib) goto bad;
    snprintf(lib->name, sizeof lib->name, "%s", name);
    lib->span = (top + SPAN_ALIGN - 1) & ~(SPAN_ALIGN - 1);
    lib->phys = -1;
    if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), lib->span, SPAN_ALIGN, DIRECT_TYPE_CPU,
                                      &lib->phys) != 0) {
        fail(err, err_cap, "%s: no direct memory for %lld MB", path, (long long)(lib->span >> 20));
        lib->phys = -1;
        goto bad;
    }
    void *at = NULL;
    int rc = sceKernelMapDirectMemory(&at, lib->span, PROT_R | PROT_W, 0, lib->phys, SPAN_ALIGN);
    if (rc != 0) {
        fail(err, err_cap, "%s: mapping the image failed (0x%llx)", path, (long long)(uint32_t)rc);
        goto bad;
    }
    lib->base = (uint8_t *)at;
    for (int i = 0; i < eh.phnum; i++) {
        if (ph[i].type != PT_LOAD) continue;
        if (ph[i].filesz && read_at(fd, lib->base + ph[i].vaddr, ph[i].filesz, ph[i].offset)) {
            fail(err, err_cap, "%s: reading segment %lld failed", path, i);
            goto bad;
        }
        if (ph[i].memsz > ph[i].filesz)
            memset(lib->base + ph[i].vaddr + ph[i].filesz, 0, ph[i].memsz - ph[i].filesz);
    }
    /* The dynamic symbol count: the .dynsym section's size. */
    if (eh.shnum && eh.shentsize == sizeof(shdr_t)) {
        sh = (shdr_t *)calloc(eh.shnum, sizeof *sh);
        if (sh && !read_at(fd, sh, (uint64_t)eh.shnum * sizeof *sh, eh.shoff))
            for (int i = 0; i < eh.shnum; i++)
                if (sh[i].type == SHT_DYNSYM) lib->nsyms = (uint32_t)(sh[i].size / sizeof(sym_t));
    }
    close(fd);
    fd = -1;
    uint64_t rela = 0, rela_sz = 0, jmprel = 0, jmprel_sz = 0;
    for (const dyn_t *d = (const dyn_t *)(lib->base + dyn_vaddr);
         (const uint8_t *)d < lib->base + dyn_vaddr + dyn_size && d->tag != DT_NULL; d++) {
        switch (d->tag) {
        case DT_SYMTAB: lib->syms = (const sym_t *)(lib->base + d->val); break;
        case DT_STRTAB: lib->strtab = (const char *)(lib->base + d->val); break;
        case DT_RELA: rela = d->val; break;
        case DT_RELASZ: rela_sz = d->val; break;
        case DT_JMPREL: jmprel = d->val; break;
        case DT_PLTRELSZ: jmprel_sz = d->val; break;
        case DT_INIT: lib->init = d->val; break;
        case DT_INIT_ARRAY: lib->init_array = d->val; break;
        case DT_INIT_ARRAYSZ: lib->init_array_sz = d->val; break;
        default: break;
        }
    }
    if (!lib->syms || !lib->strtab || !lib->nsyms) {
        fail(err, err_cap, "%s: no dynamic symbol table%.0lld", path, 0);
        goto bad;
    }
    pthread_mutex_lock(&g_mu);
    rc = apply(lib, (const rela_t *)(lib->base + rela), rela_sz / sizeof(rela_t), resolve, st, err, err_cap);
    if (!rc)
        rc = apply(lib, (const rela_t *)(lib->base + jmprel), jmprel_sz / sizeof(rela_t), resolve, st, err, err_cap);
    pthread_mutex_unlock(&g_mu);
    if (rc) goto bad;
    /* Each segment's own protection. Text is mapped read+write+execute as
     * the library asks (direct memory runs code once made so). */
    for (int i = 0; i < eh.phnum; i++) {
        if (ph[i].type != PT_LOAD) continue;
        const uint64_t from = ph[i].vaddr & ~(PAGE - 1);
        const uint64_t to = (ph[i].vaddr + ph[i].memsz + PAGE - 1) & ~(PAGE - 1);
        const int prot = PROT_R | ((ph[i].flags & PF_W) ? PROT_W : 0) | ((ph[i].flags & PF_X) ? PROT_X : 0);
        rc = sceKernelMprotect(lib->base + from, to - from, prot);
        if (rc != 0) {
            fail(err, err_cap, "%s: protection of a segment failed (0x%llx)", path, (long long)(uint32_t)rc);
            goto bad;
        }
    }
    /* A library linked for 4 KiB pages can end its code and start its data in
     * one 16 KiB page: the data segment's read+write above then took execute
     * off the end of the code (RADV crashed on its first call, 2026-12-05).
     * A shared page gets both segments' rights. */
    for (int i = 0; i < eh.phnum; i++) {
        if (ph[i].type != PT_LOAD) continue;
        for (int j = i + 1; j < eh.phnum; j++) {
            if (ph[j].type != PT_LOAD) continue;
            const uint64_t a0 = ph[i].vaddr & ~(PAGE - 1), a1 = (ph[i].vaddr + ph[i].memsz + PAGE - 1) & ~(PAGE - 1);
            const uint64_t b0 = ph[j].vaddr & ~(PAGE - 1), b1 = (ph[j].vaddr + ph[j].memsz + PAGE - 1) & ~(PAGE - 1);
            const uint64_t from = a0 > b0 ? a0 : b0, to = a1 < b1 ? a1 : b1;
            if (from >= to) continue;
            const uint32_t fl = ph[i].flags | ph[j].flags;
            const int prot = PROT_R | ((fl & PF_W) ? PROT_W : 0) | ((fl & PF_X) ? PROT_X : 0);
            rc = sceKernelMprotect(lib->base + from, to - from, prot);
            if (rc != 0) {
                fail(err, err_cap, "%s: protection of a shared page failed (0x%llx)", path, (long long)(uint32_t)rc);
                goto bad;
            }
            EVO_LOGW("elf", "%s: segments %d and %d share page(s) at +0x%llx: given both rights", name, i, j,
                     (unsigned long long)from);
        }
    }
    free(ph);
    free(sh);
    st->ms = now_ms() - t0;
    pthread_mutex_lock(&g_mu);
    evo_elf_lib_t **tail = &g_libs;
    while (*tail) tail = &(*tail)->next;
    *tail = lib;
    pthread_mutex_unlock(&g_mu);
    EVO_LOGI("elf", "%s loaded at %p (%llu MB): %d imports (%d from libraries, %d unbound, %d weak NULL), "
             "%d relocations, %lld ms", lib->name, (void *)lib->base, (unsigned long long)(lib->span >> 20),
             st->imports, st->from_libs, st->unbound, st->weak_null, st->relocs, st->ms);
    return lib;
bad:
    if (fd >= 0) close(fd);
    free(ph);
    free(sh);
    if (lib) {
        if (lib->base) sceKernelMunmap(lib->base, lib->span);
        if (lib->phys >= 0) sceKernelReleaseDirectMemory(lib->phys, lib->span);
        free(lib);
    }
    return NULL;
}

void evo_elf_run_init(evo_elf_lib_t *lib)
{
    if (!lib || lib->inited) return;
    lib->inited = 1;
    const long long t0 = now_ms();
    if (lib->init) ((void (*)(void))(lib->base + lib->init))();
    const uint64_t n = lib->init_array_sz / sizeof(uint64_t);
    const uint64_t *fn = (const uint64_t *)(lib->base + lib->init_array);
    for (uint64_t i = 0; i < n; i++)
        if (fn[i] && fn[i] != (uint64_t)-1) ((void (*)(void))fn[i])();
    EVO_LOGI("elf", "%s: %llu initialisers ran in %lld ms", lib->name, (unsigned long long)n, now_ms() - t0);
}
