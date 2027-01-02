# Proprietary files

**Nothing in `proprietary/` is ever committed.** It is excluded by
`.gitignore`, and so are `*.sprx`, `*.self`, `*.pkg`, `*.pup`, `*.sfo`, `*.key`
and `*.pem` wherever they appear in the tree.

Do not commit, and do not paste into issues:

- Sony `.sprx` / `.self` system modules, decrypted or otherwise
- Any part of the official Prospero SDK, including `prospero-pub-cmd`
- Console dumps, kernel dumps, `pfsSKKey` material
- Private keys, certificates, credentials, PSN account data

This repository builds entirely from open sources. Nothing in the normal build
([build/building.md](build/building.md)) needs a proprietary file. Proprietary material is
only ever needed for *optional* research paths, and each of those fails loudly rather than
silently substituting something wrong.

## Layout

```
proprietary/
├── README.md          committed - explains the layout
├── sprx/              your decrypted Sony modules      (ignored)
├── tools/             licensed Sony tooling            (ignored)
└── keys/              never share these                (ignored)
```

## Calling a Sony module

EVO does not need a Sony module on disk to call one. System PRXs the SDK has no link stub
for are imported **by name**: a plain list of exported symbols in
`tools/native-app/stubs/prx/*.syms` becomes a stub library, and the converter derives the
NID from the name and emits a real PS5 import, so the loader maps the module from the
console's own firmware at start ([architecture/app-module.md](architecture/app-module.md#system-prx-imports)).
Only modules under `/system/common/lib` can be imported this way.

The SDK's own route, generating a stub `.so` from a decrypted `.sprx` with
`sce_stubs/genstub.py` and `aerolib.csv`, still exists. If you ever use it, the module
must come from **your own console**, live in `proprietary/sprx/`, and never be committed.
The generated `.c` holds only symbol names, but the `.sprx` it came from stays out of the
repository regardless. Symbols whose NID is not in `aerolib.csv` come out as raw NID strings,
which is a naming gap, not a failure.

## Licensed Sony tooling (fPKG signing)

True signed `.pkg` creation needs `prospero-pub-cmd` from the official Prospero
SDK. If you hold a legitimate licensed copy:

```
proprietary/tools/prospero-pub-cmd
```

`scripts/package-pkg.sh` (an unused leftover) checks for it and **refuses with a clear
message** when it is absent. EVO does not need it: the `.ffpfsc` image needs no
signing tool, and the fake-signed `.pkg` (`package-app.sh --pkg`) is built by
ps5-pkgkit, an open-source (GPL-3.0-or-later) Python tool fetched at build time
and pinned by sha256 in `scripts/setup-pkgkit.sh`
([build/packaging.md](build/packaging.md)).

## Fail loudly, never substitute

An absent optional proprietary dependency must produce a clear error, not a silent
fallback. `proprietary/tools/prospero-pub-cmd` missing makes `package-pkg.sh --format pkg`
exit with an explanation; `proprietary/` missing entirely changes nothing about the build.

## Third-party open-source code in the build

Not proprietary, but recorded here so the licences are in one place.

