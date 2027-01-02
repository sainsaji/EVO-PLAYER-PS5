/* evo_jailbreak.c - see evo_jailbreak.h. app-module only. */
#ifdef EVO_APP_MODULE

#include "evo_jailbreak.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>

#include <pthread.h>

#include "evo_boot_trace.h"   /* evo_bt() - notification + klog */
#include "evo_elfldr.h"

/*
 * PS5-Lapy-JB-Daemon (and etaHEN) jailbreak-on-demand, file-drop form:
 * write "{"PID":"<pid>"}" to /download0/etahen_jailbreak. A resident daemon
 * polls /mnt/sandbox/<TID>_<NNN>/download0/etahen_jailbreak every 250 ms,
 * reads the pid, applies caps + authid + uid + sceAttr@0x83 + fd_rdir/fd_jdir
 * = rootvnode on that process, then unlink()s the file as the "done" signal.
 * namei re-reads fd_rdir/fd_jdir per lookup, so one bump is enough and every
 * later "/mnt/usb0" or "/data" open resolves.
 */
#define JB_FILE   "/download0/etahen_jailbreak"

/* A jailed module's root is remapped, so /data (INTERNAL source) and
 * /mnt/usb0 (USB source) are ENOENT. /data is the reliable probe.
 * Public (evo_jailbreak.h) so evo_data_path() can pick its root at runtime. */
int evo_jailbreak_is_open(void)
{
    int fd = open("/data", O_RDONLY | O_DIRECTORY);
    if (fd >= 0) { close(fd); return 1; }
    return 0;
}

static int drop_request(void)
{
    int fd = open(JB_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        evo_bt("jailbreak: open(%s) failed errno=%d", JB_FILE, errno);
        return 0;
    }
    char body[48];
    int n = snprintf(body, sizeof body, "{\"PID\":\"%d\"}", (int)getpid());
    ssize_t w = write(fd, body, (size_t)n);
    close(fd);
    if (w != n) {
        evo_bt("jailbreak: write(%s) short w=%zd errno=%d", JB_FILE, w, errno);
        return 0;
    }
    return 1;
}

static int s_daemon_absent = 0;

static uint64_t jb_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

/*
 * #342: the privilege lift.
 *
 * An open /data is not the same as a lifted process. With ShadowMount's
 * native mapping for a registered title, /data resolves while EVO still runs
 * as its own title uid without the daemon's caps, so deleting or moving a file
 * another app owns (a torrent client's /data tree) fails with EACCES - while
 * the web file manager, running as root, can. The caps + uid only land when
 * the daemon consumes a request, so one is dropped even when /data is open.
 *
 * Never blocking: the file browser calls evo_jailbreak_ensure() on the UI
 * thread for every listing, and a sleeping wait there made deletes jerky. The
 * request is dropped at boot and evo_jailbreak_poll() (the render loop's
 * pump, every JB_PROBE_MS) watches for the daemon to unlink it, re-dropping
 * at most once every JB_LIFT_WAIT_MS and giving up after JB_LIFT_DROPS.
 */
#define JB_LIFT_WAIT_MS 1000u
#define JB_LIFT_DROPS   5

enum { LIFT_NONE, LIFT_PENDING, LIFT_DONE, LIFT_GAVE_UP };
static int      s_lift = LIFT_NONE;
static int      s_lift_drops = 0;
static uint64_t s_lift_drop_ms = 0;
static unsigned s_lift_uid0 = 0;

static void lift_start(void)
{
    s_lift_uid0 = (unsigned)getuid();
    s_lift_drops = 1;
    s_lift_drop_ms = jb_now_ms();
    s_lift = drop_request() ? LIFT_PENDING : LIFT_GAVE_UP;
    evo_bt("jailbreak: sandbox already open - asking the daemon for caps+uid "
           "anyway (#342), pid=%d uid=%u request=%s", (int)getpid(), s_lift_uid0,
           s_lift == LIFT_PENDING ? "dropped" : "FAILED");
}

