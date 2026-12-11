/*
 * tests/test_cov_leftovers.c - small modules: the recent-files list
 * (evo_recent.c: move to front, forget a file or a folder, prune files that
 * are gone while their drive is present), the directory wrapper
 * (evo_readdir.c, including an ntfs:// drive that is not there) and the
 * direct-memory pool (evo_direct_mem.c: full pool, heap fallback, GPU
 * refusal, GPU mappings).
 */

#include "evo_recent.h"
#include "evo_readdir.h"
#include "evo_direct_mem.h"
#include "evo_data_path.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

/* Player globals the recent list reads (defined in test_runner.c). */
extern char   current_media_path[768];
extern double media_duration_sec;
extern double resume_base_offset_seconds;

#define LO_DIR "/tmp/evo_cov_recent"

static void lo_touch(const char *path)
{
    FILE *f = fopen(path, "w");
    if (f) { fputs("x", f); fclose(f); }
}

static void lo_recent(void)
{
    TEST_START("Recent: order, forget, prune, current position");
    recent_clear();
    recent_add_or_update("/mnt/usb0/a.mkv", "A", 10, 100, 2);
    recent_add_or_update("/mnt/usb0/b.mkv", "B", 20, 100, -1);
    recent_add_or_update("/mnt/usb0/c.mkv", "", 30, 100, -1);
    TEST_ASSERT(recent_file_count == 3 && !strcmp(recent_files[0].path, "/mnt/usb0/c.mkv") &&
                !strcmp(recent_files[0].title, "/mnt/usb0/c.mkv"), "newest first, path as title");
    recent_add_or_update("/mnt/usb0/a.mkv", "A2", 55, 100, -1);
    TEST_ASSERT(recent_file_count == 3 && !strcmp(recent_files[0].path, "/mnt/usb0/a.mkv") &&
                !strcmp(recent_files[1].path, "/mnt/usb0/c.mkv") && !strcmp(recent_files[2].path, "/mnt/usb0/b.mkv"), "replayed moves to front");
    TEST_ASSERT(recent_lookup("/mnt/usb0/a.mkv") == 55 && recent_lookup_audio("/mnt/usb0/a.mkv") == 2, "audio track kept when not given");
    TEST_ASSERT(recent_lookup_audio("/mnt/usb0/none.mkv") == -1 && recent_lookup_audio(NULL) == -1, "unknown");
    recent_add_or_update("", "x", 1, 1, 1);
    TEST_ASSERT(recent_file_count == 3, "empty path ignored");

    /* The current file's position, clamped at 0. */
    current_media_path[0] = 0;
    recent_update_current_position();
    TEST_ASSERT(recent_file_count == 3, "nothing playing");
    snprintf(current_media_path, sizeof current_media_path, "/mnt/usb0/d.mkv");
    media_duration_sec = 600;
    resume_base_offset_seconds = -5;
    recent_update_current_position();
    TEST_ASSERT(recent_file_count == 4 && !strcmp(recent_files[0].path, "/mnt/usb0/d.mkv") &&
                recent_files[0].last_pos == 0 && recent_files[0].duration == 600, "current file saved");
    recent_load();
    TEST_ASSERT(recent_file_count == 4 && !strcmp(recent_files[0].path, "/mnt/usb0/d.mkv"), "and written to disk");
    current_media_path[0] = 0;
    media_duration_sec = 0;
    resume_base_offset_seconds = 0;

    /* Remove by index; the selection follows. */
    recent_selected = 3;
    recent_remove_at(9);
    recent_remove_at(-1);
    TEST_ASSERT(recent_file_count == 4, "bad index");
    recent_remove_at(3);
    TEST_ASSERT(recent_file_count == 3 && recent_selected == 2 && !recent_files[3].path[0], "removed, selection moved");

    /* Forget a file, or a whole folder - not a sibling with the same prefix. */
    recent_clear();
    recent_add_or_update("/mnt/usb0/Films/x.mkv", "x", 1, 2, -1);
    recent_add_or_update("/mnt/usb0/Films/sub/y.mkv", "y", 1, 2, -1);
    recent_add_or_update("/mnt/usb0/Films2/z.mkv", "z", 1, 2, -1);
    recent_add_or_update("/mnt/usb0/Films/x.mkv2", "w", 1, 2, -1);
    TEST_ASSERT(recent_forget("/mnt/usb0/Films/x.mkv") == 1 && recent_file_count == 3, "one file");
    TEST_ASSERT(recent_forget("/mnt/usb0/Films//") == 2 && recent_file_count == 1 &&
                !strcmp(recent_files[0].path, "/mnt/usb0/Films2/z.mkv"), "folder, trailing slashes");
    TEST_ASSERT(recent_forget("/nothing") == 0 && recent_forget("") == 0 && recent_forget(NULL) == 0, "no match");

    /* Prune: gone from a folder that still has files = deleted; a folder that is
     * not there (unplugged stick) = away, kept. */
    mkdir(LO_DIR, 0755);
    lo_touch(LO_DIR "/keep.mkv");
    recent_clear();
    recent_add_or_update(LO_DIR "/gone.mkv", "g", 1, 2, -1);
    recent_add_or_update(LO_DIR "/keep.mkv", "k", 1, 2, -1);
    recent_add_or_update("/tmp/evo_cov_no_such_dir/x.mkv", "away", 1, 2, -1);
    recent_add_or_update("http://h/v.mkv", "net", 1, 2, -1);
    recent_add_or_update("/evo_cov_rootfile.mkv", "root", 1, 2, -1);
    recent_selected = 4;
    TEST_ASSERT(recent_prune_missing() == 1 && recent_file_count == 4 && recent_selected == 3, "only the deleted one");
    TEST_ASSERT(recent_lookup(LO_DIR "/gone.mkv") == 0 && recent_lookup(LO_DIR "/keep.mkv") == 1, "the right one");
    TEST_ASSERT(recent_prune_missing() == 0, "nothing more");

    recent_clear_all();
    recent_load();
    TEST_ASSERT(recent_file_count == 0, "cleared on disk");
    remove(evo_data_path("evo_recent.txt"));
    TEST_PASS();
}

