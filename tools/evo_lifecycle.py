#!/usr/bin/env python3
"""
tools/evo_lifecycle.py - where PPSA99039 is in its lifecycle, from evidence.

Used by tools/evo-remote.sh (launch/quit/close/cycle) and scripts/deploy-app.sh.
Two sources, both read over FTP:

  /data/shadowmount/debug.log   ShadowMount+'s own lifecycle record:
        NOTIFY: installed game <TID>                 registered (first time)
        [LINK] mount.lnk created: /user/app/<TID>/   (re)mounted (v1.6)
        [SHELLCORE] launch mount ready: <TID>        mounted for a launch (v1.7)
        [IMG][LVD] unmount complete: source=/data/homebrew/<TID>.ffpfsc
                                                     updated image verified (v1.7:
                                                     it test-mounts, then unmounts,
                                                     and does NOT auto-launch)
        [GAME] started: <TID>                        launched
        [LINK] runtime layers released: <TID>        process gone, slot free
  /mnt/usb0/evo_status          EVO's own heartbeat (--usb-remote builds):
        t=<s> advancing                              running right now
        parked=1                                     soft-closed, GPU drained

Subcommands (print one word / line, exit 0 unless the FTP read failed):

  slot                     FREE | RESIDENT | UNKNOWN    (ShadowMount only)
  coldboot                 COLDBOOT | NO   (booted, and the title never ran
                           since - the only sound reading of an UNKNOWN slot)
  heartbeat                RUNNING | PARKED | STILL | ABSENT
  hookfresh                FRESH | USED   (last hook install served no launch yet)
  foreign                  other titles started and not released (or NONE)
  smlen                    current debug.log length, a baseline for wait-*
  wait-registered  BASE S  REGISTERED | TIMEOUT   (new install/mount.lnk after BASE)
  wait-started     BASE S  STARTED | TIMEOUT
  wait-released    BASE S  RELEASED | TIMEOUT
  wait-hooks       BASE S  HOOKED | TIMEOUT   (ShadowMount restarted, launch=1)
  wait-parked      S       PARKED | TIMEOUT
  wait-quiet  Q MAX        QUIET | TIMEOUT   (debug.log grew by nothing for Q s)
  smslice BASE            the debug.log lines after BASE that mention the title

Env: PS5_HOST, FTP_PORT (2121), TITLE_ID (PPSA99039).
"""
import os
import re
import sys
import time
import urllib.request
from ftplib import FTP, error_perm

HOST = os.environ["PS5_HOST"]
PORT = int(os.environ.get("FTP_PORT", "2121"))
LOG_PORT = int(os.environ.get("PS5_LOG_PORT", "9780"))
TID = os.environ.get("TITLE_ID", "PPSA99039")
SM_LOG = "/data/shadowmount/debug.log"
SM_LOG_OLD = SM_LOG + ".1"      # ShadowMount rotates at ~16 KB
STATUS = "/mnt/usb0/evo_status"

STARTED = f"[GAME] started: {TID}"
RELEASED = f"[LINK] runtime layers released: {TID}"
# ShadowMount 1.7beta12 logs a title's exit this way instead (the process is
# gone and its sandbox mounts are already undone; it only keeps the slot for a
# relaunch of the same app). Counts as released.
EXITED = f"[GAME] process exited, awaiting same-app handoff: {TID}"
INSTALLED = f"NOTIFY: installed game {TID}"
MOUNTED = f"[LINK] mount.lnk created: /user/app/{TID}/mount.lnk"
MOUNT_READY = f"[SHELLCORE] launch mount ready: {TID}"
IMAGE_CHECKED = f"unmount complete: source=/data/homebrew/{TID}.ffpfsc"
# A (re)started ShadowMount with its launch hook live. A deploy leaves the hook
# dead (launchApp then answers 0x80940033), and only a restart brings it back.
HOOKED = re.compile(r"\[SHELLCORE\] hooks installed:.*\blaunch=1\b")

# ShadowMount writes these once, as it comes up. Finding one means the log
# still holds the whole of this boot, so "no [GAME] started since" is evidence
# and not just an absence - see coldboot().
BOOT_BANNERS = ("[GAME] lifecycle watcher started",
                "[STARTUP] scanner startup sync begin")


def fetch(path, tries=3):
    """File text, None if it does not exist. Raises once every try failed:
    one slow FTP read must not be taken for a verdict."""
    for i in range(tries):
        try:
            return _fetch_once(path)
        except Exception:
            if i == tries - 1:
                raise
            time.sleep(2)


