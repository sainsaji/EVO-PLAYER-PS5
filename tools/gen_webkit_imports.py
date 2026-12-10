#!/usr/bin/env python3
"""Generate projects/evoplayer/src/evo_webkit_imports.c from BrowserPS5's engine.

EVO loads BrowserPS5 RN's libWebKitFull.so, libEGL.so.1 and libvulkan.so.1 into
its own title (src/evo_elf_loader.c, docs/planning/webprocess-in-title.md). The
loader binds every import of theirs by name from the table written here:

  - a name one of the three libraries exports: left to the loader;
  - a name in SHIMS: EVO's own version, evo_wk_<name> in evo_webkit_shims.c;
  - a name in NULLS: bound to NULL (weak hooks nobody needs);
  - any other name: the address of EVO's own import of it.

Every name in the last group must exist in a title. On 2026-12-05 each one was
either imported by EVO already, imported by BrowserPS5's own title (NID check of
its eboot.bin) or exported by EVO's sce_module/libc.prx. Re-check that when the
engine changes (a NID no module has rejects EVO at load).

  python3 tools/gen_webkit_imports.py
"""
import os
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LIB = os.path.join(ROOT, "projects", "evoplayer", "assets", "bps5", "root", "user", "homebrew", "lib")
# libvulkan.so.1 is the payloads' broker client: in the title Mesa gets the title's own Vulkan.
LIBS = ["libEGL.so.1", "libWebKitFull.so.SOVERSION"]
# RADV for the title (tools/build_radv.sh + build_radv_so.sh), loaded first.
RADV = os.path.join(ROOT, "build", "radv", "libvulkan_radeon_evo.so")
OUT = os.path.join(ROOT, "projects", "evoplayer", "src", "evo_webkit_imports.c")

SHIMS = """__dladdr __dlclose __dlerror __dlopen __dlsym __inet_ntop __lsan_ignore_object
__wrap_mmap _ioctl _Unwind_Backtrace basename clock_gettime_np freeifaddrs getenv_np
getifaddrs kernel_mprotect memrchr sceKernelReserveVirtualRange vkGetInstanceProcAddr vkGetDeviceProcAddr pthread_mutex_timedlock pthread_setname_np sceNetErrnoLoc
statvfs unsetenv mmap munmap exit _exit sigaction signal fcntl select pthread_create __cxa_atexit atexit pthread_key_create pthread_setspecific pthread_getspecific pthread_key_delete write writev
__assert __xuname dirfd fstatat getpwuid_r localtime_r mkstemps open_memstream openlog popen pclose
posix_fallocate qsort_r readlink regcomp regexec regfree rewinddir
sceVideoOutConfigureOutput sceVideoOutGetFlipStatus sceVideoOutIsOutputSupported sceVideoOutOpen
sceVideoOutRegisterBuffers2 sceVideoOutSetBufferAttribute2 sceVideoOutSetFlipRate sceVideoOutSubmitFlip
sceVideoOutWaitVblank""".split()
# Imports that are variables (the libraries often leave them untyped).
DATA_NAMES = set("""_CurrentRuneLocale __mb_sb_limit __mb_cur_max __isthreaded __stack_chk_guard
__stdinp __stdoutp __stderrp tzname __dso_handle __cpu_model""".split())
# Variables of EVO's own (stderr and stdout are NULL in a title).
DATA_SHIMS = ["__stderrp", "__stdoutp"]
NULLS = """_ZTHN3IPC10Connection20MessageDispatchScope9s_currentE
ZSTD_trace_decompress_begin ZSTD_trace_decompress_end
__eh_frame_start __eh_frame_end __eh_frame_hdr_start __eh_frame_hdr_end""".split()