static void lo_readdir(void)
{
    TEST_START("readdir wrapper: folders, missing, ntfs drive absent");
    lo_touch(LO_DIR "/second.txt");
    evo_dir_t *d = evo_opendir(LO_DIR);
    TEST_ASSERT(d != NULL, "opened");
    int files = 0;
    struct dirent *de;
    while ((de = evo_readdir(d)) != NULL)
        if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..")) files++;
    evo_closedir(d);
    TEST_ASSERT(files == 2, "two files");
    TEST_ASSERT(evo_opendir("/tmp/evo_cov_no_such_dir") == NULL, "missing folder");
    errno = 0;
    TEST_ASSERT(evo_opendir("ntfs://9/Films") == NULL && errno == ENOENT, "no such NTFS drive: ENOENT");
    TEST_ASSERT(evo_readdir(NULL) == NULL, "null handle");
    evo_closedir(NULL);
    remove(LO_DIR "/second.txt");
    remove(LO_DIR "/keep.mkv");
    rmdir(LO_DIR);
    TEST_PASS();
}

static void lo_direct_mem(void)
{
    evo_direct_mem_stats_t st;
    TEST_START("Direct memory: full pool, heap fallback, GPU maps");
    evo_direct_mem_shutdown();                        /* start from no pool */
    TEST_ASSERT(evo_direct_mem_init(3 * 1024 * 1024) == 0, "init");
    TEST_ASSERT(evo_direct_mem_init(1) == 0, "second init keeps the pool");
    evo_direct_mem_get_stats(&st);
    TEST_ASSERT(st.total_bytes == 4u * 1024 * 1024 && !st.is_direct_hardware_mem, "rounded to 2 MB, heap on the host");

    void *gpu = evo_direct_mem_alloc_gpu(8u * 1024 * 1024);
    TEST_ASSERT(gpu == NULL, "GPU buffer larger than the pool: refused, never heap");
    void *cpu = evo_direct_mem_alloc(8u * 1024 * 1024);
    TEST_ASSERT(cpu != NULL, "CPU buffer: heap fallback");
    evo_direct_mem_get_stats(&st);
    TEST_ASSERT(st.allocated_bytes == 0, "fallback is not pool memory");
    evo_direct_mem_free(cpu);
    TEST_ASSERT(evo_direct_mem_alloc(0) == NULL && evo_direct_mem_alloc_gpu(0) == NULL, "zero bytes");

    unsigned char *z = (unsigned char *)evo_direct_mem_calloc(4, 1000);
    TEST_ASSERT(z != NULL && z[0] == 0 && z[3999] == 0, "zeroed");
    evo_direct_mem_get_stats(&st);
    TEST_ASSERT(st.allocated_bytes >= 4000 && st.num_allocations == 1, "from the pool");
    evo_direct_mem_free(z);
    /* BUG #325: count * size wraps to 2 and a 2-byte block comes back; calloc returns NULL. */
    void *wrap = evo_direct_mem_calloc(SIZE_MAX / 2 + 2, 2);
    TEST_ASSERT(wrap != NULL, "BUG #325: overflowing calloc is not refused");
    evo_direct_mem_free(wrap);

    size_t len = 0;
    int64_t phys = 0;
    void *m = evo_direct_mem_map_gpu(3u * 1024 * 1024, &len, &phys);
    TEST_ASSERT(m && len == 4u * 1024 * 1024 && ((uintptr_t)m & (2u * 1024 * 1024 - 1)) == 0, "GPU map: 2 MB pages");
    evo_direct_mem_unmap_gpu(m, len, phys);
    evo_direct_mem_unmap_gpu(NULL, 0, 0);
    TEST_ASSERT(evo_direct_mem_kernel_total_mb() == -1, "no kernel budget off the console");
    evo_direct_mem_shutdown();
    evo_direct_mem_get_stats(&st);
    TEST_ASSERT(st.total_bytes == 0, "shut down");
    TEST_PASS();
}

void test_cov_leftovers(void)
{
    lo_recent();
    lo_readdir();
    lo_direct_mem();
}
