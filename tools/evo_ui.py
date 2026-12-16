#!/usr/bin/env python3
"""
tools/evo_ui.py - #115: read EVO's UI state as text (called by evo-remote.sh).

EVO reports the screen, the focused element, any modal and toast as one JSON
document. Two ways to get it, tried in this order:
  web  GET http://<ps5>:9780/remote/ui, keys by POST /remote - every build,
       release ones included (the phone remote, evo_phone_remote.h)
  ftp  /mnt/usb0/evo_ui.json, keys through evo_cmd - --usb-remote builds
So the remote navigates without a screenshot either way.

  evo_ui.py show [--line]        pretty JSON (or just the one-line summary)
  evo_ui.py key <button>...      press each button in turn; after each, wait
                                 for the state it produced and print its line

Env: PS5_HOST, FTP_PORT (2121), PS5_LOG_PORT (9780), EVO_KEY_WAIT (seconds
per press, default 2.5), EVO_REMOTE=web|ftp to force one transport.
"""
import io
import json
import os
import sys
import time
import urllib.request
from ftplib import FTP, error_perm

HOST = os.environ["PS5_HOST"]
PORT = int(os.environ.get("FTP_PORT", "2121"))
LOG_PORT = int(os.environ.get("PS5_LOG_PORT", "9780"))
UI_PATHS = ["/mnt/usb0/evo_ui.json", "/data/evoplayer/evo_ui.json"]
CMD_PATHS = ["/mnt/usb0/evo_cmd", "/data/evoplayer/evo_cmd"]


class Web:
    """The phone remote's endpoints on EVO's log server."""
    name = "web"

    def __init__(self):
        self.base = "http://%s:%d" % (HOST, LOG_PORT)

    def __enter__(self):
        return self

    def __exit__(self, *a):
        return False

    def alive(self):
        try:
            with urllib.request.urlopen(self.base + "/remote/status", timeout=3) as r:
                return r.status == 200
        except Exception:
            return False

    def read_state(self):
        try:
            with urllib.request.urlopen(self.base + "/remote/ui", timeout=4) as r:
                st = json.loads(r.read().decode("utf-8", "replace"))
        except Exception:
            return None
        return st if st.get("ui") else None

    def fresh_state(self):
        # The snapshot is only built while someone asks: the first answer
        # after a quiet spell can be old or empty. Ask, give the frame loop a
        # few frames, ask again.
        self.read_state()
        time.sleep(0.4)
        return self.read_state()

    def send(self, cmd):
        req = urllib.request.Request(self.base + "/remote", data=cmd.encode(), method="POST",
                                     headers={"X-EVO-Input": "1", "Content-Type": "text/plain"})
        try:
            with urllib.request.urlopen(req, timeout=4) as r:
                return r.status == 200
        except Exception:
            return False


class Ftp:
    """The USB dev remote's files (--usb-remote builds)."""
    name = "ftp"

    def __enter__(self):
        self.f = FTP()
        self.f.connect(HOST, PORT, timeout=10)
        self.f.login()
        try:
            self.f.set_pasv(True)
        except Exception:
            pass
        return self

    def __exit__(self, *a):
        try:
            self.f.quit()
        except Exception:
            pass
        return False

    def read_state(self):
        # EVO writes the /data copy always and the USB copy only while no video
        # plays, so the USB one goes stale during playback (a picker over a video).
        # The newer t_ms (console uptime, survives an EVO restart; seq does not)
        # is the live state.
        best = None
        for p in UI_PATHS:
            buf = []
            try:
                self.f.retrbinary("RETR " + p, buf.append)
            except error_perm:
                continue
            try:
                st = json.loads(b"".join(buf).decode("utf-8", "replace"))
            except ValueError:
                continue   # caught between write and rename - next read is whole
            if best is None or st.get("t_ms", 0) > best.get("t_ms", 0):
                best = st
        return best

    def fresh_state(self):
        return self.read_state()

    def send(self, cmd):
        for p in CMD_PATHS:
            try:
                self.f.storbinary("STOR " + p, io.BytesIO((cmd + "\n").encode()))
                return True
            except Exception:
                continue
        return False


def transport():
    forced = os.environ.get("EVO_REMOTE", "")
    if forced == "ftp":
        return Ftp()
    w = Web()
    if forced == "web" or w.alive():
        return w
    return Ftp()


def summary(st):
    """[focus] #id "text" (item i/n, doc) on Screen  [modal ...] [toast ...]"""
    if not st:
        return "[focus] (no UI state - EVO not running, or a build without the web remote and no --usb-remote)"
    ui = st.get("ui", {})
    scr = ui.get("screen") or {}
    foc = ui.get("focused")
    if foc:
        idn = "#" + foc["id"] if foc.get("id") else "<" + foc.get("tag", "?") + ">"
        where = "item %d/%d" % (foc.get("index", 0), foc.get("total", 0))
        line = '[focus] %s "%s" (%s, %s)' % (idn, foc.get("text", ""), where, foc.get("doc", ""))
    else:
        line = "[focus] (none)"
    line += " on %s(%s)" % (scr.get("name", "?"), scr.get("id", "?"))
    modal = ui.get("modal")
    if modal:
        line += ' [modal %s: "%s"]' % (modal.get("kind"), modal.get("text", "")[:80])
    if ui.get("toast"):
        line += ' [toast: "%s"]' % ui["toast"][:80]
    np = ui.get("native_player")
    if np:
        line += " [player osd=%d paused=%d%s]" % (
            np.get("osd_visible", False), np.get("paused", False),
            " " + np["active_overlay"] if np.get("active_overlay") else "")
    return line + "  (seq %s)" % st.get("seq", "?")


def cmd_show(args):
    with transport() as t:
        st = t.fresh_state()
    if "--line" not in args and st:
        print(json.dumps(st, indent=2, ensure_ascii=False))
    print(summary(st))
    return 0 if st else 1


def cmd_key(buttons):
    wait = float(os.environ.get("EVO_KEY_WAIT", "2.5"))
    with transport() as t:
        st = t.fresh_state()
        for b in buttons:
            seq = st.get("seq") if st else None
            if not t.send("key %s" % b):
                sys.stderr.write("could not send key %s over %s\n" % (b, t.name))
            deadline = time.time() + wait
            changed = False
            while time.time() < deadline:
                time.sleep(0.15)
                cur = t.read_state()
                if cur and cur.get("seq") != seq:
                    # Let a burst of writes (an animation, a list refill)
                    # settle so the line shows where focus came to rest.
                    time.sleep(0.25)
                    st = t.read_state() or cur
                    changed = True
                    break
            else:
                st = t.read_state() or st
            print("%-8s %s%s" % (b, summary(st), "" if changed else "  (unchanged)"))
    return 0


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    if sys.argv[1] == "show":
        return cmd_show(sys.argv[2:])
    if sys.argv[1] == "key" and len(sys.argv) > 2:
        return cmd_key(sys.argv[2:])
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main())