def dynsyms(path):
    """(name, defined, is_func, weak) for each dynamic symbol."""
    with open(path, "rb") as f:
        d = f.read()
    shoff, = struct.unpack_from("<Q", d, 0x28)
    shentsize, shnum = struct.unpack_from("<HH", d, 0x3A)
    secs = [struct.unpack_from("<IIQQQQIIQQ", d, shoff + i * shentsize) for i in range(shnum)]
    out = []
    for s in secs:
        if s[1] != 11:  # SHT_DYNSYM
            continue
        strtab = secs[s[6]]
        for off in range(s[4], s[4] + s[5], 24):
            name_off, info, other, shndx, value, size = struct.unpack_from("<IBBHQQ", d, off)
            if not name_off:
                continue
            end = d.index(b"\0", strtab[4] + name_off)
            name = d[strtab[4] + name_off:end].decode()
            # a function unless marked an object: lld leaves RADV's imports untyped
            out.append((name.split("@")[0], shndx != 0, (info & 0xF) != 1, (info >> 4) == 2))
    return out


def main():
    exported, wanted = set(), {}
    radv_weak_only = set()
    for path in [RADV] + [os.path.join(LIB, lib) for lib in LIBS]:
        for name, defined, is_func, weak in dynsyms(path):
            if path == RADV and weak and not defined:
                radv_weak_only.add(name)
            elif not defined:
                radv_weak_only.discard(name)
            if defined:
                exported.add(name)
            else:
                old = wanted.get(name)
                wanted[name] = (is_func and (not old or old[0]), weak and (not old or old[1]))
    for n in wanted:
        if n in DATA_NAMES:
            wanted[n] = (False, wanted[n][1])
    # A name only RADV references, and only weakly (its dispatch slots,
    # annotate_*...), is left to the loader, which makes it NULL.
    skipped = sorted(n for n in radv_weak_only if n not in exported and n not in SHIMS)
    names = sorted(n for n in wanted if n not in exported and n not in skipped)
    with open(os.path.join(ROOT, "build", "radv", "weak-skipped.txt"), "w", newline="\n") as f:
        f.write("\n".join(skipped) + "\n")
    plain = [n for n in names if n not in SHIMS and n not in NULLS and n not in DATA_SHIMS]
    lines = [
        "/* Generated by tools/gen_webkit_imports.py from BrowserPS5 RN v1.0.0-rc17: do not edit.",
        " * The imports of libWebKitFull.so, libEGL.so.1 and libvulkan.so.1 that EVO binds",
        " * (src/evo_elf_loader.c). %d names: %d EVO imports, %d shims, %d NULL. */" % (
            len(names), len(plain), len([n for n in names if n in SHIMS]), len([n for n in names if n in NULLS])),
        "#include <stddef.h>",
        '#include "evo_webkit_imports.h"',
        "",
    ]
    for n in plain:
        # connect-ok: the engine's own calls (loopback IPC and its network code), not EVO's
        mark = "  /* connect-ok: the engine's import, bound, not called by EVO */" if n == "connect" else ""
        lines.append("extern %s;%s" % ("void %s(void)" % n if wanted[n][0] else "char %s" % n, mark))
    for n in names:
        if n in SHIMS:
            lines.append("extern void evo_wk_%s(void);" % n)
        elif n in DATA_SHIMS:
            lines.append("extern char evo_wk_%s;" % n)
    lines += ["", "const evo_webkit_import_t evo_webkit_imports[] = {"]
    for n in names:
        if n in NULLS:
            lines.append('    {"%s", NULL},' % n)
        elif n in SHIMS:
            lines.append('    {"%s", (void *)evo_wk_%s},' % (n, n))
        elif n in DATA_SHIMS:
            lines.append('    {"%s", (void *)&evo_wk_%s},' % (n, n))
        elif wanted[n][0]:
            lines.append('    {"%s", (void *)%s},' % (n, n))
        else:
            lines.append('    {"%s", (void *)&%s},' % (n, n))
    lines += ["};", "const int evo_webkit_import_count = (int)(sizeof evo_webkit_imports / sizeof evo_webkit_imports[0]);", ""]
    with open(OUT, "w", newline="\n") as f:
        f.write("\n".join(lines))
    missing_shims = [n for n in SHIMS if n in names]
    print("%s: %d names (%d shims used)" % (os.path.relpath(OUT, ROOT), len(names), len(missing_shims)))


if __name__ == "__main__":
    sys.exit(main())
