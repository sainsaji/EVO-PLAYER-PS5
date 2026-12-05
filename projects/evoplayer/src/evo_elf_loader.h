/* A small ELF shared-object loader for EVO's title: maps a payload-built .so
 * (BrowserPS5's engine: libWebKitFull.so, libEGL.so.1, libvulkan.so.1) into
 * direct memory, relocates it and binds its imports by name. A title cannot
 * load an unsigned .so through the system, and the payload SDK's rtld is
 * elfldr's. docs/planning/webprocess-in-title.md, step 3a.
 *
 * Handles what those libraries use: no TLS, relocations RELATIVE, GLOB_DAT,
 * JUMP_SLOT and 64. Anything else fails the load. */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct evo_elf_lib evo_elf_lib_t;

/* Resolves an import the loaded libraries do not export. *found = 0 when
 * the name is unknown (a NULL with *found = 1 is a deliberate NULL). */
typedef void *(*evo_elf_resolve_fn)(const char *name, int *found);

typedef struct {
    int imports;      /* undefined symbols bound */
    int from_libs;    /* of them, from an earlier library */
    int unbound;      /* strong imports nobody has (left 0) */
    int weak_null;    /* weak imports left 0 */
    int relocs;       /* relocations applied */
    long long ms;     /* time to map, read and relocate */
} evo_elf_stats_t;

/* Loads path under the given short name (for dlopen and logs). Earlier
 * loads are searched before resolve for each import. NULL on failure, with
 * err filled. The library stays loaded for the life of the process. */
evo_elf_lib_t *evo_elf_load(const char *path, const char *name, evo_elf_resolve_fn resolve,
                            evo_elf_stats_t *stats, char *err, int err_cap);

/* Runs DT_INIT and DT_INIT_ARRAY (once). */
void evo_elf_run_init(evo_elf_lib_t *lib);

/* An exported symbol of lib, or of any loaded library when lib is NULL. */
void *evo_elf_sym(evo_elf_lib_t *lib, const char *name);

/* Where lib is mapped (its vaddr 0). */
uint8_t *evo_elf_base(evo_elf_lib_t *lib);

/* A loaded library by its short name or path's last part, or NULL. */
evo_elf_lib_t *evo_elf_find(const char *name);

/* For dladdr: the library holding addr and the nearest exported symbol at
 * or below it. 0 when no loaded library holds addr. */
int evo_elf_addr_info(const void *addr, const char **lib_name, void **lib_base,
                      const char **sym_name, void **sym_addr);

#ifdef __cplusplus
}
#endif
