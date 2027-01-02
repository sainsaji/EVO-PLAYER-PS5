# Video upscaler (#103)

**Status (2026-09-26): hardware-verified on a PS5 Pro, merged to main.**
- **Hardware:** Off, Sharp and AI Standard / Large / Maximum all render
  correctly. AI Large costs ~1.75 ms per frame (1080p → 4K). AI Maximum's GPU
  cost is not measured yet.
- **Default:** UPSCALING defaults to **Sharp** (#111), as #103 planned once
  it was verified. Only a fresh install or a settings file from before #103
  gets it: a saved choice (line 14) is kept, Off included.
- **Published:** lossless same-frame comparisons and the write-up are at
  https://github.com/sainsaji/ps5-upscalar-research.

A 720p or 1080p file on a 4K panel used to get one bilinear fetch inside the
YUV→RGB shader. **Settings → Video & Display → UPSCALING** now offers:

| Mode | What runs | Network |
|---|---|---|
| **Off** | the pre-#103 single pass, byte for byte | — |
| **Sharp** | FSR1 EASU (edge-adaptive upsample) → RCAS (sharpen) | — |
| **AI** | Anime4K `Upscale_CNN_x2` in fragment shaders + depth-to-space | **S** (4 convs), **M** (7 convs + 1x1) or **UL** (7 layers x 3 textures + RGB 1x1) - see AI NETWORK |

**AI NETWORK** (same screen) picks the network:

| Option | Network | Measured on the dev PS5 Pro (1080p → 4K, whole frame) |
|---|---|---|
| Auto | Large on a detected PS5 Pro, Standard otherwise | — |
| Standard | Anime4K S: 4 convs x 4 channels | ≤ ~1.1 ms |
| Large | Anime4K M: 7 convs x 4 channels + 1x1 | ~1.75 ms |
| Maximum (Pro) | Anime4K UL: 7 layers x 12 channels + an RGB 1x1 over layers 2-6 | ~2.5 ms from a 960x540 source (2026-11-28); 1080p not measured |
| Live action | FSRCNNX x2 8-0-4-1 (#123): 13 luma conv passes + a final pass, trained on live action | ~2.3 ms |

Auto never picks Live action; it is a manual choice. It has no smaller
network to step down to, so when it cannot run (scale under 1.2x, pipelines
missing) it gives way to Sharp. Each of its passes waits for the previous one
to finish (`evo_agc_writer_wait_label`: RELEASE_MEM writes a label, WAIT_REG_MEM
waits on it). The wait packet is checked once per session and the plain
barrier is used if it does not look right.

Same-frame comparison (2026-11-28, Avatar stills encoded at 720p and 1080p,
each mode scored against the real 4K frame): from 720p, Live action came
closest of all modes (+0.3 to 0.8 dB over Maximum, +1.5 to 2 dB over Off);
from 1080p it about ties Maximum. Sharp scored below Off every time.

Every upscaler mode is SDR-only: a 10-bit or HDR source plays with the
upscaler off ("Off (HDR source)"), 10-bit SDR included.

A redraw of the same source frame (the other scanout buffer, or every refresh
while a subtitle or the OSD is over the picture) reuses the network's output
and runs only the final pass, in every AI mode except Standard (it sometimes
draws a corrupted patch, issue #293, which a reuse would freeze on a paused
frame), Live action included:
0.5-0.75 ms average instead of 2.5 ms with Maximum, 85-95 % of draws reused
with subtitles on (`reused=` in the `agc upscale us=` line). See
`agc_upscale_run`.

**AI RESTORE** (same screen, off by default, settings line 49) runs Anime4K
`Restore_CNN_M` on the source before the AI network, as mpv's Anime4K
"Mode A" does: it removes blur, ringing and compression noise from anime. It
is Upscale M's shape at 1x (7 convs + a 1x1 conv split into accumulate
passes, through slots 1-4), and its last pass writes source + residual to
slot 5 (slot 13 for Maximum, which fills 1-12). The network and its final
pass then read that slot where they read L0. Measured on the dev PS5 Pro,
960x540 10-bit source: +~0.5 ms per full run (Maximum 2.5 -> ~3.0 ms). Over
the GPU budget it is the first thing dropped, before the network steps down.
On grain or noise that is not anime (a test pattern) it sharpens the noise
into worm-like texture: it is meant for anime. **AI NETWORK = MAXIMUM+
(ANIME)** (value 5) is Maximum with Restore forced on, whatever AI RESTORE
says; that row then shows ON and is greyed out. It is not folded into
Maximum because Restore hurts non-anime sources and clean Blu-rays.

The override exists because the Pro probe cannot identify every Pro (it fails
on the dev console, which *is* a Pro). Every choice works on any PS5; each
steps down one network (Maximum → Large → Standard) on its own if its
pipelines or scratch memory are missing, or if it goes over the GPU budget.

UL is 36 passes: 21 conv passes (3 per layer, each reading the whole previous
layer), 15 accumulate passes (the final 1x1 conv, per layer 2-6 and per output
colour), and a depth-to-space that adds an RGB residual instead of S/M's luma
one. Its pipe table rows are generated (`shaders/agc/upscale_wide_pipes.inc`).

The settings are lines 14 (UPSCALING) and 15 (AI NETWORK) of
`evo_player_settings.cfg`, each read only when the file has that many lines, so
older files keep Off / Auto.

## Where it lives

| Piece | File |
|---|---|
| Pass generator (FSR1 port, Anime4K hook translation) | `tools/gen_upscale_pipes.py` |
| Generated pipelines (58: EASU, RCAS, and the S, M and UL convolution and accumulate passes) | `projects/evoplayer/shaders/agc/upscale_*.pipe` + `_pipe.h` |
| Anime4K sources, unchanged, MIT | `third_party/anime4k/` |
| Upscale stage | `agc_upscale_*` in `media/src/evo_agc_runtime.c`, called from `evo_agc_blit_yuv` |
| API | `evo_agc_upscale_set_mode / _label / _take_downgrade` in `evo_agc_runtime.h` |
| PS5 Pro detection | `media/src/evo_hw.c` / `evo_hw.h` |
| Host maths reference | `tools/upscale_ref.py` |

Regenerate and rebuild the pipelines inside the amdllpc image:

```bash
docker compose -f docker-compose.yml -f docker-compose.amdllpc.yml run --rm ps5-dev \
    bash -lc 'python3 tools/gen_upscale_pipes.py && python3 tools/build_agc_pipes.py'
```

## How a frame flows

With the upscaler engaged, the YUV→RGB pass renders at **source** size into
scratch surface `L0`, instead of into the scanout. Then the chain runs:

```
Sharp   L0 --EASU--> E (visible image size, RGBA8) --RCAS--> scanout
AI  S   L0 --conv0--> F0 --conv1--> F1 --conv2--> F0 --conv3--> F1
        L0 + F1 --depth-to-space--> scanout
AI  M   for k in 0..6:  F[k%2] = conv_k(prev)
                        A[k%2] = A[(k-1)%2] + W_k * crelu(F[k%2])   (+ bias at k=0)
        L0 + A --depth-to-space--> scanout
```

- **The footprint is the Off quad's.** The final pass writes only the visible
  image rectangle, with Fit/Fill/Stretch folded into that rectangle and into
  the source UV sub-rect it shows. Letterbox bars and the player-mode "skip the
  clear" logic behave exactly as before.
- **M's last layer is split.** Anime4K M ends in a 1x1 conv over all seven
  feature maps. That conv is linear, so it runs as one accumulate pass per
  layer, and only two feature maps and two accumulators are ever alive.
  `upscale_ref.py --selftest` checks the split against the single conv.
- **Depth-to-space** adds the network's 2x luma residual to a bilinear upsample
  of `L0`. The residual itself is bilinearly resampled off the virtual 2x grid,
  so the output can be any size. mpv instead upsamples its 2x result with its
  own scaler.
- **Barriers.** Each pass is followed by `evo_agc_flush_color_target()`, which
  is RELEASE_MEM event 45 with GCR `0xC`: CB flush plus GLV/GL1 invalidate.
  That is the same barrier the RmlUi blur uses between its H and V passes.
  Ping-ponged feature maps depend on the GLV/GL1 half.

### Scratch surfaces

These are **dedicated** direct-memory blocks of 36 MB slots, allocated on the
first frame that actually needs them and released at shutdown after the GPU
drain: block 0 (180 MB, 5 slots) for every mode, block 1 (288 MB, 8 slots) only
for Maximum. If block 1 cannot be allocated, Maximum runs as Large.

| Slot | Sharp | AI S | AI M |
|---|---|---|---|
| 0 | L0 (RGBA8, source) | L0 | L0 |
| 1 | E (RGBA8, visible image) | F0 (RGBA16F) | F0 |
| 2 | — | F1 | F1 |
| 3, 4 | — | — | A0, A1 (RGBA16F) |

Maximum (UL) uses slot 0 for L0, slots 1-6 for two sets of three feature maps
and slots 7-12 (block 1) for two sets of three accumulators.

- **Why not the RmlUi layer pool (as the issue proposed).** RmlUi CPU-clears a
  layer on acquire. It could do that to a surface the GPU is still upscaling
  the previous frame from.
- **Surface layout (fixed after the first hardware run).** Every colour
  target `setup_color_target()` builds is **64KB_R_X tiled**
  (`CB_COLOR0_ATTRIB3` = `0x4dc6c000`, COLOR_SW_MODE 27). The first build sampled
  the scratch surfaces with a linear T#, and the picture came out as smeared
  horizontal blocks. They are now sampled with
  `evo_agc_build_tsharp_render_target()` (SW_MODE 27, exact target size), and
  slots are 36 MB because a tiled 4K RGBA8 surface is 30x17 64 KB blocks =
  33.4 MB. The RmlUi backdrop blur samples its layers with a *linear* T# too:
  the same latent bug.
- **The RGBA16F target.** It is `setup_color_target()`'s RGBA8 block with
  `CB_COLOR0_INFO` patched to FORMAT=`COLOR_16_16_16_16`, NUMBER_TYPE=FLOAT,
  ROUND_MODE=1 and no BLEND_CLAMP. It is sampled with IMG_FORMAT 71
  (`16_16_16_16_FLOAT`). **Neither has been on hardware.** If AI mode draws
  garbage while Sharp is right, look here first.

## 10-bit and HDR sources

**Written 2026-11-16 without a console: it builds, it has not been seen on a
PS5.** Until it has, treat a wrong picture on a 10-bit file as this change.

v1 bypassed every 10-bit or HDR source, which is most anime (HEVC Main 10) and
every HDR film. Nothing in the chain was SDR-only except the two RGBA8
surfaces between passes:

- **L0** (the YUV pass's RGB at source size) is RGBA16F for these sources. The
  video pipes are declared RGBA8, but every pipe exports FP16_ABGR
  (`SPI_SHADER_COL_FORMAT` = 4 in each `*_pipe.h`), so the shader already
  hands over more than 10 bits; the target format decides what is kept.
- **E** (Sharp's EASU output, at the output size) is RGBA16F too. At 4K that is
  66.8 MB tiled, more than one 36 MB slot, so it takes slots 1 and 2. Both are
  free in Sharp: they are the AI feature maps.
- The feature maps and accumulators were RGBA16F already.

The networks and FSR1 run on what the YUV pass wrote. With HDR OUTPUT on that
is BT.2020 PQ code values, not gamma SDR; mpv runs the same hooks on the
encoded signal for HDR, and the final passes clamp to 0..1, which is the full
PQ range. With HDR OUTPUT off it is the tone-mapped SDR picture. Dolby Vision
goes through the same pass and is not special-cased.

Motion smoothing still bypasses 10-bit: its own passes are 8-bit.
## Automatic upscaling

Upscaling **Auto** selects AI at playback open for recognized anime and Sharp
otherwise. The detector checks anime catalogue identifiers, anime directories
and familiar fansub naming patterns. An unrecognized title can still be played
with AI by selecting it explicitly. The **AI Network** setting still chooses
the network whenever AI runs.

## Scope guards and fallbacks

Each of these is logged once per change of source or plan, never per frame:

| Condition | Result | Log |
|---|---|---|
| 10-bit / HDR / HLG source | runs, with L0 (and Sharp's E) as RGBA16F - see "10-bit and HDR sources" | `ten_bit=1` in the plan line |
| 10-bit source whose L0 does not fit a slot at 8 bytes a pixel (above about 4.7 MP), or Sharp whose RGBA16F output does not fit two slots | bypass | `reason=size` |
| image on panel ≤ 1.05x the source (4K source, 1080p panel) | bypass | `reason=source >= output` |
| AI with < 1.2x scale (Anime4K's own threshold) or a feature map > 36 MB (tiled) | Sharp | `mode=Sharp` |
| a pipeline failed to compile | next mode down | `agc pipe ... unavailable` at boot |
| scratch allocation refused | bypass for the session | `scratch alloc ... FAILED` |
| GPU over budget | step AI Maximum → Large → Standard → Sharp → Off for the session, toast once | `agc upscale: over budget` |

- **The GPU budget.** `frame_end` already blocks on each frame's fence right
  after submit. For upscaled frames, that submit→retire time is logged every
  120 frames as `agc upscale us=<avg> n=120 mode=...`. It is whole-frame GPU
  time, polled every 100 us on upscaled frames (1 ms on others), not a
  per-pass timestamp.
- **The cap.** Two consecutive windows over 12 ms (about 4 s at 60 fps) step
  the mode down one level. Choosing a mode again in Settings clears the cap.
- **Per-pass timing.** Precise per-pass timings need a RELEASE_MEM timestamp
  write. The `sceAgcCbReleaseMem` data-select encoding for that is unverified,
  and guessing wrong could wedge the GPU, so it was left out.

The active upscaler, including the bypass reason, shows in:
- Media Info → Engine card → **UPSCALER**
- the stats overlay's RENDER line

## PS5 Pro detection

`evo_hw_probe()` runs in `Application::initialize()`, before the unjail. It
asks two libkernel queries through `sceKernelDlsym`:
- `sceKernelHasTrinityMode` (`yu17wG8L5FI`)
- `sceKernelIsAuthenticTrinity` (`X0HkB92+NRE`)

It logs:

```
hw: ps5 pro=<0|1|?> trinity_mode=<0|1|?> authentic=<0|1|?> pro_pool=<0|1|?> (direct N MB)
```

**On the dev PS5 Pro (FW 12.70) this always reports `?`, and there is no
known way from an app module to do better.** What was tried (2026-09-26/27,
details in [psml-research.md](psml-research.md#experiment-log)):

- **`sceKernelDlsym` resolves nothing from the app module.** Even
  `sceKernelUsleep` returns `0x80020003`, so every dlsym miss is meaningless.
- **Direct import is fatal.** Importing `sceKernelIsTrinityMode` (the query
  Sony's PSSR library uses) through a `libkernel.sprx` link stub makes the
  loader reject EVO at launch, before any log is written. Don't retry it.
- **Pro-mode `param.json` flags change nothing observable.** Declaring Pro
  mode (`attribute3 |= 0x400000` plus a `psml` block, as Pro-enhanced games
  have) still launches, but EVO has no way to observe whether it took effect.
  The build flag was removed with the experiment. (Bit 22 alone is different:
  it gives a Pro +1.19 GiB of direct memory, and every build sets it, see
  [memory-budget.md](memory-budget.md).)

**What works instead: the memory pool.** Every package asks for the Pro memory
mode (bit 22) and only a Pro grants it: the direct pool is 12928 MB on a Pro
against 11712 MB without it. So `evo_hw_probe()` reads
`sceKernelGetDirectMemorySize()`, and a pool above 12288 MB means a PS5 Pro.
That is the `pro_pool=` part of the boot line.

- **Auto** picks Large on a Pro, Standard on a base PS5. It does not pick
  Maximum; **AI NETWORK** overrides it.
- The CONSOLE row says **PS5 PRO** or **PS5**. NOT DETECTED only when the
  pool cannot be read.
- A `--no-pro-memory` build on a Pro reads as a base PS5.

The model shows in Settings → System & Diagnostics → **CONSOLE**, the Media
Info renderer line and the stats overlay.

## PSML (Sony's upscaler)

Researched in [psml-research.md](psml-research.md). EVO does **not** use PSML;
its AI mode is Anime4K in EVO's own shaders. In short:
- **`scePsmlBcSisr*` (single-image SR).** Only in `/system/priv/lib` (not
  importable), built on the system shell's AGC.
- **`scePsmlMfsr*` (PSSR).** Importable, but temporal: it needs game motion
  vectors.
- **Both are gated on Trinity mode**, which EVO can neither detect nor, as
  far as it can observe, enable (above).

## Hardware checklist

1. **Build and deploy.** `package-app.sh --ffpfsc --usb-remote`, then
   `deploy-app.sh --ffpfsc`.
2. **Boot log.** `evo.log` must show:
   - an `agc pipe upscale_* ...` line for every upscale pipe, none
     `unavailable`
   - the `hw:` lines (see [PS5 Pro detection](#ps5-pro-detection))
3. **Play and compare.** `evo-remote.sh play Demos/bbb_1080p_h264.mp4` on a
   4K panel, then a 720p clip. With the video playing, run
   `./tools/evo-remote.sh upcompare`. EVO pauses and redraws the **same** frame
   with the upscaler Off, Sharp, AI Standard, Large, Maximum, Live action and
   the automatic choice, with no OSD. The scanouts land in
   `output/upcompare/{off,sharp,ai,ai_large,ai_max,ai_live,ai_best}.bmp`. From Git Bash, pass
   console paths as `//mnt/usb0/...`, or MSYS rewrites them. On the host,
   `python tools/upcompare_run.py --montage [--crop x,y,w,h]` writes a
   side-by-side 1:1 crop (`compare.png`) and difference stats against Off.
4. **Check the log.** For each mode, look for:
   - `agc upscale: mode=... net=... rect=...`
   - `agc upscale: 180 MB scratch`
   - `agc upscale us=`
   - in `agc health`: `timeouts=0`, `ring_fail=0`, `tex_fail=0`
   - `map_fail=0`
5. **Diff against the host reference.** Convert the paused frame to RGB at
   source size, run `python tools/upscale_ref.py frame.png --size <image WxH>`,
   and `shot.py diff` each console shot against the matching PNG.
6. **Off regression.** Off must be pixel-identical to a pre-#103 build
   (`shot.py diff` shows zero delta).
7. **Bypass check.** Play a 4K source and confirm `bypass ... reason=` in the
   log.
7b. **10-bit and HDR (not yet run on a console).** A 1080p 10-bit SDR file, an
   HDR10 file with HDR OUTPUT on and the same with it off, each in Sharp and
   AI: no banding added against Off, no colour shift, no black blocks, and the
   GPU time still under budget.
8. **On a PS5 Pro.** Repeat with `hw: ps5 pro=1` and `net=anime4k-M` expected.
9. **Quit.** Use QUIT EVO.