/*
 * Self-elevation: when no daemon gave EVO root (the request is "consumed" by
 * something that changes nothing, or nobody takes it), EVO sends its own
 * one-shot helper (helpers/evo_elevate.c) to the ELF loader. It gives this
 * process uid/gid 0 + caps and mounts the console's video captures
 * (/user/av_contents/video) read-only into EVO's sandbox. The request is the
 * pid in /data/evoplayer/evo_elevate_req plus a marker in EVO's own
 * /download0, by which the helper finds this sandbox. Runs on its own thread.
 */
extern const unsigned char evo_elevate_helper_elf[];
extern const size_t evo_elevate_helper_elf_len;

#define ELEVATE_REQ  "/data/evoplayer/evo_elevate_req"
#define ELEVATE_DONE "/data/evoplayer/evo_elevate_done"

static void *self_elevate_thread(void *arg)
{
    (void)arg;
    char marker[64];
    snprintf(marker, sizeof marker, "/download0/evo_elevate_%d", (int)getpid());
    int fd = open(marker, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0)
        close(fd);
    unlink(ELEVATE_DONE);
    fd = open(ELEVATE_REQ, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        char body[24];
        int n = snprintf(body, sizeof body, "%d\n", (int)getpid());
        if (write(fd, body, (size_t)n) != n)
            evo_bt("jailbreak: self-elevation request short write");
        close(fd);
    }
    int sent = evo_elfldr_send(evo_elevate_helper_elf, evo_elevate_helper_elf_len, 10000);
    char result[64] = "";
    for (int i = 0; i < 50 && sent == 0; i++) {
        usleep(100 * 1000);
        int rfd = open(ELEVATE_DONE, O_RDONLY);
        if (rfd >= 0) {
            ssize_t r = read(rfd, result, sizeof result - 1);
            close(rfd);
            if (r > 0) {
                result[r] = 0;
                char *nl = strchr(result, '\n');
                if (nl) *nl = 0;
                break;
            }
        }
    }
    unlink(marker);
    evo_bt("jailbreak: self-elevation sent=%s uid=%u /user/av_contents/video=%s helper='%s'",
           sent == 0 ? "yes" : "NO (ELF loader not answering)", (unsigned)getuid(),
           access("/user/av_contents/video", R_OK) == 0 ? "visible" : "missing", result);
    return NULL;
}

static void maybe_self_elevate(void)
{
    static int started = 0;
    if (started || getuid() == 0)
        return;
    started = 1;
    pthread_t th;
    if (pthread_create(&th, NULL, self_elevate_thread, NULL) == 0)
        pthread_detach(th);
}

/* Two syscalls a call at most; never sleeps. */
static void lift_poll(uint64_t now)
{
    if (s_lift != LIFT_PENDING)
        return;
    if (access(JB_FILE, F_OK) != 0) {
        s_lift = LIFT_DONE;
        evo_bt("jailbreak: lift consumed pid=%d uid %u -> %u daemon_saw=yes (after %d request%s)",
               (int)getpid(), s_lift_uid0, (unsigned)getuid(), s_lift_drops,
               s_lift_drops == 1 ? "" : "s");
        maybe_self_elevate();   /* "consumed" without a uid change: do it ourselves */
        return;
    }
    if (now - s_lift_drop_ms < JB_LIFT_WAIT_MS)
        return;
    if (s_lift_drops >= JB_LIFT_DROPS) {
        s_lift = LIFT_GAVE_UP;
        /* Take the request back, so a daemon started later does not swap
         * EVO's credentials in the middle of a session. */
        unlink(JB_FILE);
        evo_bt("jailbreak: lift not consumed pid=%d uid=%u daemon_saw=NO after %d requests - "
               "files other apps own cannot be deleted or moved",
               (int)getpid(), (unsigned)getuid(), s_lift_drops);
        maybe_self_elevate();
        return;
    }
    if (drop_request()) {
        s_lift_drops++;
        s_lift_drop_ms = now;
    } else {
        s_lift = LIFT_GAVE_UP;
    }
}

/* One promote attempt: drop the file, wait for the daemon to unlink it and
 * the sandbox to open. Returns 1 if opened. */