def _fetch_once(path):
    with FTP() as f:
        f.connect(HOST, PORT, timeout=15)
        f.login()
        try:
            f.set_pasv(True)
        except Exception:
            pass
        buf = []
        try:
            f.retrbinary("RETR " + path, buf.append)
        except error_perm:
            return None
        return b"".join(buf).decode("utf-8", "replace")


def sm_text():
    t = fetch(SM_LOG)
    if t is None:
        raise RuntimeError(f"no {SM_LOG}")
    return t


def sm_delta(base):
    """Everything logged since `base` bytes, across one rotation: a log
    shorter than its baseline was rotated, and its old tail is in .1."""
    cur = sm_text()
    if len(cur) >= base:
        return cur[base:]
    old = fetch(SM_LOG_OLD) or ""
    return old[base:] + cur


def sm_both():
    """The rotated log then the live one - a restart or a rotation can leave
    the title's last lifecycle lines only in .1."""
    return (fetch(SM_LOG_OLD) or "") + "\n" + sm_text()


def slot(text):
    # The image being unmounted after the last start frees the slot just as a
    # release does: a process cannot outlive its own mounted image. A console
    # shutdown / rest cycle does exactly that ("[SHUTDOWN] cleanup" unmounts
    # every image) and logs no release, which left the slot RESIDENT for good
    # and blocked every deploy and launch (2026-11-11). At ShadowMount startup
    # the unmount comes BEFORE the title's next start, so it never hides a
    # live start.
    s = text.rfind(STARTED)
    r = max(text.rfind(RELEASED), text.rfind(EXITED), text.rfind(IMAGE_CHECKED))
    if s < 0:
        return "FREE" if r >= 0 else "UNKNOWN"
    return "FREE" if r > s else "RESIDENT"


def coldboot(text):
    """COLDBOOT when the console has booted and never launched the title.

    slot() cannot tell "nothing has run" from "the log does not go back far
    enough", so it says UNKNOWN for both and the callers refuse - which on a
    cold boot deadlocks: the slot stays UNKNOWN until a launch, and nothing
    will launch while it is UNKNOWN.

    This settles it from evidence rather than from an absence. ShadowMount
    writes a startup banner as it comes up; everything after the LAST banner is
    this boot. If the title has neither started nor been released in that
    stretch, it has not run since the console came up, so the app slot is free.
    No banner means the log has rotated past the boot and nothing is proven.
    """
    at = max(text.rfind(b) for b in BOOT_BANNERS)
    if at < 0:
        return "NO"
    boot = text[at:]
    return "NO" if (STARTED in boot or RELEASED in boot or EXITED in boot) else "COLDBOOT"


def hookfresh(text):
    """FRESH when ShadowMount's last hook install has served no launch yet.

    The launch hook serves one launch, so `launch` restarts ShadowMount first.
    Right after a deploy (which restarts it itself) that second restart is
    wasted and has failed on its own (2026-11-12). Any title's start uses the
    hook up, not only ours."""
    hooks = [m.start() for m in HOOKED.finditer(text)]
    if not hooks:
        return "USED"
    return "USED" if text.rfind("[GAME] started: ") > hooks[-1] else "FRESH"


def foreign(text):
    """Other ShadowMount titles started and not released since: a launch now
    meets the PS5's "close the other app?" dialog (or "Can't start"), which no
    script can answer. Only titles ShadowMount mounted are seen."""
    running = []
    # A ShadowMount restart (or a console reboot) starts its log section anew:
    # nothing started before it is still running. A game's own exit leaves
    # "finalizing stopped application", with no "runtime layers released".
    pattern = (r"\[GAME\] started: (\S+)|runtime layers released: (\S+)"
               r"|finalizing stopped application: (\S+)|(\[STARTUP\] scanner startup sync begin)"
               r"|process exited, awaiting same-app handoff: (\S+)")
    for m in re.finditer(pattern, text):
        started, released = m.group(1), m.group(2) or m.group(3) or m.group(5)
        if m.group(4):
            running.clear()
        elif started and started != TID and started not in running:
            running.append(started)
        elif released in running:
            running.remove(released)
    return " ".join(running) if running else "NONE"


def web_status():
    """EVO's own /remote/status line (every build, release ones included), or
    None when nothing answers on the log port - EVO not running, or a build
    from before the web remote had it."""
    try:
        with urllib.request.urlopen(f"http://{HOST}:{LOG_PORT}/remote/status", timeout=4) as r:
            if r.status == 200:
                return r.read().decode("utf-8", "replace")
    except Exception:
        pass
    return None


