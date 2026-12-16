/*
 * evo_elevate.c - EVO's self-elevation helper (src/evo_jailbreak.c sends it).
 *
 * EVO runs as an app in its sandbox: ShadowMount maps /data and /mnt into it,
 * but the process keeps uid 1 without the jailbreak's caps, and /user is not
 * there at all (the console's own video captures are in /user/av_contents).
 * When no jailbreak daemon lifts EVO, EVO sends this payload to the ELF loader.
 *
 * Request: EVO writes its pid to /data/evoplayer/evo_elevate_req and leaves
 * the marker /download0/evo_elevate_<pid> in its own sandbox. This payload
 *   1. checks the pid is a running PPSA99039 (EVO) and nothing else,
 *   2. gives that process uid/gid 0 and every capability (as the jailbreak
 *      daemons do; the root folder is left alone: EVO's /app0 must stay),
 *   3. finds EVO's sandbox (/mnt/sandbox/PPSA99039_*) by the marker and mounts
 *      /user/av_contents/video and /user/appmeta (the games' names) read-only
 *      at the same paths inside it,
 *   4. writes /data/evoplayer/evo_elevate_done, then waits for EVO's process to
 *      end and takes the mount away again, so nothing is left in the sandbox
 *      the system tears down. One EVO process per run; exits after.
 * docs/ui/recordings.md.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <ps5/kernel.h>

#define TITLE_ID      "PPSA99039"
#define REQ_PATH      "/data/evoplayer/evo_elevate_req"
#define DONE_PATH     "/data/evoplayer/evo_elevate_done"
#define LOG_PATH      "/data/evoplayer/evo_elevate.log"
#define CAPTURES      "/user/av_contents/video"
#define APPMETA       "/user/appmeta"
#define SANDBOX_ROOT  "/mnt/sandbox"

int sceKernelGetAppInfo(int pid, void *info);

static FILE *g_log;
#define LOG(...)                                \
    do {                                        \
        if (g_log) {                            \
            fprintf(g_log, __VA_ARGS__);        \
            fputc('\n', g_log);                 \
            fflush(g_log);                      \
        }                                       \
    } while (0)

static int is_evo(pid_t pid)
{
    unsigned char info[0x80];
    memset(info, 0, sizeof info);
    return pid > 0 && kernel_get_proc(pid) && sceKernelGetAppInfo(pid, info) == 0 &&
           memcmp(info + 16, TITLE_ID, sizeof TITLE_ID) == 0;
}

static int elevate(pid_t pid)
{
    static const uint8_t caps[16] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                     0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    int bad = 0;
    bad |= kernel_set_ucred_uid(pid, 0) != 0;
    bad |= kernel_set_ucred_ruid(pid, 0) != 0;
    bad |= kernel_set_ucred_svuid(pid, 0) != 0;
    bad |= kernel_set_ucred_rgid(pid, 0) != 0;
    bad |= kernel_set_ucred_svgid(pid, 0) != 0;
    bad |= kernel_set_ucred_caps(pid, caps) != 0;
    return bad ? -1 : 0;
}

/* /mnt/sandbox/PPSA99039_NNN that holds EVO's marker. */
static int find_sandbox(pid_t pid, char *out, size_t cap)
{
    DIR *d = opendir(SANDBOX_ROOT);
    if (!d)
        return -1;
    struct dirent *de;
    int found = -1;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, TITLE_ID "_", sizeof TITLE_ID) != 0)
            continue;
        char marker[256];
        snprintf(marker, sizeof marker, SANDBOX_ROOT "/%s/download0/evo_elevate_%d", de->d_name,
                 (int)pid);
        struct stat st;
        if (stat(marker, &st) == 0) {
            snprintf(out, cap, SANDBOX_ROOT "/%s", de->d_name);
            found = 0;
            break;
        }
    }
    closedir(d);
    return found;
}

static void mkdirs(const char *path)
{
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static int mount_null_ro(const char *from, const char *at)
{
    struct iovec iov[6];
    iov[0].iov_base = (void *)"fstype"; iov[0].iov_len = 7;
    iov[1].iov_base = (void *)"nullfs"; iov[1].iov_len = 7;
    iov[2].iov_base = (void *)"fspath"; iov[2].iov_len = 7;
    iov[3].iov_base = (void *)at;       iov[3].iov_len = strlen(at) + 1;
    iov[4].iov_base = (void *)"from";   iov[4].iov_len = 5;
    iov[5].iov_base = (void *)from;     iov[5].iov_len = strlen(from) + 1;
    return nmount(iov, 6, MNT_RDONLY);
}

static void done(pid_t pid, const char *what)
{
    FILE *f = fopen(DONE_PATH, "w");
    if (f) {
        fprintf(f, "%d %s\n", (int)pid, what);
        fclose(f);
    }
}

int main(void)
{
    g_log = fopen(LOG_PATH, "w");
    LOG("evo_elevate pid %d", getpid());
    int pid = 0;
    FILE *rf = fopen(REQ_PATH, "r");
    if (!rf || fscanf(rf, "%d", &pid) != 1) {
        LOG("no request");
        if (rf) fclose(rf);
        return 1;
    }
    fclose(rf);
    unlink(REQ_PATH);
    if (!is_evo(pid)) {
        LOG("pid %d is not a running %s: refused", pid, TITLE_ID);
        done(pid, "refused");
        return 1;
    }

    int el = elevate(pid);
    LOG("pid %d: uid/gid 0 + caps -> %s", pid, el == 0 ? "ok" : "FAILED");

    /* the captures, and the games' names and icons (param.json, icon0.png) */
    static const char *const kMaps[] = {CAPTURES, APPMETA};
    enum { NMAPS = sizeof kMaps / sizeof kMaps[0] };
    char sandbox[256], at[NMAPS][384];
    int mapped[NMAPS] = {0};
    int mounted = 0;
    if (find_sandbox(pid, sandbox, sizeof sandbox) != 0) {
        LOG("sandbox with marker evo_elevate_%d not found", pid);
    } else {
        for (int i = 0; i < NMAPS; ++i) {
            snprintf(at[i], sizeof at[i], "%s%s", sandbox, kMaps[i]);
            mkdirs(at[i]);
            if (mount_null_ro(kMaps[i], at[i]) == 0) {
                mapped[i] = 1;
                LOG("mounted %s at %s (read-only)", kMaps[i], at[i]);
            } else {
                LOG("mount %s at %s failed: errno %d", kMaps[i], at[i], errno);
            }
        }
        mounted = mapped[0];
    }
    char what[64];
    snprintf(what, sizeof what, "elevate=%s captures=%s", el == 0 ? "ok" : "failed",
             mounted ? "ok" : "failed");
    done(pid, what);

    /* Stay until EVO's process ends, then take the mount away: the system
     * removes the sandbox folder after the title closes. */
    if (mapped[0] || mapped[1]) {
        while (is_evo(pid))
            sleep(2);
        for (int i = 0; i < NMAPS; ++i) {
            if (!mapped[i])
                continue;
            int rc = unmount(at[i], MNT_FORCE);
            LOG("pid %d gone: unmount %s -> %d (errno %d)", pid, at[i], rc, rc ? errno : 0);
        }
    }
    LOG("done");
    if (g_log) fclose(g_log);
    return 0;
}
