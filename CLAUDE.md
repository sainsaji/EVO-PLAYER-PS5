# EVO Player

Native media player for jailbroken PS5 (FW 13.60): PS5 Payload SDK, shipped as an
app module (`.ffpfsc`, title `PPSA99039`). UI is RmlUi on bare-metal `sceAgc`;
decode is `sceVideodec2` with an FFmpeg fallback. Full docs:
[docs/README.md](docs/README.md); read the linked doc before working deep in an area.

## Never do these (they panic the console or break the build)

- **Never deploy over a running EVO, never stack launches** (both kernel-panicked).
  Close with `evo-remote.sh quit` (stop media, drain GPU, park), then `close`
  (a kill, like the PS button; the script sends it only once `evo_status` says
  `parked=1` — a kill mid-GPU-submit panicked on 2026-09-18). Never send
  `tools/ps5-controllers/` by hand.
- **Never sweep kernel `.text`** (`kernel_copyout` over a range): panics every time.
- **Never call `sceVideoOutOpen` from a payload**: bogus handle, panics once a
  compute queue is allocated. → [video-decode.md](docs/hardware/video-decode.md)
- **Do not kill `kstuff`**: panics the console.
- **Bound every console-facing call with a timeout** (a resident payload never closes the elfldr socket).
- **Never call `make` directly** (Makefile lacks FFmpeg's transitive deps). Real
  build: `scripts/package-app.sh`; compile check only: `scripts/build-evoplayer.sh`.
- **No commits until verified.** Iterate uncommitted; one clean commit after build,
  tests and hardware check pass. "Push to PS" = build + deploy only, no poll loop.

## How to work

**Replies:** plain, simple words: result first, then the next step. No tables or extra detail unless I ask.

**Test on the console yourself.** After any fix: `evo-remote.sh quit` → `close` →
deploy → `launch`, then drive it with `screen` / `key` and read focus from `key`'s
output or `ui`. Use `key l3` + `tools/shot.sh grab` only to see pixels. Never ask
me to test what you can test, but never close a game I have running (`launch`
refuses on a foreign title; don't work around it). → [hardware-cycle.md](docs/console/hardware-cycle.md)

**Code rules** (iostream, libc imports, framebuffer colour order, `contentVersion`)
are in [projects/evoplayer/CLAUDE.md](projects/evoplayer/CLAUDE.md); RmlUi traps in
[ui_rml/CLAUDE.md](projects/evoplayer/ui_rml/CLAUDE.md).

**Use agy first.** Before editing code for an issue, ask: is it mostly mechanical
(settings row, screen from a worked example, boilerplate, host tests, reading big
logs/trees)? If yes, write the agy task and run `tools/agy-run.sh <name>`; don't
write it yourself. Claude keeps hardware decisions, console work, review and
commits; agy never touches the console or git. Verify its report and `git diff`
and re-run the checks. Say "agy: yes/no, because ..." in your first reply on an
issue. → [agy.md](docs/build/agy.md)

**GitHub issues:** start at [roadmap.md](docs/planning/roadmap.md); each issue body has a "References & sequencing" block.

**Fork contributions:** [CONTRIBUTING.md](CONTRIBUTING.md): one PR, one change; never
touch version, changelog, generated bundle or submodule pins; say how it was tested
on a PS5 and which AI tool wrote it.

## Other hard rules

- **One hardware path: the `.ffpfsc` app module.** `package-app.sh --ffpfsc` →
  `deploy-app.sh --ffpfsc` → `evo-remote.sh launch` (ShadowMount+ v1.7 does not
  auto-launch an update). Never push an EVO ELF. Layout questions go to the host
  renderer (`hui_preview.sh` kit, `uiview.sh` RmlUi), not the console.
- **Lifecycle truth is `/data/shadowmount/debug.log`** (`[GAME] started` /
  `runtime layers released`), not an exit code. One cycle at a time, stop at the
  first anomaly, never auto-retry.
- **Toolchain runs in the pinned Docker container.** `scripts/` and `tools/`
  re-run themselves via `docker compose` from Windows. From Git Bash call
  `docker compose run --rm -e PS5_HOST=... ps5-dev ./tools/...` and set
  `MSYS_NO_PATHCONV=1` when passing a container path.
- **Remote Play (chiaki-ng) works** (offline-activated, no PSN) and reaches system
  dialogs `key` can't (native IME, browser). Don't start a stream or any console
  action the owner didn't ask for; close EVO before sending payloads.
  → [remote-play.md](docs/console/remote-play.md). To type text without it set
  Settings → Interface & Storage → `KEYBOARD INPUT` = `VIRTUAL KEYBOARD`.
- **Diagnostics: `/mnt/usb0/evo.log`** (boot trace, breadcrumbs, decoder notes,
  per-file stats; klog gets the same live). `evo-remote.sh log [regex]` pulls it
  (last 120 lines or matches; full copy in `output/logs/evo.log`); `evo_status` is
  the live state line (`--usb-remote` builds). A timeout on an `evo-remote.sh`
  call is a normal, successful outcome.
- **Console `/fs` web route is read-only.** Delete over FTP (`tools/shot.sh clean`).
- **Write container scripts with the Write tool** (Python `write_text` adds CRLF).

## Quick commands

```bash
# build + deploy (always --usb-remote for testing)
docker compose run --rm ps5-dev ./scripts/package-app.sh --ffpfsc --usb-remote
docker compose run --rm ps5-dev ./scripts/deploy-app.sh --ffpfsc   # sha256-verified
docker compose run --rm ps5-dev ./scripts/build-evoplayer.sh       # compile check only

# reuse one container (~0.7 s/call); ./tools/dx.sh --stop before `docker compose build`
./tools/dx.sh ./tools/evo-remote.sh status

./tools/evo-remote.sh launch | quit | close | status | log [regex]
./tools/evo-remote.sh screen <id> | key <button>... | play <path>   # key l3 = screenshot
./tools/evo-remote.sh ui [--line]       # screen + focus + modal/toast as text
./tools/evo-remote.sh cycle --secs 60   # whole loop -> output/cycles/
./tools/shot.sh grab                    # -> output/screenshots/latest.png
./tools/hui_preview.sh                  # kit screens -> output/uiview/hui_*.png
./tools/uiview.sh --all                 # RmlUi screens -> output/uiview/rml_*.png
```

Everything else (evo-dash.py, provider-server.sh on the HOST, env vars): [tooling.md](docs/build/tooling.md).
`launch` waits for ShadowMount to idle (15 s quiet); launching mid-scan gives
"Can't start game or app", cleared only by X on the pad.

## Working efficiently

- **evo_search first** (MCP `evo-rag`, [tools/rag/](tools/rag/README.md)): code,
  docs, issues, memory, by meaning or name; then Read the `path:lines`. Grep only
  for an exact known string.
- **Check sibling repos before designing a fix** (decode, audio, A/V sync, GPU,
  providers): `evo_search` with `source: commits` or `source: thirdparty`, narrow
  with `path:`. Port by hand, check the licence, verify on console. EVO file names
  inside Jelly5 etc. are noise.
- **graphify for structure** (who calls / what breaks / how A reaches B): the
  `mcp__graphify__*` tools (`get_neighbors`, `get_node`, `shortest_path`,
  `query_graph`) or CLI `graphify explain|affected|path|query`. Run `affected`
  before changing a shared function. It misses function pointers and macros, so
  confirm "unused/safe to delete" with one Grep (a bare-symbol Grep gets the
  graph's callers injected by a hook: read those first). Not committed: build with
  `graphify extract . --code-only`; hooks keep it fresh. Skip the skill's doc/image
  pass. → [graph.md](docs/build/graph.md)
- **Read narrow**: `evo_rmlui_app.cpp`, `uiview_playback_rml.cpp`,
  `core/src/Application.cpp` are big. Don't re-read a file you just edited.
- **Keep shell output small** (a hook blocks big dumps): Read with a range,
  `--stat` then one file, `tail`/`grep` build logs, `gh --jq`.
- **Fewer calls**: chain related reads and console steps in one command; batch
  `key` presses in one `docker compose run ... bash -c`.
- **Patch scripts**: Write a file, run `python3 -X utf8 file.py` (no heredocs).

## Repo layout

`projects/evoplayer/`: `main.cpp` (entry, crash handlers) · `core/` (Application.cpp
frame loop + soft close, screens/, services/) · `media/` (decode, audio,
evo_agc_runtime.c) · `pp/` (pace, clock, seek) · `ui/` (nav/focus/input) ·
`ui_kit/` (screens on ps5-homebrew-ui) · `ui_rml/` (RmlUi + provider screens) ·
`addons/` (evo_net, provider seam, providers) · `assets/rml/` (embedded) · `src/`
(evo_usb_remote.c). Top level: `scripts/`, `tools/`, `assets/providers/` (served).
Boundaries: [architecture.md](docs/architecture/architecture.md).

## Key docs

[hardware-cycle](docs/console/hardware-cycle.md) ·
[tooling](docs/build/tooling.md) ·
[video-decode](docs/hardware/video-decode.md) (resume decode work here) ·
[memory-budget](docs/hardware/memory-budget.md) (direct 12 GB, flexible 448 MB; check `map_fail` before blaming a codec) ·
[agc-runtime](docs/hardware/agc-runtime.md) + [shader-compilation](docs/hardware/shader-compilation.md) ·
[hui-kit](docs/ui/hui-kit.md) ·
[providers](docs/providers/architecture.md) ·
[upscaler](docs/hardware/upscaler.md) ·
[proprietary](docs/proprietary.md) (licences)
