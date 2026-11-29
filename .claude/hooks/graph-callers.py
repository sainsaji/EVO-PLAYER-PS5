"""PreToolUse (Grep|Bash): when the search is for one symbol name, put the code
graph's answer (where it is defined, who calls it) next to the search, so the
graph is consulted first and grep only confirms. Anything else falls through to
graphify's own generic hint (`graphify hook-guard search`).

Fails open: any error prints nothing and the tool call goes ahead unchanged.
See docs/build/graph.md.
"""
import json
import os
import re
import shlex
import shutil
import subprocess
import sys

ROOT = os.environ.get("CLAUDE_PROJECT_DIR") or os.getcwd()
GRAPH = os.path.join(ROOT, "graphify-out", "graph.json")
IDENT = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*(::[A-Za-z_][A-Za-z0-9_]*)*$")
MAX_CALLERS = 15


def symbol_from_pattern(p):
    if not isinstance(p, str):
        return None
    s = p.strip()
    # peel regex decorations people put around a name
    for junk in ("\\b", "\\(", "\\s*", "^", "$", "(", ")", "\\w*"):
        s = s.replace(junk, "")
    s = s.strip()
    if len(s) < 4 or not IDENT.match(s):
        return None
    return s


def pattern_from_bash(cmd):
    m = re.search(r"(?:^|[|;&(]\s*|\s)(?:git\s+grep|grep|rg|egrep)\s+([^|;&]*)", cmd)
    if not m:
        return None
    try:
        toks = shlex.split(m.group(1))
    except ValueError:
        return None
    i = 0
    while i < len(toks):
        t = toks[i]
        if t in ("-e", "--regexp"):
            return toks[i + 1] if i + 1 < len(toks) else None
        if t.startswith("-"):
            # flags that take a value
            if t in ("-A", "-B", "-C", "-m", "-g", "--glob", "-t", "--type", "--include", "--exclude"):
                i += 1
            i += 1
            continue
        return t
    return None


def explain(sym):
    exe = shutil.which("graphify")
    if not exe:
        return None, None
    try:
        r = subprocess.run([exe, "explain", sym, "--all"], cwd=ROOT, capture_output=True,
                           text=True, encoding="utf-8", errors="replace", timeout=8)
    except Exception:
        return None, None
    return r.returncode, r.stdout


def summarize(sym, code, out):
    lines = out.splitlines()
    if code == 3:
        cands = [l.strip() for l in lines[1:] if l.strip() and not l.strip().startswith("id:")]
        return ("graphify: '%s' matches several symbols: %s. Run `graphify explain <id>` "
                "for the one you mean." % (sym, "; ".join(cands[:8])))
    if code == 4:
        return ("graphify: '%s' is not in the code graph (macro, string, vendored or "
                "ignored file). Grep is the right tool here." % sym)
    if code != 0:
        return None
    src = next((l.split(":", 1)[1].strip() for l in lines if l.strip().startswith("Source:")), "?")
    node = next((l.split(":", 1)[1].strip() for l in lines if l.startswith("Node:")), sym)
    callers = [l.strip()[4:] for l in lines
               if l.strip().startswith("<--") and "[contains]" not in l]
    callees = [l for l in lines if l.strip().startswith("-->")]
    msg = ["graphify (code graph) for %s, defined at %s:" % (node, src)]
    if callers:
        msg.append("Called/used by %d:" % len(callers))
        msg += ["  " + c for c in callers[:MAX_CALLERS]]
        if len(callers) > MAX_CALLERS:
            msg.append("  ... +%d more (`graphify explain \"%s\" --all`)" % (len(callers) - MAX_CALLERS, sym))
    else:
        msg.append("NO callers in the graph.")
    msg.append("Calls %d symbols. INFERRED edges are name matches; the grep below "
               "confirms what the graph cannot see (function pointers, macros, "
               "comments, ignored files). Impact of a change: `graphify affected \"%s\"`."
               % (len(callees), sym))
    return "\n".join(msg)


def fallback(raw):
    exe = shutil.which("graphify")
    if not exe:
        return
    try:
        r = subprocess.run([exe, "hook-guard", "search"], input=raw, cwd=ROOT,
                           capture_output=True, timeout=8)
        sys.stdout.buffer.write(r.stdout)
    except Exception:
        pass


def main():
    raw = sys.stdin.buffer.read()
    if not os.path.isfile(GRAPH):
        return
    try:
        d = json.loads(raw.decode("utf-8", "replace"))
    except Exception:
        return
    t = d.get("tool_input") or {}
    tool = d.get("tool_name")
    if tool == "Grep":
        sym = symbol_from_pattern(t.get("pattern"))
    elif tool == "Bash":
        cmd = str(t.get("command") or "")
        if not re.search(r"\b(grep|rg|egrep)\b", cmd):
            return
        sym = symbol_from_pattern(pattern_from_bash(cmd))
    else:
        return
    if not sym:
        fallback(raw)
        return
    code, out = explain(sym)
    text = summarize(sym, code, out or "") if code is not None else None
    if not text:
        fallback(raw)
        return
    print(json.dumps({"hookSpecificOutput": {"hookEventName": "PreToolUse",
                                             "additionalContext": text}}))


if __name__ == "__main__":
    try:
        main()
    except Exception:
        pass
