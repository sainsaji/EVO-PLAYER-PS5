"""Keep graphify-out/graph.json current while code is edited, not only on commit.

PostToolUse (Edit|Write|Bash): when a code file changed (or a Bash command that
rewrites code ran: agy-run, sed -i, git restore/stash/apply, patch), stamp
graphify-out/.dirty and start one detached worker. The worker waits until edits
pause for a few seconds, runs `graphify update .` (incremental, no LLM, ~4-15 s),
and loops while new edits arrive. The MCP server hot-reloads the new graph.

Fails open; never blocks a tool call. See docs/build/graph.md.
"""
import json
import os
import re
import shutil
import subprocess
import sys
import time

ROOT = os.environ.get("CLAUDE_PROJECT_DIR") or os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
OUT = os.path.join(ROOT, "graphify-out")
DIRTY = os.path.join(OUT, ".dirty")
LOCK = os.path.join(OUT, ".refresh.lock")
LOGF = os.path.join(OUT, "refresh.log")
CODE_EXT = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".inc", ".py", ".js",
            ".mjs", ".ts", ".sh", ".go", ".rs", ".java", ".cs"}
BASH_REWRITES = re.compile(r"agy-run|sed\s+-i|git\s+(restore|stash|apply|cherry-pick|revert)|\bpatch\b")
QUIET_SECS = 4
STALE_LOCK_SECS = 600


def touch(p):
    with open(p, "a"):
        os.utime(p, None)


def worker_alive():
    try:
        return time.time() - os.path.getmtime(LOCK) < STALE_LOCK_SECS
    except OSError:
        return False


def spawn_worker():
    flags = 0
    if os.name == "nt":
        flags = subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP
    subprocess.Popen([sys.executable, "-X", "utf8", os.path.abspath(__file__), "--worker"],
                     cwd=ROOT, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                     stderr=subprocess.DEVNULL, close_fds=True, creationflags=flags)


def hook():
    if not os.path.isfile(os.path.join(OUT, "graph.json")):
        return
    d = json.loads(sys.stdin.buffer.read().decode("utf-8", "replace"))
    t = d.get("tool_input") or {}
    if d.get("tool_name") == "Bash":
        if not BASH_REWRITES.search(str(t.get("command") or "")):
            return
    else:
        fp = str(t.get("file_path") or "")
        if os.path.splitext(fp)[1].lower() not in CODE_EXT:
            return
        rel = os.path.relpath(os.path.abspath(fp), ROOT).replace("\\", "/")
        if rel.startswith("..") or rel.startswith(("graphify-out/", "third_party/", "output/", "build/")):
            return
    touch(DIRTY)
    if not worker_alive():
        touch(LOCK)
        spawn_worker()


def worker():
    exe = shutil.which("graphify")
    if not exe:
        return
    env = dict(os.environ, PYTHONHASHSEED="0", GRAPHIFY_MAX_WORKERS="1")
    flags = subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0
    try:
        while True:
            touch(LOCK)
            try:
                stamp = os.path.getmtime(DIRTY)
            except OSError:
                return
            wait = QUIET_SECS - (time.time() - stamp)
            if wait > 0:
                time.sleep(wait)
                continue
            t0 = time.time()
            r = subprocess.run([exe, "update", "."], cwd=ROOT, env=env, capture_output=True,
                               text=True, encoding="utf-8", errors="replace",
                               timeout=STALE_LOCK_SECS - 60, creationflags=flags)
            with open(LOGF, "a", encoding="utf-8") as f:
                tail = (r.stdout + r.stderr).strip().splitlines()[-2:]
                f.write("%s rc=%d %.1fs %s\n" % (time.strftime("%Y-%m-%d %H:%M:%S"),
                                                 r.returncode, time.time() - t0, " | ".join(tail)))
            try:
                if os.path.getmtime(DIRTY) <= stamp:
                    os.remove(DIRTY)
                    return
            except OSError:
                return
    finally:
        try:
            os.remove(LOCK)
        except OSError:
            pass


if __name__ == "__main__":
    try:
        worker() if "--worker" in sys.argv else hook()
    except Exception:
        pass