| Component | Where | Licence | Notes |
|---|---|---|---|
| AMD FidelityFX Super Resolution 1.0 (EASU + RCAS) | ported to GLSL in `tools/gen_upscale_pipes.py` → `projects/evoplayer/shaders/agc/upscale_{easu,rcas}.pipe` | MIT, © Advanced Micro Devices | #103 Sharp upscaler. A port of `ffx_fsr1.h`'s float path, not a copy of the header |
| ps5-homebrew-dev-protocol launch/close controllers | `tools/ps5-controllers/` (vendored unchanged, with `COPYING`) | GPL-3.0-or-later, © BlackBearReloaded; adapted from shsrv/websrv © John Törnblom | Dev tooling only: standalone ELF payloads sent to elfldr by `evo-remote.sh`. Never linked into EVO or shipped in the `.ffpfsc` |
| Anime4K `Restore_CNN_M` (v4.0.1) | `third_party/anime4k/` (vendored unchanged) → `upscale_rst_*.pipe` | MIT, © bloc97 | AI RESTORE before the AI upscaler |
| Anime4K `Upscale_CNN_x2` S and M | `third_party/anime4k/` (vendored unchanged, with its `LICENSE`) → `upscale_a4k_*.pipe` | MIT, © bloc97 | #103 AI upscaler. The network weights are the literal constants in those mpv hooks |
| Noto Sans Thai; Noto Sans CJK SC/JP/KR (subset OTF) | Thai in `assets/fonts/NotoSansThai-Regular.ttf` (embedded); CJK is not embedded (4-8 MB a script): `/data/evoplayer/fonts/NotoSans{SC,JP,KR}-Regular.otf`, loaded when present | SIL OFL 1.1, © The Noto Project Authors | Complex-script faces the kit shapes with (`ui_kit/src/evo_hui_complex.cpp`) for scripts the baked UI fonts lack |
| Noto Sans (Latin, Greek, Cyrillic), Arabic, Hebrew, Symbols, Symbols 2; Noto Sans Devanagari, Bengali, Tamil, Telugu, Malayalam | Baked into `assets/hui/fonts/noto-fallback.huifont` (source TTFs in `third_party/ps5-homebrew-ui/third_party/fonts/`, licence `Noto-LICENSE.txt` beside the atlas); the Indic faces are embedded whole in `assets/fonts/NotoSans{Devanagari,Bengali,Tamil,Telugu,Malayalam}-Regular.ttf` | SIL OFL 1.1, © The Noto Project Authors | #128 fallback font and run-time shaping for the kit screens (`ui_kit/src/evo_hui_complex.cpp`) |
| Provider logos: Jellyfin, Emby, Stremio | `assets/icons/brand_{jellyfin,emby,stremio}.png`, rendered from Simple Icons 13.21.0 SVGs in each brand's colour | Path data CC0-1.0 (Simple Icons); the logos are the trademarks of their owners | Shown only to name the service in the provider chooser and header. `brand_plex.png` is a plain chevron drawn for EVO in Plex's colour (Simple Icons only has the wordmark) |
| Nuvio logo mark | `assets/icons/brand_nuvio.png`, cut from `assets/nuvio/assets/brand/app_logo_mark.png` (the bundled NuvioTVSmart build) | As the bundled Nuvio app; the mark is Nuvio's | Same use as above |
| Mozilla CA root certificates | `projects/evoplayer/assets/certs/cacert.pem` (curl.se's PEM extract of Mozilla's NSS store, unchanged, checked against its published SHA-256) | MPL-2.0, © Mozilla | TLS certificate verification in `evo_net.c` (0.14.1). Refresh from https://curl.se/ca/cacert.pem |
| ps5-homebrew-ui | `third_party/ps5-homebrew-ui/` (cloned unchanged, own `LICENSE`); compiled into the app via `ui_kit/`; shader ported to `ui_sdf.pipe` | GPL-3.0-or-later, © BlackBearReloaded | EVO's own screens ([ui/hui-kit.md](ui/hui-kit.md)). Bundled from it: the Inter, Montserrat and DejaVu Sans Mono baked fonts (`assets/hui/fonts`, each with its licence file) and the "glass" sound effects (`assets/hui/sfx`, the author's own, project licence). Third-party notices: `third_party/ps5-homebrew-ui/THIRD_PARTY_NOTICES.md` |
| PS5_Vulkan GPU broker (owner side) | `projects/evoplayer/gpu_broker/server.cpp`, `packet_io.c`, `protocol.h` and headers (vendored from mihawk-99/PS5_Vulkan f410e67) | LGPL-2.1-or-later, © Mihawk-99 | #237: EVO is the GPU owner for the browser's WebProcess ([ui/browser.md](ui/browser.md), "Mesa through EVO's GPU broker") |
| BrowserPS5 GPU transport | `projects/evoplayer/gpu_broker/packet_io_tcp.c`, `packet_io_tcp.h` (vendored unchanged from ramalhoboss/BrowserPS5 v1.0.0-rc17) | LGPL-2.1-or-later, © BrowserPS5 contributors | The broker's transport (TCP + named shared memory) for BrowserPS5's WebProcess payloads; replaces `packet_io.c` in the build |
| BrowserPS5 RN engine | `projects/evoplayer/assets/bps5/` (not in git: `tools/fetch_browserps5.py` takes it from the v1.0.0-rc17 release, with its `LICENSE`, `THIRD-PARTY-NOTICES.md` and a `SOURCE.txt` pointing at the source tag); shipped in the `.ffpfsc` | GPL-3.0-or-later, © BrowserPS5 contributors (bundles WebKit, Mesa, GStreamer, FFmpeg and others: its notices) | The Web section's browser: `browser.elf` and its engine run as payloads, EVO is their title (`src/evo_browser_bps5.c`, which re-implements its title link protocol and pad mapping) |
| RADV PS5 platform layer | `projects/evoplayer/gpu_broker/radv_ps5_platform.c/.h` (from mihawk-99/PS5_Mesa 1ba9874) | MIT, © Mihawk-99 / Mesa authors | Same; `compat/` replaces the few Mesa util headers it uses |
| Mesa GPU bundle for ProsperoWeb | Not in EVO: `tools/build_mesa_bundle.sh` makes `ps5_mesa_gpu.o` from Prospero Browser's prebuilt stack; published as the ProsperoWeb fork's release `mesa-bundle-1` | Mesa/Zink/RADV MIT; PS5_Vulkan broker client LGPL-2.1-or-later; libps5platform (mihawk-99/PS5_PayloadSDK b83202b) GPL-3.0-or-later | Linked into the fork's engine ELF (GPL-3.0), never into the `.ffpfsc`; the release notes name the source revisions |
| QuickJS-NG v0.17.0 | `projects/evoplayer/addons/src/quickjs-amalgam.c` + `addons/include/quickjs.h` (the release's amalgamation, unchanged, SHA-256 `a0955463…5cfeb`) | MIT, © Fabrice Bellard, Charlie Gordon, the QuickJS-NG authors | Runs yt-dlp's challenge solver for full-length YouTube links (`addons/src/evo_yt_link.c`). Interpreter only, no `std`/`os` modules |
| Lua 5.4.7 | `projects/evoplayer/addons/src/lua/` (the release's core and base, coroutine, math, string, table and utf8 libraries, unchanged, from lua-5.4.7.tar.gz SHA-256 `9fbf5e28…1e30`; `evo_lua_user.h` is EVO's own) | MIT, © Lua.org, PUC-Rio | Runs plugins (`addons/src/evo_plugin_lua.c`, [plugins/format.md](plugins/format.md)). No `io`/`os`/`package`/`debug` |
| yt-dlp-ejs 0.8.0 (YouTube challenge solver) | `third_party/yt-dlp-ejs/` (`lib.min.js`, `core.min.js`, unchanged, with `LICENSE`) → `addons/src/evo_ytjs_blob.c` via `tools/gen_ytjs_blob.py` | Unlicense; bundles meriyah 6.1.4 (ISC) and astring (MIT), named in `lib.min.js`'s header | Solves the `n` value of a YouTube HLS link. Update by copying a newer release's two files and re-running the generator |
| libsmb2 | Linked from PS5 Payload SDK sysroot (`/opt/ps5-payload-sdk/target/user/homebrew/lib/libsmb2.a`) | LGPL-2.1-or-later, © Ronnie Sahlberg | SMB client library used for Samba and Windows network share browsing and AVIO streaming (`evo_smb_io.c`, `SmbClient.cpp`) |
| FSRCNNX x2 8-0-4-1 and 16-0-4-1 (igv/FSRCNN-TensorFlow release 1.1) | `third_party/fsrcnnx/` (the two `.glsl` files unchanged, with `COPYING` and `COPYING.LESSER`) -> `shaders/agc/upscale_fsrcnnx8_p00..p12` + `upscale_fsrcnnx_final` via `tools/gen_upscale_pipes.py` | LGPL-3.0-or-later, (C) 2017-2021 igv | #123 live-action upscaler: AI NETWORK → LIVE ACTION (see below) |

Live-action network (#123), shipped 2026-11-28. FSRCNNX x2 8-0-4-1
(igv/FSRCNN-TensorFlow 1.1) has LGPL-3.0-or-later weights, which fit EVO's
GPL-3.0; the training data is undocumented. The AGC port is a modified version
(generated passes, not the original GLSL). It runs as 13 conv passes and a
final pass at about 2.3 ms per 1080p to 4K frame on the PS5 Pro, with no
black tiles; the tile-sized holes seen in an earlier attempt on 2026-10-08 came
from that attempt's own translation. Also checked: ArtCNN (MIT, anime-aimed), CuNNy (LGPL-3.0, visual novels), RAVU
(LGPL-3.0 at repo level, per-file headers unchecked).

Since 2026-11-20 the 8-0-4-1 network is in the repo again as generated pipes
(`tools/gen_upscale_pipes.py`, the row above), checked on the host against a
numpy reference (`tools/upscale_ref.py --selftest`: 58.7 dB vs 55.8 dB for
bilinear). The runtime does not draw them: the barrier problem above is still
open and nothing of this has run on a console.

## Sample photos in the Settings previews

`projects/evoplayer/assets/icons/preview_up_*.png` and `preview_hdr_*.png` are
derived from NASA images (public domain; NASA does not endorse EVO Player):
the Lagoon Nebula (Hubble, `GSFC_20171208_Archive_e001955`) for the upscaling
comparison and an ISS photograph of sunglint over the ocean (`iss031e035310`)
for the SDR / HDR comparison. The softer upscaling versions and the SDR / HDR
looks are simulated from the one photo; they illustrate the effect, they are not
captures of EVO's output. `preview_controller.png` is original artwork rendered
from `tools/preview-art/controller.svg` (`tools/preview-art/render.sh`).

## If you commit something by accident

A `git rm` is not enough — the blob stays in history.

```bash
# Stop immediately; do not push.
git rm --cached path/to/file
# Then purge it from history (rewrites commits):
git filter-repo --path path/to/file --invert-paths
```

If it was already pushed to a shared remote, treat the material as disclosed:
rotate any keys and assume the file is public.
