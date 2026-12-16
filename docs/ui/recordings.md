# Browse → Recordings

The last source in Browse's sidebar lists the **PS5's own video captures**
(Create button → Start New Recording, "Save recent gameplay"), from every game
and app, newest first, and plays them in EVO's player. EVO does not record
anything itself; its screen recorder lives on the `screen-recorder` branch.

## Where the console keeps them

```
/user/av_contents/video/<capturing app>/<title id>/<folder>/<YYYYMMDD_HHMMSS_n>.webm   (or .mp4)
                                                         .../<same name>.meta          JSON
```

- `<capturing app>` is the system app that made the clip (`NPXS40087`, ShellUI).
- The game's name comes from `/user/appmeta/<title id>/param.json`
  (`localizedParameters` → `en-US` / `en-GB` / default language → `titleName`);
  the title id is shown when there is none.
- The length comes from the `.meta`: `segmentInfo.mediaTime` = `[[start_ms, end_ms], ...]`.
- Resolution and HDR come from the WebM track header (first 16 KB): EBML
  `PixelHeight` (`0xBA`) and `TransferCharacteristics` (`0x55BA`, 16 = PQ).
  Not read for `.mp4`.
- The console's default format is VP9 (Profile 2, 10-bit PQ when the game runs
  in HDR) with Opus audio in WebM, 1080p or 2160p at 60 fps as set in
  Settings → Captures and Broadcasts. EVO plays VP9 Profile 2 on the hardware
  decoder and Opus through FFmpeg ([codec-support.md](../hardware/codec-support.md)).

## How EVO gets in

EVO's sandbox has `/data` and `/mnt` (ShadowMount maps them) but no `/user`.
When no jailbreak daemon gives EVO root at start (the boot request is taken
but `uid` stays 1, or nobody takes it), `src/evo_jailbreak.c` sends EVO's own
one-shot helper `helpers/evo_elevate.c` (built by `tools/gen_elevate_helper.sh`)
to the ELF loader on 9021:

- Request: EVO's pid in `/data/evoplayer/evo_elevate_req`, plus the marker
  `/download0/evo_elevate_<pid>` in its own sandbox.
- The helper checks the pid is a running PPSA99039, gives it uid/gid 0 and all
  caps (the root folder stays: EVO reads `/app0` everywhere), finds the
  sandbox (`/mnt/sandbox/PPSA99039_NNN`) by the marker and mounts
  `/user/av_contents/video` and `/user/appmeta` read-only at the same paths
  inside it. Result in `/data/evoplayer/evo_elevate_done`, log in
  `/data/evoplayer/evo_elevate.log`.
- It then waits until EVO's process ends and unmounts both, so nothing is left
  in the sandbox the system removes. EVO's log:
  `jailbreak: self-elevation sent=yes uid=0 /user/av_contents/video=visible ...`.

## Rules

- Needs the lifted sandbox (as USB and Internal): without it the source shows
  "ELEVATED PRIVILEGES NEEDED". Needs the ELF loader on 9021 for the helper.
- **No file menu** (copy / move / delete): the console's Media Gallery keeps its
  own database of these files; changing them behind its back leaves it pointing
  at files that are gone. Delete clips in the Media Gallery.
- The list is rebuilt each time the source is opened, so a clip saved meanwhile
  shows up.

Code: `BrowserScreen::addRecordingItems()` (`core/src/screens/BrowserScreen.cpp`),
sidebar entry in `ui_kit/src/evo_hui_browser.cpp`.
