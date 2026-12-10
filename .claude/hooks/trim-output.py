#!/usr/bin/env python3
"""PreToolUse hook for Bash: block commands that dump big output into Claude's context.

Shell output was ~60% of all tool output in this project (2026-12-10 audit of 17
sessions): mostly code read with sed/grep/cat, full git diffs and whole PR bodies.
Every byte stays in context and is re-sent on each later call.

Blocked unless the pipeline already limits its output (| head, | tail, | wc,
| grep -c, -m N, -l ...):
  - git diff / git show with no --stat / --name-only / path / -U0 limit
  - sed -n 'A,Bp' spanning more than MAX_SED lines
  - recursive grep / rg with no -l / -c / -q / -m and no head
  - cat of a file over MAX_CAT bytes (resolved from the project dir)
  - gh pr view / gh issue view without --json

Add `# full-output` to the command to run it anyway (when the whole output is
really needed). Exit 2 = block; stderr goes back to Claude.
"""
import json
import os
import re
import sys

MAX_SED = 150
MAX_CAT = 12000
LIMITER = re.compile(r"^\s*(head|tail|wc|less|jq|python3?|awk|cut|sort|uniq|grep\s+(-\w*[clqm]|--count|--files))\b")
STATEMENT_SPLIT = re.compile(r"&&|\|\||;|\n")


def pipelines(cmd):
    for stmt in STATEMENT_SPLIT.split(cmd):
        parts = [p.strip() for p in re.split(r"(?<!\|)\|(?!\|)", stmt)]
        parts = [p for p in parts if p]
        if parts:
            yield parts


def limited(parts):
    return any(LIMITER.match(p) for p in parts[1:]) or re.search(r">\s*\S", parts[0]) is not None


def check(first, parts):
    if limited(parts):
        return None
    m = re.match(r"^(?:timeout\s+\d+\s+)?git\s+(?:-C\s+\S+\s+)?(diff|show)\b(.*)$", first)
    if m:
        rest = m.group(2)
        if re.search(r"--(stat|shortstat|numstat|name-only|name-status|quiet|exit-code|check|no-patch)\b|-s\b|--format|--pretty|-U0\b|\s--\s+\S", rest):
            return None
        return (f"Blocked: full `git {m.group(1)}` dumps every changed line into context. "
                f"Run it with --stat first, then diff one file at a time (`git {m.group(1)} -- path`), "
                "or pipe through `| head -N`.")
    m = re.search(r"\bsed\s+(?:-\w+\s+)*-n\s+['\"]?(\d+),(\d+)p", first)
    if m and int(m.group(2)) - int(m.group(1)) > MAX_SED:
        return (f"Blocked: sed range {m.group(1)},{m.group(2)} is over {MAX_SED} lines. "
                "Read only the range you need (Read tool with offset/limit, or a smaller sed range), "
                "after graphify / evo_search named the spot.")
    if re.match(r"^(grep\s+(-\w*[rR]\w*|--recursive)|rg)\b", first):
        if not re.search(r"\s-\w*[lcqL]\w*\b|\s-m\s*\d|--max-count|--files|--count|--quiet", first):
            return ("Blocked: recursive grep with no limit. Add `-l`, `-m N` or `| head -N`, "
                    "use the Grep tool with head_limit, or ask graphify / evo_search first.")
    m = re.match(r"^cat\s+(.+)$", first)
    if m:
        root = os.environ.get("CLAUDE_PROJECT_DIR", os.getcwd())
        for tok in m.group(1).split():
            tok = tok.strip("'\"")
            if tok.startswith("-"):
                continue
            path = tok if os.path.isabs(tok) else os.path.join(root, tok)
            try:
                size = os.path.getsize(path)
            except OSError:
                continue
            if size > MAX_CAT:
                return (f"Blocked: `cat {tok}` is {size // 1024} KB. Use the Read tool with offset/limit "
                        "for the part you need, or grep -n for the lines first.")
    if re.match(r"^gh\s+(pr|issue)\s+view\b", first) and "--json" not in first:
        return ("Blocked: `gh pr/issue view` prints the whole body and comments. Use "
                "`--json title,state,body -q ...` and `| head -N`, or --comments only when needed.")
    return None


def main():
    try:
        data = json.load(sys.stdin)
    except Exception:
        return 0
    cmd = (data.get("tool_input") or {}).get("command") or ""
    if "# full-output" in cmd:
        return 0
    for parts in pipelines(cmd):
        first = re.sub(r"^(?:cd\s+\S+|cd\s+\"[^\"]*\")\s*$", "", parts[0]).strip()
        msg = check(first, parts)
        if msg:
            sys.stderr.write(msg + " Add `# full-output` to the command if the whole output is really needed.\n")
            return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
