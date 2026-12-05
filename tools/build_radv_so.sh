#!/usr/bin/env bash
# Turn build/radv/libvulkan_radeon.ps5.a (tools/build_radv.sh) into
# build/radv/libvulkan_radeon_evo.so, a shared object EVO's ELF loader maps
# into the title (src/evo_elf_loader.c), the way it maps BrowserPS5's WebKit.
#
# Why a .so and not a static link: RADV imports ~230 libc functions, ~77 of
# them ones EVO's title does not import (popen, syslog, regcomp...). Linked
# into EVO each would become an import of EVO's own, and one a title lacks
# rejects the whole module at load. Loaded, its imports are bound privately
# by name (tools/gen_webkit_imports.py), and its own libc++ stays hidden.
#
# Left out: the archive's winsys/ps5/radv_ps5_platform.c. EVO links the same
# file (gpu_broker/radv_ps5_platform.c), and there must be one AGC owner and
# one device-memory region map per process: the loader binds the .so's
# radv_ps5_platform_* imports to EVO's copy.
#
#   ./tools/dx.sh ./tools/build_radv_so.sh   (or docker compose run --rm ps5-dev ...)
set -euo pipefail
cd "$(dirname "$0")/.."
SDK=/opt/ps5-payload-sdk
A=build/radv/libvulkan_radeon.ps5.a
OUT=build/radv/libvulkan_radeon_evo.so
W=build/radv-work/so
die() { echo "ERROR [build_radv_so.sh]: $*" >&2; exit 1; }
[[ -f $A ]] || die "no $A: run tools/build_radv.sh first"

rm -rf "$W"
mkdir -p "$W"
cp "$A" "$W/radv.a"
member=$(llvm-ar t "$W/radv.a" | grep -E "radv_ps5_platform\.c\.o$" || true)
[[ -n $member ]] || die "no radv_ps5_platform object in the archive"
llvm-ar d "$W/radv.a" "$member"

cat > "$W/exports.map" << 'EOF'
{
  global:
    vk_icdGetInstanceProcAddr;
    vk_icdNegotiateLoaderICDInterfaceVersion;
    vk_icdGetPhysicalDeviceProcAddr;
    vk_common_GetDeviceProcAddr;
  local:
    *;
};
EOF
builtins=$(clang-18 --print-resource-dir 2> /dev/null || clang --print-resource-dir)/lib/linux/libclang_rt.builtins-x86_64.a
[[ -f $builtins ]] || die "no compiler-rt builtins at $builtins"

"$SDK/bin/ld.lld" -shared -o "$OUT.tmp" -soname libvulkan_radeon_evo.so \
    -z now -z max-page-size=0x4000 -z separate-loadable-segments --gc-sections --strip-debug --no-dependent-libraries --version-script "$W/exports.map" \
    --whole-archive "$W/radv.a" --no-whole-archive \
    --start-group "$SDK/target/lib/libc++.a" "$SDK/target/lib/libc++abi.a" "$SDK/target/lib/libunwind.a" \
    "$builtins" --end-group > "$W/link.log" 2>&1 || { grep -v warning "$W/link.log" | head -30 >&2; die "link failed"; }
mv "$OUT.tmp" "$OUT"

tls=$(llvm-readelf -lW "$OUT" | grep -c " TLS " || true)
[[ $tls == 0 ]] || die "$OUT has a TLS segment (the loader does not handle one)"
relocs=$(llvm-readelf -rW "$OUT" | awk '$3 ~ /^R_X86_64/ {print $3}' | sort | uniq -c | tr '\n' ' ')
und=$(llvm-readelf --dyn-syms -W "$OUT" | awk '$7=="UND" && $8!="" {n++} END {print n+0}')
echo "  ok $OUT ($(du -h "$OUT" | cut -f1)): $und imports; relocations: $relocs"
