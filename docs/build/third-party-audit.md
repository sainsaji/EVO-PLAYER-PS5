# Third-party upstream audit — 2027-01-02

Every third-party dependency EVO pins, checked against its upstream. Nothing
here is applied: no pin changed, no container rebuilt, nothing hardware-checked.

Checked over the git protocol — `github.com` HTTP is proxied away in a cloud
session and `gh api` is scoped to this repo, so tags, logs and file contents
came from `ls-remote` and blob-filtered clones. GitHub *release bodies* are not
reachable that way, so notes below come from in-repo changelogs and commit
messages.

## Worth doing

**Lua 5.4.7 → 5.4.9.** `addons/src/lua/` is vendored Lua 5.4.7 (56 files,
compiled straight into the eboot). Upstream has 17 bug fixes since, several in
memory safety: a use-after-free in `luaV_finishset`, a shift overflow in UTF-8
decode, two GC bugs (a metatable in a weak table fooling the collector, a bad
write barrier for `__newindex`), constructor counter overflows, and wrong code
generation for indices with comparisons.

This matters more than anything else here because plugins are third-party Lua
from a marketplace (#397/#401), so that interpreter runs code EVO did not write.
A use-after-free reachable from plugin code is memory corruption on a console
that panics. Re-vendoring the sources is the whole job — no container rebuild.
`evo_lua_user.h` and the `io/os/package/debug`-excluded file list carry over.

**yt-dlp-ejs 0.8.0 → 0.9.0.** `third_party/yt-dlp-ejs/` is YouTube's JS
challenge solver at 0.8.0. 0.9.0 adds `tcl` player-variant support (#77) and a
prototype helper in setup (#81); the rest is CI and dev dependencies. YouTube
rotates its player, so this is the dependency that silently stops working. Two
`.min.js` files to drop in.

**dav1d 1.5.1 → 1.6.0.** Five releases. Frame-threading memory cut
significantly for block data, loop filter levels and CDFs — worth having given
4K software decode already runs the flexible pool dry. Also fixes "rare task
scheduling flaws that could stall or deadlock decoding" (which on EVO reads as a
freeze with nothing logged), optimises AVX2 film grain and msac store-to-load
stalls on Zen 2, and fixes out-of-bounds reads with negative strides and when
film grain spans pictures of different strides — all reachable from provider
streams. One-line bump in `scripts/build-dav1d.sh:40` plus a rebuild.

**`clflush` → `clflushopt`.** Two sites walk cache lines one serialising flush
at a time: `media/src/evo_agc_runtime.c:531` and `helpers/agc_probe.c:108`. The
comment at the first puts the menu-up cost at ~130,000 flushes a frame.
`CLFLUSHOPT` writes back without ordering each line against the next; the
closing `mfence` that makes it correct is already there. Zen 2 baseline —
pacbrew's `0027-addrlib-the-PS5-s-CPU-has-AVX2.patch` independently confirms the
ISA level. One instruction each.

Scope: the non-temporal path already bypasses this walk for aligned ranges, so
the win is on the fallback and on small ranges, not every frame.

**Anime4K: an untagged GAN family upstream.** `third_party/anime4k/` is
byte-identical to upstream `v4.0.1` — nothing to update. But `v4.0.1` is not the
tip: master carries a GAN (SRGAN) set that was never tagged, so it never showed
up as a release.

`Anime4K_3DGraphics_Upscale_x2_US` is 4 passes — cheaper than `CNN_x2_S` (5) —
and is tuned for 3D/CGI rather than line art, a content class the current AI
networks do not serve. `GAN_x2_S` (17 passes) and `GAN_x2_M` (23) sit under
`CNN_x2_UL` (25), which already ships, so they are inside a proven budget.

Tractable because `tools/gen_upscale_pipes.py` already parses the format: the
GAN shaders use the same directive set as the vendored CNN ones — `//!DESC
//!HOOK //!BIND //!SAVE //!WIDTH //!HEIGHT //!COMPONENTS //!WHEN`, nothing new.

Caveat: untagged master (added 2021-11-26, self-labelled "v4.1"), upstream's
last commit is 2024-04-26. Vendoring from master is a provenance step down from
what `third_party/anime4k/` does now; note it in the header. MIT either way.

**`sceAgcSuspendPoint` off the submitting thread.** `evo_agc_runtime.c` calls it
inline right after `sceAgcDriverSubmitDcb`, once per DCB. It cannot be dropped —
without it the OS kills the process as a GPU hang
(`GPU_FAULT_SUSPENDPOINT_TIMEOUT_IN_RUN_ASYNC`) — but pacbrew's
`0015-radv-ps5-submission-timing-CLFLUSHOPT-and-the-suspen.patch` measures it at
~0.3 ms and moves it to its own thread, because it need not be on the submitting
thread. ~2% of a 60 Hz budget. Higher risk than the rest; needs a hardware check
either side.

That patch also logs `claim_ms / copy_ms / flush_ms / agc_ms / suspend_ms` every
10 s, which is a good model for an `agc health` line in `evo.log`.

**Console-side `ftpsrv` → v0.23.** `CLAUDE.md` requires every console-facing
call to be timeout-bounded. Part of that is a resident payload never closing the
elfldr socket, but v0.22/v0.23 also fix transfer bugs that fit the symptoms:
partial reads and writes, partial writes not truncated on error, data offset not
reset after errors, active-mode transfers, PASV/PORT switching, `addr_len`
uninitialised before `accept()`, and `SIZE` not erroring on a missing file.
Worth updating and then re-testing how much of the timeout handling is still
load-bearing.

**Console-side `websrv` → v0.35: `/fs` gained HTTP Range.** `Accept-Ranges:
bytes`, single and suffix ranges (`bytes=-500` = last 500 bytes), `206` with
`Content-Range`, `416` when unsatisfiable. `evo-remote.sh watch` re-pulls all of
`/mnt/usb0/evo.log` each poll and diffs client-side; with Range it can ask for
`bytes=<last_size>-`. That cost grows with the log.

Still no `DELETE` — `/fs` remains read-only, now with range reads.

**A standing brick guard, free.** SDK `v0.50` adds official `libSceAgc` /
`libSceAgcDriver` stubs (`1a04f75`, 318 symbols). Do **not** link them: EVO
harvests its AGC imports from its own objects and refuses to emit a symbol no
object references, because a dead positional import whose NID is absent from
firmware makes the loader reject the module (CE-108255-1, no log — the
`sceAgcDcbDrawIndexOffset` lesson in #28). A flat 318-symbol stub reintroduces
exactly that.

Use it as ground truth instead. All 26 `sceAgc*` names EVO currently imports
appear in the SDK list. Checking a committed copy of that list in
`package-app.sh` turns this one-off into a build-time assertion.

The list also names compute dispatch entry points EVO does not bind
(`sceAgcDcbDispatchIndirect`, `sceAgcCbDispatch`,
`sceAgcDcbSetBaseDispatchIndirectArgs`) — the surface upscaler shaders would
need to run as real compute rather than draws.

## Worth knowing

**SDK `v0.42` → `v0.50` fixes a meson misconfiguration that bites dav1d now.**
`f5d40f0` renames `[target_machine]` to `[host_machine]` in
`host/toolchain/prospero.ini`. Meson does not use `target_machine` for host
detection, so at `v0.42` `host_machine.system()` falls back to the build machine
and reads `'linux'` during a cross-build. `scripts/build-dav1d.sh:88` asserts the
opposite. dav1d branches on it in eleven places; at `'linux'` it adds
`-D_GNU_SOURCE` project-wide and probes `libdl`/`dlsym` against the PS5 sysroot.
The probes are `required: false` so nothing fails loudly, but libdav1d is built
as a Linux target. Take the SDK bump with the dav1d bump.

Also in that range: IOMMU kernel writes (`kernel_iommu_copyin()`, a derived
softc address, QA-flag stubs) — a second route into kernel memory that is not a
`.text` sweep; kernel offsets for 14.00–14.22 (EVO targets 13.60, so this is
what a retarget would ride on); `killpg()`; `payload_args->payloadout` optional;
a quoting fix in the `prospero-meson` wrapper; pkgconf-3 compatibility; and
llvm-23 acceptance (EVO stays on 18 for CI parity — this only widens the range).

**pacbrew `v0.39` → `v0.41.1` adds a Vulkan/OpenGL stack, unverified.** Mesa
26.2.0 with RADV and zink, carried by 28 PS5 patches (~22k lines): a winsys on
AGC without DRM, GFX1013 on AGC's rings, geometry and tessellation as compute,
`VK_KHR_display` on VideoOut, mesh/task shaders, ray tracing, OpenGL via zink,
EGL, `libGL.so.1`. Its own PKGBUILD header says:

> These patches are AI slop generated by claude.ai. It seems to work, but
> comments in the code are not to be trusted, and there are probably lots of
> issues with it.

Not a reason to revisit the bare-metal `sceAgc` decision. The useful parts of
that release — patch `0015` — are extracted above.

Also there: `libx264` is new and `ffmpeg/PKGBUILD` now builds `--enable-gpl
--enable-libx264`. Encode-only, so no gain for a player, but it is a licence
change to keep out of `docs/proprietary.md` if the sysroot is refreshed. pacbrew
FFmpeg is still 7.0.1; `libsmb2` (6.2) and `libxml2` (2.13.5) are unchanged
between the two pins.

**Housekeeping.** CMake `3.31.6` → `3.31.12` stays in-series, so the documented
reason for avoiding 4.x (it dropped `cmake_minimum_required(<3.5)`, breaking
pacbrew PKGBUILDs) is untouched; needs a new `CMAKE_SHA256`. Ninja `1.12.1` →
`1.13.2`, new `NINJA_SHA256`. DXC `v1.9.2607` → `v1.10.2611`, `Dockerfile.amdllpc`
only, and the `.pipe` → amdllpc path does not use DXC for the shaders EVO ships.

**Already current, nothing to do.** AMDVLK `v-2025.Q2.1` is the latest tag.
zlib 1.3.2. MkPFS: `package-app.sh:735` already passes `--compression-backend
zlib`, which is what keeps ISA-L out — upstream removed ISA-L from
auto-selection (`8503082`) because its PFSC blocks can be rejected by the PS5
hardware inflater, and the README now warns of kernel panics. The pin predates
that fix, so the explicit flag is what makes it safe. Leave it alone.

**Not really trackable.** `addons/src/cJSON.c` is a ~514-line API-compatible
subset, not upstream's ~3,000-line file (no `CJSON_VERSION_*` macros) — upstream
`v1.7.19` fixes have to be read against the subset by hand if at all.
`third_party/new_nid.txt` is an EVO-generated report; upstream `sce_symbols`
gained several thousand PS5 NIDs on 2027-01-01, so regenerating would resolve
more unknowns, but none of it is load-bearing. `third_party/fsrcnnx/` carries
two GLSL nets with no upstream version marker.

**Could not check.** `third_party/ps5-homebrew-ui/` — the UI kit every screen
now draws through — is cloned unchanged, untracked, and empty in a fresh
checkout, with no pin file anywhere in the tree (the PR template refers to "the
new pin", so it lives in commit messages). `blackbearreloaded/ps5-homebrew-ui`
also would not resolve from this session. Given it is now the UI layer, a
recorded pin in-tree would make it auditable.

## Order

Cheapest and most certain first: Lua 5.4.9, then yt-dlp-ejs 0.9.0, then
`clflushopt`, then the AGC symbol assertion. Then dav1d 1.6.0 together with SDK
v0.50 (one rebuild, and the SDK fix is what makes the dav1d build correct).
Then the Anime4K GAN/3DGraphics tiers, which are real feature work but blocked
on nothing. Then console-side `ftpsrv`/`websrv` and the `watch` Range change.
Then CMake/Ninja. pacbrew last, and only for what is already extracted above.
