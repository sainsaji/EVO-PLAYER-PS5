# Plan: BrowserPS5's WebProcess inside EVO's title

Status (2026-12-05): 3a, 3b and the RADV device listing pass on the console. 3c
starts WebKit's WebProcess inside EVO and pages reach the GPU, but **any GPU work
the in-title RADV submits hangs the GPU** (see 3c, "Blocker"). Paused there;
the Web section keeps running the WebProcess as a payload. Upstream export request: https://github.com/ramalhoboss/BrowserPS5/issues/8. Step 3 of the BrowserPS5-in-EVO work
([../ui/browser.md](../ui/browser.md)).

## Why

Today the Web section runs BrowserPS5 RN (v1.0.0-rc17) as payloads: `browser.elf`
(the UIProcess), the NetworkProcess and the WebProcess. EVO is their title: it
shows the frames, passes the pad through and owns the GPU broker. A payload gets
about 2 CPU cores, so pages run at 4-8 fps while anything moves. BrowserPS5's own
title runs the first WebProcess as a thread inside the title instead
(`poc/browser/title/web_host.cpp`), with all 13 cores. EVO should do the same.

## What BrowserPS5's title does

- `web_host_start()` serves the process launcher's requests on `127.0.0.1:9060`.
  A media title may not listen, so it dials the menu's relay on `9160`
  (`common/title_link.h`). `browser.elf` already runs that relay, the same way it
  relays `9040` to EVO on `9140` today.
- The first request (`BPS5WEB1 <id> BPS5RV1 <port> <secret>`) gets the WebProcess
  in the title: `ipc_transport_title_mode()`, then
  `ipc_transport_endpoint_from_line()` (a title has no `dup()`), then
  `PlayStation::setConnectionIdentifier(fd)` and `WebKit::WebProcessMain()` on a
  thread with a 16 MiB stack. Every later request gets `NO` and runs as a payload.
- `exit()` and `_exit()` from a WebKit thread park that thread instead of ending
  the title. `WebProcessMain` returning parks too.
- Anonymous `mmap()` goes to direct memory (`webkit_title/title_memory.c`): a
  title's flexible memory is small, direct memory has 11 GB free.
- `build.sh WEBKIT=1` links all of WebKit statically into the title, with
  process-wide `--wrap` for `malloc`, `mmap`, `munmap`, `exit`, `_exit`, `pipe`,
  `fcntl`, `select`, the pthread locks and the IPC calls, plus its own FFmpeg.

## How to get WebKit: load the release's library, do not link it

Their prebuilt static WebKit does not exist as a download. The release ships:

- `data/homebrew/PPSA97024/eboot.bin` (196 MB): WebKit is inside, but as a
  finished, signed executable. It cannot be relinked into EVO.
- `user/homebrew/lib/libWebKitFull.so.SOVERSION` (165 MB), `libEGL.so.1` and
  `libvulkan.so.1`: the payload engine. EVO already stages these on the console.

Building WebKit ourselves takes hours and needs their whole tool tree (PS5_Vulkan
fork, libc-fixes, Mesa, GStreamer, the media stage). So EVO loads
`libWebKitFull.so` at run time with its own small ELF loader. The library is easy
to load (checked 2026-12-05):

- No TLS segment. Relocations: 341,220 `RELATIVE`, 399 `GLOB_DAT`, 28 `64`, 6
  `JUMP_SLOT`. One RWE text segment, two RW segments.