static int attempt(int tenths)
{
    if (!drop_request())
        return 0;

    int consumed = 0, opened = 0;
    for (int i = 0; i < tenths; i++) {
        usleep(100 * 1000);
        if (!consumed && access(JB_FILE, F_OK) != 0) consumed = 1;
        if (evo_jailbreak_is_open()) { opened = 1; break; }
        /* A running daemon polls every 250 ms. If after 400 ms (4 tenths)
         * the request has not been unlinked, no daemon is running. Stop
         * sleeping to prevent UI hangs. */
        if (!consumed && i >= 4) {
            break;
        }
    }
    evo_bt("jailbreak: pid=%d file=%s daemon_saw=%s sandbox=%s (/data errno=%d)",
           (int)getpid(), JB_FILE, consumed ? "yes" : "NO",
           opened ? "OPEN" : "closed", opened ? 0 : errno);
    if (!consumed) {
        s_daemon_absent = 1;
    } else {
        s_lift = LIFT_DONE;   /* the daemon applied caps + uid with the open */
    }
    return opened;
}

int evo_jailbreak_self(void)
{
    if (evo_jailbreak_is_open()) {
        lift_start();   /* #342 */
        return 1;
    }
    /* At boot the daemon may not be polling yet; a shorter first try, the
     * real one happens on browser entry (evo_jailbreak_ensure). */
    int ok = attempt(6);
    if (!ok && access(JB_FILE, F_OK) == 0) {
        s_daemon_absent = 1;
    }
    return ok;
}

int evo_jailbreak_ensure(void)
{
    if (evo_jailbreak_is_open())
        return 1;
    /* Do not block the UI thread if we already know no daemon is answering.
     * The background render loop (evo_jailbreak_poll) continues polling. */
    if (s_daemon_absent)
        return 0;
    if (attempt(6)) return 1;
    s_daemon_absent = 1;
    return 0;
}

/*
 * Render-loop retry.
 *
 * evo_jailbreak_self() waits 1.2 s at boot, which is a coin flip on a console
 * that has just come up: after the 2026-09-11 panic reboot etaHEN was still
 * patching shellui when EVO launched 4 s later, so the daemon consumed the
 * request (daemon_saw=yes) but /data had not resolved before the wait expired.
 *
 * Losing that race used to be terminal, not cosmetic. The only other attempt
 * lives in load_usb_files() - i.e. behind the media browser - and a closed
 * sandbox is precisely what makes the browser unreachable: settings never load,
 * so the debug overlay's 2 Hz tick is off, so the UI is never dirty again, so
 * nothing ever swaps and the screen stays black. The app looks dead while the
 * daemon on the other side is alive and willing.
 *
 * So keep asking. Probing is one open("/data") every 250 ms and stops entirely
 * once promoted; a fresh request is dropped at most once every JB_RETRY_MS.
 * Returns 1 on the single call that observes the sandbox opening, so the caller
 * can rebind persistence (#46) and force the repaint the UI will not ask for.
 */
#define JB_PROBE_MS   250u
#define JB_RETRY_MS  3000u

int evo_jailbreak_poll(void)
{
    static int      settled = 0;
    static int      seen_closed = 0;
    static uint64_t next_probe_ms = 0;
    static uint64_t last_drop_ms = 0;

    if (settled && s_lift != LIFT_PENDING)
        return 0;

    uint64_t now = jb_now_ms();
    if (now < next_probe_ms)
        return 0;
    next_probe_ms = now + JB_PROBE_MS;

    lift_poll(now);   /* #342 */
    if (settled)
        return 0;

    if (evo_jailbreak_is_open()) {
        settled = 1;
        s_daemon_absent = 0;
        /* Only a real closed->open TRANSITION is worth reporting. When the boot
         * attempt already succeeded, the first poll would otherwise announce a
         * "retry" that never happened and make the caller redo persistence and
         * pop a toast on every single launch. */
        if (!seen_closed)
            return 0;
        evo_bt("jailbreak: sandbox opened on a render-loop retry (pid=%d)",
               (int)getpid());
        return 1;
    }
    seen_closed = 1;
    if (!last_drop_ms || (now - last_drop_ms) >= JB_RETRY_MS) {
        last_drop_ms = now;
        drop_request();
    }
    return 0;
}

#endif /* EVO_APP_MODULE */