def status_fields():
    # The web remote first: it is live in every build and never stale. The
    # status files are the dev remote's, and outlive the process.
    t = web_status()
    if not t:
        t = fetch("/data/evoplayer/evo_status")
    if not t:
        t = fetch(STATUS)
    if not t:
        return None
    return dict(tok.split("=", 1) for tok in t.split() if "=" in tok)


def heartbeat():
    a = status_fields()
    if a is None:
        return "ABSENT"
    if a.get("parked") == "1":
        return "PARKED"
    time.sleep(3)
    b = status_fields()
    if b is None:
        return "ABSENT"
    if b.get("parked") == "1":
        return "PARKED"
    return "RUNNING" if b.get("t") != a.get("t") else "STILL"


def wait_for(base, secs, needles, label):
    deadline = time.time() + secs
    while True:
        try:
            delta = sm_delta(base)
            if any((n.search(delta) if hasattr(n, "search") else n in delta)
                   for n in needles):
                return label
        except Exception:
            pass          # a missed poll is not a verdict; keep waiting
        if time.time() >= deadline:
            return "TIMEOUT"
        time.sleep(3)


def main(argv):
    if len(argv) < 2:
        sys.exit(__doc__)
    cmd = argv[1]
    try:
        if cmd == "slot":
            print(slot(sm_both()))
        elif cmd == "coldboot":
            print(coldboot(sm_both()))
        elif cmd == "hookfresh":
            print(hookfresh(sm_both()))
        elif cmd == "foreign":
            print(foreign(sm_both()))
        elif cmd == "heartbeat":
            print(heartbeat())
        elif cmd == "smlen":
            print(len(sm_text()))
        elif cmd == "wait-registered":
            print(wait_for(int(argv[2]), int(argv[3]), (INSTALLED, MOUNTED, MOUNT_READY, IMAGE_CHECKED), "REGISTERED"))
        elif cmd == "wait-started":
            print(wait_for(int(argv[2]), int(argv[3]), (STARTED,), "STARTED"))
        elif cmd == "wait-released":
            print(wait_for(int(argv[2]), int(argv[3]), (RELEASED, EXITED), "RELEASED"))
        elif cmd == "wait-hooks":
            print(wait_for(int(argv[2]), int(argv[3]), (HOOKED,), "HOOKED"))
        elif cmd == "wait-parked":
            deadline = time.time() + int(argv[2])
            while True:
                try:
                    a = status_fields()
                    if a and a.get("parked") == "1":
                        print("PARKED")
                        break
                except Exception:
                    pass
                if time.time() >= deadline:
                    print("TIMEOUT")
                    break
                time.sleep(2)
        elif cmd == "wait-quiet":
            # ShadowMount is still scanning/verifying/remounting while its log
            # grows. A launch sent then gets the PS5's "Can't start game or app"
            # dialog, which only a pad X press clears. Length, not timestamps:
            # the console clock and this host's clock are not the same.
            # "[MANUAL] scanned N manual source(s)" is a heartbeat logged every
            # scan_interval_s (15 s) even when nothing changes, so it never lets
            # the log go quiet: leave it out of the count. So is "[SKIP] game
            # info unavailable: <dir>", which a broken tile (no param.json, e.g.
            # /data/ps5upload/tile/PSUP00001) repeats on every one of those scans.
            # So is "[IMG] stale image cleanup begin/done", logged every 15 s
            # by the ShadowMount build seen 2026-11-21.
            quiet, limit = int(argv[2]), int(argv[3])
            deadline = time.time() + limit
            last, since = None, time.time()
            scan_noise = re.compile(r"(?m)^.*(\[MANUAL\] scanned \d+ manual source\(s\)"
                                    r"|\[SKIP\] game info unavailable: .*"
                                    r"|\[IMG\] stale image cleanup (?:begin|done))\n?")
            while True:
                try:
                    n = len(scan_noise.sub("", sm_text()))
                    if n != last:
                        last, since = n, time.time()
                    elif time.time() - since >= quiet:
                        print("QUIET")
                        break
                except Exception:
                    pass
                if time.time() >= deadline:
                    print("TIMEOUT")
                    break
                time.sleep(3)
        elif cmd == "smslice":
            for ln in sm_delta(int(argv[2])).splitlines():
                if TID in ln or "[rtld]" in ln or "crash" in ln.lower():
                    print(ln)
        else:
            sys.exit(__doc__)
    except Exception as e:
        sys.stderr.write(f"evo_lifecycle {cmd}: {e}\n")
        if cmd in ("slot", "heartbeat"):
            print("UNKNOWN")   # a verdict, not a failure: callers branch on it
            sys.exit(0)
        sys.exit(1)


if __name__ == "__main__":
    main(sys.argv)