- 401 imports. EVO already imports 215. Of the rest, 68 are imported by
  BrowserPS5's own title (NID check against its `eboot.bin`), so they exist in a
  title. The last 34 are compiler helpers (`__divti3`...), `dl*` (the WebProcess
  host's own), syscall aliases (`_open`, `_read`...), `__wrap_mmap`, and small
  libc pieces (`strlcpy`, `memrchr`, `getifaddrs`, `statvfs`...) that EVO
  implements. `libEGL.so.1` and `libvulkan.so.1` add some math functions and the
  same kind of shims.

Loading beats linking for EVO:

- **No clashes.** The loader binds each import by name to what EVO chooses. Their
  FFmpeg, libc++, OpenSSL and zlib stay hidden inside the library, so EVO's FFmpeg
  is untouched.
- **The wrappers apply to WebKit only.** `mmap`, `exit`, `_exit` and the rest are
  bound to EVO's wrappers for the library alone. A process-wide `--wrap` of
  `malloc`/`mmap`/`exit` would change EVO's own player.
- **Updates are a file swap.** A new release means a new pinned sha256, not a
  relink.

Only add imports that their title proves exist. An import a title lacks becomes a
bad NID that rejects the whole module at load (see the `.syms` trap in
`package-app.sh`).

### The one gap: two hidden functions

`ipc_transport_title_mode()` and `ipc_transport_endpoint_from_line()` are inside
`libWebKitFull.so` but hidden: `poc/webkit/libwebkit.ver` exports only `WK*`,
`JS*`, `WebProcessMain`, `NetworkProcessMain` and `PlayStation::*`. Ways round it,
in order:

1. ~~Probe `dup()` in EVO's title.~~ Done 2026-12-05: refused (errno 1, EPERM),
   so the payload path does not work and both functions are needed.
2. Ask BrowserPS5 upstream to export `ipc_transport_*` (one line in
   `libwebkit.ver`). Clean, but it waits on their next release.
3. **Done 2026-12-05 (binary patch, `src/evo_web_host.c`).** Both functions turned
   out to be dropped from the library at link time (nothing inside called them).
   What they do in a title still is there: the `no_dup` flag (a byte at
   0xa0407fc, tested first by `__wrap_dup`) and `connect_now(port, secret)` at
   0x5fd4050 (dial, send the secret, mark the socket CONNECTED). EVO checks the
   file size and the bytes at both places, sets `no_dup` and calls `connect_now`
   itself. On the console the flag went 0 -> 1 and `connect_now` to a closed port
   answered -1, errno 61 (refused). Any other build is refused. A fork that exports
   the two functions replaces this later.
4. (old plan) Find both in the pinned rc17 build by their code and strings at
   fetch time (`tools/fetch_browserps5.py` writes the offsets next to the
   sha256), and refuse to run the in-title path on any other build.

## Steps

Each step runs on the console before the next. The payload WebProcess stays the
fallback the whole time: if anything in the title fails, the launcher's request
gets `NO` and the browser runs as today.

**3a. Load, do not run.** `src/evo_elf_loader.c`: map the three libraries into
direct memory (copy, then `mprotect` to RX/RWX, since a mapping made executable
in one go cannot run code), apply relocations, bind imports from an EVO table,
run `DT_INIT_ARRAY`. Log every import left unbound (the goal is zero) and the
load time. Probe `dup()`. Trigger: Web section open, setting `WEB IN TITLE`
(default off). Never call `WebProcessMain` in this step.

Result 2026-12-05 (`src/evo_elf_loader.c`, `evo_webkit_imports.c` generated by
`tools/gen_webkit_imports.py`, `evo_webkit_shims.c`, `evo_web_host.c`; trigger
file `/data/evoplayer/bps5/web-in-title`, `init` in it runs the initialisers):
libEGL.so.1 (105 ms) and libWebKitFull.so (830 ms) load from `/app0` into direct
memory with zero unbound imports; RWX text is accepted; all 7 initialisers run;
flexible memory barely moves (771 -> 768 MB). The payload browser still runs next
to them. Two lessons: a title's `stderr`/`stdout` are NULL, so the engine gets
EVO's own `FILE` (`/data/evoplayer/bps5/web-stderr.txt`); and libvulkan.so.1
must not be loaded in the title (below).

**3b. The WebKit-only wrappers** (`src/evo_webkit_shims.c`): `mmap`/`munmap`/
`__wrap_mmap` on direct memory (port of `title_memory.c`), `exit`/`_exit`
park the calling thread, `dl*` answers from the loader, plus the 34 small libc
pieces. GPL-3 code from BrowserPS5 is ported by hand with its notice.

Result 2026-12-05: `src/evo_webkit_memory.c` (the engine's `__wrap_mmap`, `munmap`
and `sceKernelReserveVirtualRange`) passes a self-test on the console: a 64 MB heap,
256 single-page commits inside a reservation (253 joined into one range), a commit
over its own page reads zero, a decommit gives memory back, a 16 MB pool made RWX
runs code and code rewritten in place, and every byte goes back (0 fallbacks to
flexible memory). One difference from BrowserPS5's probe: direct memory is **not**
zero when mapped in EVO (EVO gets back memory it released, old bytes included), so
every new mapping is cleared.

**3c. The host** (`src/evo_web_host.c`): dial `9160`, serve one request, set
`HOME` and `FONTCONFIG_FILE` under `/data/evoplayer/bps5/web` (fonts from
`/app0/assets/bps5` and `/data/homebrew/PPSA97024/fonts`), start
`WebProcessMain` on a 16 MiB thread. Mesa in the title cannot use the payload
`libvulkan.so.1`: it is the broker *client* (RADV plus a winsys that forwards to
the owner), and its initialiser reserves the broker's host address windows, which
EVO, the owner, holds in the same process (it crashed there on 2026-12-05).
`libEGL.so.1` asks only for `vkGetInstanceProcAddr` and `vkGetDeviceProcAddr`,
so EVO links RADV itself (`libvulkan_radeon.ps5.a` from the PS5_Vulkan release,
direct winsys, as BrowserPS5's title does with `title_vulkan.c`) and answers
those two names. This is the biggest piece of new work in step 3.

   Built 2026-12-05: `tools/build_radv.sh`
   (in the `docker-compose.radv.yml` image: LLVM 18 dev, libclc, SPIR-V
   translator, mako, meson 1.6) builds RADV from PS5_Mesa at the PS5_Vulkan pin
   with EVO's SDK; `tools/build_radv_so.sh` turns it into a 20 MB
   `libvulkan_radeon_evo.so` (no TLS: thread-locals are emulated) without the
   archive's `radv_ps5_platform.c`, so the loader binds those 22 calls to EVO's
   identical copy (one AGC owner). It ships in `assets/radv/`. A shared object, not a
   static link, because RADV imports about 77 libc functions EVO's title does not
   (`popen`, `regcomp`, `syslog`...); loaded, they get private shims and
   `sceVideoOut*` is refused. The probe loads it first, hands
   `vk_icdGetInstanceProcAddr`/`vk_common_GetDeviceProcAddr` to libEGL's
   `vkGetInstanceProcAddr` shim, and lists the GPU through RADV (instance only). **Passed on the PS5 2026-12-05:**
   1 device, "PlayStation 5 GPU (RADV NAVI21)", Vulkan 1.4; libEGL and WebKit load and
   initialise after it; quit and close are clean. The .so is linked for 16 KiB pages
   (`-z max-page-size=0x4000`): with 4 KiB pages its code and data shared a page, and the
   data's read+write took execute off the end of the code (crash on the first call). The
   loader now also gives a shared page both segments' rights.

   **The host (2026-12-05).** With `init run` in the trigger file, `evo_web_host.c`
   keeps a call open to browser.elf's relay on 9160 (`title_link.h`). It answers the
   first `BPS5WEB1` request with `OK <pid>` and every later one with `NO`, and it
   starts `WebProcessMain` on a 16 MiB thread with `HOME` and a `fonts.conf` under
   `/data/evoplayer/bps5/web`. On the console the WebProcess runs in EVO, meets the
   UIProcess, builds its page layers and zink composites them on the in-title RADV.
   Each of these killed EVO first, and each is now handled:

   - **No raw `syscall` in an app module.** The system ends the title at once
     (`0xa002030a` SYSTEM_ILLEGAL_FUNCTION_CALL). The payload-built libraries carry
     the SDK libc's own stubs: libEGL's `mmap` and `shm*`; WebKit's `link`, `dup`,
     `symlink`, `readlink`, `fchown`, `clock_nanosleep`, `clock_getcpuclockid2`,
     `fstatfs`, `thr_self`, `ppoll` and `utimensat`; two generic `syscall()`s; and a
     hidden `mprotect`. `patch_raw_syscalls()` checks each entry byte for byte and
     overwrites it with a jump to EVO's version, before any initialiser runs.
     `output/bps5/scan_syscall.sh` finds them. RADV built here has none.
   - **libkernel checks the caller's module.** `pthread_key_create` looks up the
     modules of its caller and of the key's destructor, and `pthread_setspecific`,
     `pthread_getspecific` and `pthread_key_delete` look up the caller's; a library
     EVO loaded is no module, and libkernel reads NULL + 0x70. The shims call from
     EVO's own frames (never as a tail jump), and each destructor goes through one of
     128 EVO trampolines. `atexit` and `__cxa_atexit` keep nothing.
   - **`fcntl(F_SETFL, O_NONBLOCK)` on a socket is EACCES** in a title. Without it,
     WebKit's connection quietly never reads. The shim keeps the flag and answers
     `F_GETFL` with it.
   - `kernel_mprotect(-1, ...)` means this process. Writes to descriptors 1 and 2
     go to `web-stderr.txt`, where WebKit's crash notes appear.
   - The engine's threads are counted (its `pthread_create`), and
     `evo_web_host_freeze()` parks them before the GPU drain on EVO's close.

   **Blocker.** The in-title RADV's first submission completes, but the next never
   does ("the GPU has not reached submission 2 (at 1) in 10 s", zink DEVICE LOST).
   The system then ends EVO with `0xa0d0c005` GPU_FAULT_PAGE_FAULT_ASYNC. A test
   without WebKit (`src/evo_radv_test.c`, `gputest` in the trigger file: create a
   device, `vkCmdFillBuffer` 1 MiB) hangs the same way (`0xa0d0c012` suspendPoint
   timeout). So direct submission from EVO's process fails, while the broker
   submits the same RADV's work for browser.elf without trouble. Ruled out: RADV's
   host-memory imports (no grant happens before the hang), the platform file (it is
   byte-identical to PS5_Mesa's) and the command stream's memory (RADV copies it
   into a GPU ring). Untested lead: BrowserPS5's title, where in-title RADV works,
   has `attribute` 0 and `attribute3` 0 in `param.json`; EVO has `0x62000000` and
   `0x80040`. Six kills, no console panic. The trigger file was deleted after the
   test.

**3d. Close and crash.** Soft close: tell the browser to quit, wait for the
WebKit threads to park and the broker client to close (both logged), then drain
and park as today. A crash in a WebKit thread is a crash of EVO, with a GPU
client open. EVO's crash handler must stop GPU submission before the process
dies. Test the crash path on purpose once, with the broker idle.

**3e. Measure** against today's numbers: start page 40 s, fandom.com 6.5 s,
4-8 fps animated. Then check whether the JIT is on (`JSC_useJIT`, the JIT pool
line in the WebKit log).

**Later.** Mesa straight on EVO's RADV, without the TCP broker. Sounds, rumble,
the IME, page video on EVO's decoder.

## Risks

- **Executable memory.** Can EVO's title make 95 MB of copied code executable? The
  JIT pool proves 16 MiB with `mprotect`. 3a answers it first.
- **Memory.** WebKit's heaps share EVO's process. `title_memory.c` sends them to
  direct memory. Watch `map_fail` and `flex_avail` in `evo.log`.
- **A WebKit crash takes EVO down.** See 3d. Never kill EVO while a GPU client
  is open.
- **Pinned offsets** (gap option 3) break on a new release. The sha256 check turns
  that into a clean fall back to the payload WebProcess.
