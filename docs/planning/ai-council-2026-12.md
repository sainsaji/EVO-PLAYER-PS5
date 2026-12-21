# AI council, December 2026: approved improvements

Four AIs (Claude Opus 5.5 as orchestrator, Codex GPT 6.3 astra medium,
Antigravity Gemini Helium xhigh, OpenCode DeepSeek V4.1 Flash max) each proposed
two improvements, then each reviewed the other six against the code. Only
proposals approved by all four are below. No PS5 was used: every console step
listed here is still to do.

The raw proposals and reviews were kept locally only and are not in the repo.

## Status (2026-12-21)

All PRs are drafts on `main` at 3d7804bf (v0.14.5), built and host-tested;
none has been checked on a console yet. All eight applied together build and
pass the host suite (313/313).

| Item | PR | Written by |
|---|---|---|
| A. Audio threads park during seek | #366 | Antigravity |
| B1. No 2048-cue cap | #367 | Codex |
| B2. Overlapping / unsorted cue lookup (on #367) | #368 | Codex |
| B3. UTF-8-safe limits (on #368) | #369 | OpenCode |
| C1. Complete upscaler reuse key | #370 | Antigravity |
| C2. Cached planar UV + SSE2 pack | #371 | Codex |
| C3. Reuse check before staging | not started: measure C1 and C2 on the console first | |
| D. Circle hides the skip button and OSD | #372 | Claude |
| E. Long caption lines wrap | #373 | Claude |

Merge order: #367, then #368, then #369. Merging #366, #370 and #371 next to
each other gives one-line conflicts (a test registration in
`tests/test_runner.c`, an `#include` in `evo_agc_runtime.c`): keep both sides.

## Continuing this work

Everything needed to pick this up in a new session.

### Where things are

- PRs are on the original repo `sainsaji/EVO-PLAYER-PS5`, opened from branches
  on the fork `Andrea17982/EVO-PLAYER-PS5` (push to `upstream` is disabled).
  Never open them on the fork. Base new work on `upstream/main`
  (`git fetch upstream`), which the fork's `main` lags behind.
- Branches (on `origin`, same names): `fix/seek-audio-park` (#366),
  `fix/srt-no-cue-cap` (#367), `fix/srt-overlap-lookup` (#368),
  `fix/srt-utf8-limits` (#369), `fix/upscaler-reuse-key` (#370),
  `perf/planar-uv-stage-cache` (#371), `fix/skip-circle-dismiss` (#372),
  `fix/subtitle-line-wrap` (#373), `docs/ai-council-plan` (#374, this doc).
- Local git worktrees, one per branch, in `M:\Personal Projects\evo-wt\`
  (`A`, `B1`, `B2`, `B3`, `C1`, `C2`, `E`, `docs`). A branch checked out in a
  worktree cannot be checked out in the main checkout too. Builds only work in
  the main checkout (worktrees lack the FFmpeg sources). To build a branch there:
  `git switch --detach <branch>` in the main checkout, then the usual
  `scripts/build-evoplayer.sh` / `tests/run_tests.sh`. Remove a worktree when
  its PR is merged: `git worktree remove "M:/Personal Projects/evo-wt/<name>"`.
- The earlier video/audio PRs (black-frame fix, PCM dither, rate match, chroma
  siting, video dither, debanding) are upstream as #328-#333 (not drafts), opened from
  fork branches. Their duplicates on the fork were closed.
- The fork is required: without push rights on sainsaji, every PR head branch
  lives on it. Do not delete it while any of these PRs is open.

### Next steps, in order

1. **Console check of each PR** (needs the PS5, see
   [hardware-cycle](../console/hardware-cycle.md)): build the branch with
   `package-app.sh --ffpfsc --usb-remote`, deploy, launch, and run the
   "No console available. To check:" list in the PR body. If it passes, tick it
   in the PR, drop "[untested on PS5]" from the title and mark it ready. If it
   fails, fix on the same branch, rebuild, re-run host tests, push.
   Suggested order: #372 and #373 (quick, visible), #366, #367–#369, #370,
   #371.
2. **After each merge upstream:** rebase the remaining branches on
   `upstream/main` and `git push --force-with-lease`; for the stacked series,
   rebase #368 onto the merged #367, then #369 onto #368.
3. **C3** (reuse check before plane staging, section C): start only after #370
   and #371 are measured on the console (`pace:` blit ms, `agc upscale us=`,
   `reused=`).
4. **Follow-ups found while implementing:**
   - Embedded SubRip packets are still cut at 767 raw bytes before cleaning
     (`prospero_sub_slot_decode_locked`), so a long embedded cue can still end
     in half a UTF-8 character. Use #369's `subtitle_utf8_char_length` there.
   - The chroma-siting change (#331) has a setter that #370 does not see
     on `main`; when both land, add chroma siting to `evo_agc_up_net_key_t`
     and clear `up.net_valid` in its setter.
   - #366's stress test was not run under TSan: TSan needs
     `vm.mmap_rnd_bits` at 28 or lower (see `tools/dualsub_host.sh`). Run it on
     a Linux host once.

### Repo hooks met on the way

- Commits are blocked until a build and tests have passed. The hook does not
  see container builds, so after a real pass add `# verified` to the commit
  command (as `CLAUDE.md` allows).
- Heredocs with backslash escapes are blocked: write scripts with the Write
  tool and run them with `python3 -X utf8`.
- A full `git diff` is blocked: use `--stat` or write the patch to a file.

### How the council and the workers were run

Each AI was called headless from Git Bash, with one prompt file per round:

- Codex: `codex exec -m gpt-6.3-astra -c model_reasoning_effort=medium -s workspace-write --skip-git-repo-check -C <dir> "<prompt>"`
- Antigravity: `agy -p "<prompt>" --model gemini-helium-xhigh --dangerously-skip-permissions --output-format json --add-dir <dir> --print-timeout 2900s`
- OpenCode: `opencode run -m "opencode-go/deepseek-v4.1-flash#max" "<prompt>"` (run from `<dir>`)

Wrap each call in `timeout` and run them in the background. Round 1: each wrote
two proposals to a Markdown file. Round 2: each reviewed the others' proposals
against the code (APPROVE/REJECT with evidence). Unanimous ones were kept.
Implementation: each worker got one worktree on its own branch, the rules
(no git, no build, no console, no subagents, no new libc imports, write host
tests, write a report) and one item from this doc. Claude reviewed each diff,
built and tested it in the main checkout, committed and opened the PR. The
prompt files and scripts live in `scratch/collab/` (git-ignored, local only).

## Outcome

Approved by all four:

1. **A. Audio threads park during seek, race-free PCM queue** (AGY-2, with the
   useful parts of CLA-2)
2. **B. External subtitles: no 2048-cue cap, overlap/unsorted lookup, UTF-8-safe
   limits** (OCD-2, CDX-1, CDX-2 as one series)
3. **C. Upscaler and staging: correct reuse key, cached planar UV, reuse before
   staging** (AGY-1)

Added afterwards by the owner (bugs seen on the console):

4. **D. Circle hides the skip-intro button and the OSD**
5. **E. Long subtitle lines wrap instead of running off both screen edges**

Not approved (see the end): CLA-1 float audio chain, CLA-2 as a separate flush
design, OCD-1 stop redrawing a paused video.

Suggested order: A first (crash risk), then B (pure C, host-testable), D and E
(small UI fixes), then C (GPU path, needs the most console time).

---

## A. Park audio threads during seek; race-free PCM queue

Origin: AGY-2 (Antigravity). CLA-2 (Claude) found the same race independently;
its design was rejected by Codex in favour of AGY-2's single protocol, but its
telemetry and single-reset-helper parts are kept here as reviewers suggested.

### Problem

- The PCM block queue between the audio decode thread and the audio output
  thread is three plain `volatile int`s (`media/src/evo_audio_out.c:84-86`,
  `media/include/evo_audio_out.h:73-75`). The producer does
  `audio_queue_count++` (`evo_audio_out.c:170`), the consumer
  `audio_queue_count--` (`:326`): a non-atomic read-modify-write from two
  threads, so updates can be lost and the count drifts from the real fill.
- An in-place seek (`prospero_process_seek_request`, `media/src/evo_demux.c`)
  parks only the video decoder (`:223-236`), then zeroes the queue indices and
  `audio_accum_pos` (`:272-275`), flushes the controller speaker, the native
  audio decoder, `avcodec_flush_buffers(audio_ctx)` and calls
  `prospero_audio_resampler_reset()` (`evo_demux.c:279,360-374`). The audio
  decode thread may be inside `swr_convert` (`evo_audio_out.c:413`) while
  `swr_close`/`swr_free` runs (`evo_audio_resample.c:79-87`):
  **use-after-free risk**. A committed scrub clears `player_paused` before the
  demux thread runs, so the pause gate does not protect it.
- The output thread can be mid-block during the reset and decrement the count to
  -1; then `audio_queue_count > 0` (`evo_audio_out.c:306`) stays false and audio
  is silent until enough blocks are pushed. After 100 ms of a full queue the
  producer drops a block silently (`evo_audio_out.c:131-137`).
- The same zeroing is repeated in `core/src/services/PlaybackController.cpp:687-690`
  and `:1607-1610` (those run after joins / before start, so they are safe, but
  should use the same helper).

### Design

1. Park flags, mirroring `video_decode_hold` / `video_decode_parked`:
   `audio_decode_hold`, `audio_decode_parked`, `audio_output_parked`, exported
   from `evo_audio_out.h`. Access them with `__atomic_store_n` /
   `__atomic_load_n` (release/acquire), not plain volatile.
2. Both audio threads check the hold at loop top and inside every wait loop:
   queue-full wait (`evo_audio_out.c:131`, `:449-463`, `:495`), the passthrough
   grain wait (`:568-585`), and the `avcodec_receive_frame` drain loop. Set
   "parked" on every branch, including the pause / prebuffer / screen gates.
   Release old packets and frames before acknowledging.
3. In `prospero_process_seek_request()`: set the hold, wait bounded (about
   2000 ms for decode, 250 ms for output) **only for threads that are running**
   (as `if (video_thread_running)` does at `evo_demux.c:225`), then do the
   destructive resets. On timeout: log `SEEK_AUDIO_PARK`, skip the resets that
   touch the resource the un-parked thread may still use, fail the seek through
   the existing clock recovery (`evo_demux.c:443-455`), never continue at the
   new position with stale audio. Clear the hold on every exit path, including
   `av_seek_frame` failure, next to `video_decode_hold = 0`.
4. Queue counter: route every access through small C-linkage helpers using
   `__atomic_fetch_add` / `__atomic_fetch_sub` / `__atomic_load_n`. One
   `evo_audio_queue_reset()` helper replaces the five zeroing sites. Readers
   outside the audio threads (`evo_demux.c:550,724`, `evo_playback.c:710,829`,
   `core/src/screens/PlayerScreen.cpp:1432`) use a read-only accessor.
5. Optional, from CLA-2: count blocks dropped by the 100 ms fallback and show the
   number in the `pace:` / `evo_status` line. Useful evidence for #178.
6. Never hold a mutex across `sceAudioOutOutput()`. Protect both passthrough
   resets (`evo_pt_reset`) the same way.

Use Clang `__atomic_*` builtins (no `<stdatomic.h>`, no new libc imports).
Orthogonal to #163 (A/V sync) and #350 (passthrough stop freeze); does not
change clock math or the AUDIO_BLOCK_SAMPLES grain.

### Verification

- Host: TSan stress test with a producer, a consumer and a seeker thread doing
  random seeks and resampler resets: count never negative or over capacity, no
  block delivered twice, timeout path skips resets and always releases the hold.
  Cases: full queue, no audio stream, blocked "port" (consumer that never
  returns within the timeout).
- Console (`--usb-remote` build): 30 rapid scrub seeks each on native AAC
  (`g_adec`), FFmpeg E-AC-3, an 8-channel file, and passthrough on; no crash,
  audio back after every seek, `SEEK_AUDIO_PARK` only on real timeouts, dropped
  block count 0 in normal play.

### Size and split

Effort S/M. One PR. agy: no for the seek protocol (thread ordering needs careful
review); yes for the host TSan stress test from a worked description.

---

## B. External subtitles: compact storage, correct lookup, UTF-8-safe limits

Origin: OCD-2 (OpenCode), CDX-1 and CDX-2 (Codex). All three touch the same SRT
module in `media/src/evo_subtitle.c`; land them as one series in this order.

### B1. Remove the 2048-cue cap (OCD-2)

Problem: `#define PROSPERO_SUBTITLE_MAX_CUES 2048` (`evo_subtitle.c:1621`), a
static array of 528-byte cues (`:1625-1627`, about 1.08 MB BSS), and the loader
loop stops at the cap and still returns success (`:2192-2196`). Long or SDH
subtitles lose every cue after the 2048th. Input is already capped at 8 MB
(`:2088,2111`).

Design:
- Cue records `{double start, end; uint32_t text_off, text_len;}` plus one text
  arena holding the cleaned UTF-8. Size the arena once from the decoded text
  length (cleaned text can only shrink), so the parser never reallocs.
- Keep a generous sanity cap (about 32,768 cues) so a pathological 8 MB file
  cannot blow up memory or the auto-sync scratch arrays (`:3519-3532`).
- Parse into a private snapshot, publish only on success; on failure keep (or
  cleanly clear) the old one, no leaks. Today the loader zeroes
  `prospero_subtitle_count` before parsing finishes (`:2189`); stop doing that.
- Readers run on the render thread and the audio / controller-speaker path
  (`PlayerScreen.cpp:939,1505`, `evo_controller_speaker.c:166`). Retire raw cue
  pointers: a copying accessor that holds a short lock while it copies text into
  the caller's buffer. Never free a swapped-out snapshot while a reader can hold
  it; never do long scans under the lock the audio reader takes.
- Migrate every user of `prospero_subtitle_active_cue()` and
  `prospero_subtitle_count`: `evo_subtitle.c:2985,3077-3127,3305-3366`,
  `core/src/screens/SubtitlePickerScreen.cpp:725`, and tests
  (`tests/test_cov_subtitle.c:312-386`, the `== 2048` assertion at `:334`).
- Leave embedded subtitle rings and PGS untouched. `malloc`/`realloc` are
  already used in this file (`:2100,2117`), so no new imports.

### B2. Correct lookup for overlapping and unsorted cues (CDX-1)

Problem: `prospero_subtitle_active_cue()` (`evo_subtitle.c:2426-2457`) is a
plain binary search that assumes cues are sorted and do not overlap. Nothing in
the file sorts them. With cues 0-10 s, 2-3 s, 12-14 s, a lookup at 5 s returns
nothing; an out-of-order SRT also breaks. Secondary subtitles use the same
lookup.

Design:
- At the end of a successful load, build an index of cue ids sorted by start
  (ties by file order) and a prefix-max array of end times, stored in the B1
  snapshot (sized to the live count, not fixed BSS).
- Lookup: binary search for the first prefix-max >= position; return that cue if
  its start has passed, else none. This gives the earliest active cue in
  O(log n). Keep the single-cue API and inclusive endpoints. If the product
  prefers the latest-started cue, document it (it needs a different query).
- Sort with a small in-file merge or heap sort unless `qsort` is confirmed
  already linked in the app module.

### B3. UTF-8-safe byte limits (CDX-2)

Problem: `subtitle_text_gets()` (`evo_subtitle.c:2149-2167`) cuts a line at the
buffer size and hands the rest back as a new line; the cleaner
(`:1792-1799,1956-1975`) and `prospero_subtitle_append_text()`
(`:1978-2012`) copy byte by byte, so a multi-byte character can be split at the
limit and a dangling `\n` can be appended.

Design:
- One bounded UTF-8 prefix helper.
- `subtitle_text_gets()`: consume through the newline (or NUL) and return the
  longest complete-character prefix that fits; always make progress on
  malformed bytes; do not split a trailing `\r`.
- Cleaner: copy a multi-byte sequence only if all its bytes and the terminator
  fit, otherwise **stop** (not continue, so no later ASCII is spliced in).
- `append_text`: add `\n` only if at least one complete character fits after
  it. Still needed after B1 for the 1024-byte line buffer and the 768-byte
  embedded text buffer (`PROSPERO_EMBEDDED_SUBTITLE_TEXT_SIZE`).

### Verification (whole series)

- Host, in `tests/test_cov_subtitle.c` under ASan/UBSan: a generated 3000+ cue
  SRT (late cue time and text correct); load / clear / reload with fewer cues;
  allocation failure; concurrent clear and reload against a reader thread;
  peak memory near the 8 MB limit; nested, equal-start, adjacent, out-of-order
  and gap cases against a linear "earliest active" reference; 2/3/4-byte
  characters straddling the 511 and 1023 limits, multiline joins, malformed
  tails, a long CRLF line followed by the next cue with unchanged timing.
  `tools/dualsub_host.sh` and the auto-sync tests stay green.
- Console: a 3-hour film with a >2048-cue sidecar, seek to the last 10 minutes,
  captions appear; the overlap fixture as primary and secondary, seek both ways;
  near-limit accented sidecars; stop/switch cleanly; compare `mem budget`.

### Size and split

Effort M overall: three PRs (B1, B2, B3). agy: yes for the host tests and for B3
(mechanical, well specified); Claude reviews B1's locking and snapshot lifetime.

---

## C. Upscaler and staging: correct reuse key, cached planar UV, reuse before staging

Origin: AGY-1 (Antigravity). GPU path with a corruption history (#293), so it is
split and measured step by step.

### Problem

- Redraws of the same frame (sources slower than the panel, subtitle / OSD /
  pause redraws, `core/src/Application.cpp:2183,2217`) run the whole
  `evo_agc_blit_yuv()` path (`media/src/evo_agc_runtime.c:4781-5181`) again.
- `stage_plane()` (`:3143-3202`) memoizes Y / NV12-UV for under 2 frames;
  `stage_planar_uv()` (`:3213-3281`, used for 10-bit planar AV1 / HEVC-SW and
  8-bit planar HDR) does not: every redraw takes up to 8.3 MB from the transient
  ring and re-packs U+V with scalar loads into `_mm_set_epi32`.
- `agc_upscale_run()` (`:4054-4184`) skips the network passes on reuse, but only
  after the YUV->RGB pass has redrawn `UP_SLOT_L0`, which the later passes never
  overwrite.
- The reuse key (`:4066-4083`) lacks the pipeline id, HDR output state, transfer,
  chroma siting and Dolby Vision parameters, and folds `uv[4]` into a float sum
  that can collide. `net_valid` is cleared only at `:3562` and `:4083`; the HDR
  output, player-mode and chroma-siting setters never clear it. Toggling HDR
  output while paused can therefore show a stale upscaled frame.

### Design, in three PRs

1. **C1, correctness first.** Replace `int key[14]` with a typed key: exact
   `uv[4]` bytes, `pipe_id`, `is_hdr`, `color_trc`, chroma siting,
   deep-black / peak / map / restore, and either the DoVi params or "never
   reuse while `dovi != NULL`". Add a source frame identity (or invalidate on
   stream change, seek and discontinuity). Clear `net_valid` in
   `evo_agc_runtime_set_hdr_output()` (`:2912-2967`), `set_player_mode()`
   (`:2553`), `set_chroma_siting()` (`:4768`), and before every `UP_SLOT_L0`
   write, including the interpolation writes (`:4690-4695`, `:4720-4725`).
   Publish `net_valid` only on success. Keep AI Standard (net 0) excluded
   (#293).
2. **C2, planar UV cache + SSE2 pack.** Add a planar flag and `src2` /
   `src2_pitch` to `stage_cache[1]`; compare both pointers, pitches, `cw2/ch2`,
   `ten_bit`, `pts_us` and the `< 2u` frame window
   (`EVO_AGC_FRAME_SLOTS = 3`). Pack 10-bit UV with `_mm_loadu_si128` +
   `_mm_unpacklo/hi_epi16`; aligned `_mm_stream_si128` + `_mm_sfence` only when
   non-temporal stores are on, otherwise normal stores +
   `evo_agc_runtime_cache_flush`; keep the scalar tail and the
   `/mnt/usb0/evo_agc_no_nt` opt-out. SSE2 only.
3. **C3, reuse before staging.** Factor the inline reuse test into one helper
   used by both the blit and `agc_upscale_run`. Call it once, after
   `agc_upscale_plan` / effective pipeline selection (`:4813-4894`) and before
   plane staging, only when interpolation is off. On a hit: run
   `agc_upscale_run(&up_plan, pts_us)`, `note_draw()`, `note_video_pts(pts_us)`
   and return. Measure C2 and C3 separately.

### Verification

- Host: SSE2 vs scalar UV packer (odd widths, unaligned pointers, NT on/off);
  key / reuse predicate tests: same-PTS replacement, failed draw, HDR toggle,
  chroma siting change, DoVi frame, seek.
- Console: 4K 10-bit AV1 with upscaler Off; 720p / 1080p with AI Large and Live
  action plus subtitles; read `pace:` blit ms, `agc upscale us=`, `reused=`;
  `shot.sh grab` across HDR toggles, pause, seeks, mode changes; no stale or
  corrupted frame.

### Size and split

Effort M overall, three PRs. agy: yes for the C2 SSE2 packer and its host test;
no for C1 / C3 (GPU state and invalidation are Claude's review).

---

## D. Circle hides the skip-intro button and the OSD

Origin: owner report. While the "[triangle] Skip intro / Skip credits" button is
up (Settings skip mode Ask, `kSkipShowMs` 8 s), the OSD is usually up too (the
episode just started, or a key was pressed), so the timeline, title and hints
cover the picture. There is no way to clear the screen and keep watching:
Circle always opens the stop confirmation
(`core/src/screens/PlayerScreen.cpp`, `handleInput`, `pressed & Circle` ->
`ScreenId::ExitConfirm`).

Design:
- In the player's Circle handler, when the skip button is shown
  (`g_skip.shown >= 0`): mark that segment as handled (it will not come back),
  drop the button, and hide the OSD by expiring the 3.5 s controls timer
  (`m_controlsLastUsedMs`), so `wantsControls` turns false and the OSD fades.
  Log `skip: Circle dismissed`. Consume the press: no stop prompt.
- The 8 s "press Triangle to go back" window after an automatic skip shows only
  a toast, no button, so Circle keeps its stop meaning there.
- With no skip button up, Circle keeps its current meaning (stop prompt).
  A paused or buffering player still forces the OSD, as today.
- Update the hint text if the OSD lists Circle's action.

Verification: host test of the input decision if the logic is factored into a
small helper; console: an episode with intro markers (Jellyfin) and a file with
"Opening" chapters, press Circle while the button is up (OSD and button go,
playback continues, no stop prompt), press Circle again (stop prompt).

Size: S. agy: no (small, Claude does it directly).

## E. Long subtitle lines wrap instead of running off the screen

Origin: owner report. The kit OSD splits caption text only on the file's own
line breaks (`split_lines`, `ui_kit/src/evo_hui_osd.cpp:57,188-189`) and draws
each line centred on x = 960 (`draw_captions`, `:476-556`). A line wider than
the screen is cut on both sides, so the first and last words cannot be read.
The OSD also uses this for the secondary subtitle.

Design:
- In `draw_captions`, before `block(...)`, word-wrap each line with the real
  font and size to a max width (1920 minus safe margins, about 1680 px), as
  `evo_hui_modals.cpp:240` already does for its preview. Break at spaces; a
  single word wider than the line is broken at a UTF-8 character boundary.
- Prefer balanced lines (two lines of similar width rather than one full line
  plus one word), which is the subtitle norm.
- Apply to primary and secondary captions, all four sizes and all background
  modes. Bitmap (PGS) subtitles are untouched.
- `can_draw` keeps checking glyph coverage on the original lines.

Verification: host render with `tools/hui_preview.sh` of an OSD fixture with a
long line at sizes 40/50/60/72 (no text past the edges, box background wraps
with the text); console: a sidecar with a 200-character line, both subtitle
positions, OSD up and down.

Size: S. agy: yes in principle (worked example in `evo_hui_modals.cpp`), but
small enough to do directly.

---

## Not approved

- **CLA-1, float PCM chain with one final dither and soft limiter** (rejected by
  Codex). Real issues (boost and speaker trims hard-clip on already-dithered
  S16, `media/src/evo_audio_gain.c:11-25`), but moving the phone-mode ducking
  into the decode-side float stage would also duck the controller-speaker
  feed, which reads the same buffer before ducking
  (`evo_audio_out.c:306-320`). Could come back under #210 as a narrower
  change: keep the int16 queue, do trims + boost + a limiter in float, bypass
  for plain S16, keep `rematrix_maxval=1.0`.
- **CLA-2, SPSC ring with flush by generation** (rejected by Codex). Same bug as
  A; a second flush mechanism next to AGY-2's park protocol adds risk. Its
  telemetry and single reset helper live on in A.
- **OCD-1, stop redrawing a paused video** (rejected by Codex and Antigravity;
  Claude withdrew its approval after checking). The premise fails: while paused
  the OSD is held visible (`core/src/screens/PlayerScreen.cpp:1287-1326`), so
  `overlay_active` is always true, and paused renders mark the buffer
  `ui_dirty` (`Application.cpp:2342-2344`), which makes it stale again. Saving
  GPU work in pause would need composed-frame caching with UI dirty tracking,
  a different design.
