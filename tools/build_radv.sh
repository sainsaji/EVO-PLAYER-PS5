#!/usr/bin/env bash
# Build RADV for EVO's title (docs/planning/webprocess-in-title.md, step 3c).
#
# BrowserPS5's WebProcess runs inside EVO; its Mesa (zink) asks the process
# for vkGetInstanceProcAddr and vkGetDeviceProcAddr. EVO answers from RADV
# linked into the title, built here from Mihawk-99's PS5_Mesa fork (the ps5
# winsys) at the revision PS5_Vulkan pins, the way PS5_Vulkan's
# tools/build-radv.sh does, but with EVO's own payload SDK so the archive
# links into EVO.
#
# The fork's winsys/ps5/radv_ps5_platform.c is the same file as EVO's
# gpu_broker/radv_ps5_platform.c (checked 2026-12-05), which EVO already
# links: the archive is used without that object.
#
#   docker compose -f docker-compose.yml -f docker-compose.radv.yml build ps5-dev    # once
#   docker compose -f docker-compose.yml -f docker-compose.radv.yml run --rm ps5-dev ./tools/build_radv.sh
#
# Out: build/radv/libvulkan_radeon.ps5.a, build/radv/include/vulkan, PROVENANCE.txt
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT=$PWD
REV=${PS5_MESA_REVISION:-1ba9874f478657ccf6da72ce55f0260164cc0bd0}
REPO=https://github.com/mihawk-99/PS5_Mesa
SDK=/opt/ps5-payload-sdk
W=$ROOT/build/radv-work
OUT=$ROOT/build/radv
die() { echo "ERROR [build_radv.sh]: $*" >&2; exit 1; }

[[ -x $SDK/bin/prospero-clang ]] || die "run inside the ps5-dev container (docker-compose.radv.yml)"
command -v llvm-config-18 > /dev/null || die "LLVM 18 dev files missing: build the radv image (Dockerfile.radv)"
python3 -c 'import mako' 2> /dev/null || die "python3-mako missing: build the radv image (Dockerfile.radv)"

if [[ -f $OUT/PROVENANCE.txt ]] && grep -q "^revision: $REV$" "$OUT/PROVENANCE.txt"; then
    echo "  ok $OUT is RADV at ${REV:0:12} already"
    exit 0
fi

# ---- the source, at the pinned revision ----
src=$W/src
if [[ ! -f $src/.revision || $(< "$src/.revision") != "$REV" ]]; then
    rm -rf "$src"
    mkdir -p "$src"
    git -C "$src" init -q
    git -C "$src" remote add origin "$REPO"
    git -C "$src" fetch -q --depth 1 origin "$REV"
    git -C "$src" checkout -q FETCH_HEAD
    echo "$REV" > "$src/.revision"
fi

# ---- ps5platform headers (PS5_Vulkan's SDK fork, at the revision it pins) ----
# The ps5 winsys and its VideoOut WSI include them; EVO's SDK has none.
# (EVO never presents through that WSI: sceVideoOutOpen from EVO panics.)
SDK_FORK_REV=b83202be73e930050e00de0f1b4d9ec46c0391bf
inc=$W/ps5platform-include
if [[ ! -f $inc/.revision || $(< "$inc/.revision") != "$SDK_FORK_REV" ]]; then
    rm -rf "$inc"
    mkdir -p "$inc/ps5platform"
    for h in agc context exec fp heap kernel klog libc platform probe shm videoout; do
        curl -fsSL --max-time 60 -o "$inc/ps5platform/$h.h"             "https://raw.githubusercontent.com/mihawk-99/PS5_PayloadSDK/$SDK_FORK_REV/platform/include/ps5platform/$h.h" ||
            die "could not fetch ps5platform/$h.h"
    done
    echo "$SDK_FORK_REV" > "$inc/.revision"
fi

# ---- host tools: mesa_clc and vtn_bindgen2, native, against LLVM 18 ----
export PATH=/usr/lib/llvm-18/bin:$PATH
clc=$W/clc-build
if [[ ! -f $clc/build.ninja ]]; then
    meson setup "$clc" "$src" -Dbuildtype=release -Dmesa-clc=enabled -Dinstall-mesa-clc=true \
        -Dgallium-drivers= -Dvulkan-drivers= -Dplatforms= -Dglx=disabled -Degl=disabled -Dgbm=disabled \
        -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=enabled -Dshared-llvm=enabled \
        -Dbuild-tests=false -Dvalgrind=disabled -Dlibunwind=disabled -Dzstd=disabled -Dxmlconfig=disabled \
        -Dtools= > "$W/clc-setup.log" 2>&1 || { tail -25 "$W/clc-setup.log" >&2; die "host tools: meson setup failed"; }
fi
ninja -C "$clc" src/compiler/clc/mesa_clc src/compiler/spirv/vtn_bindgen2 > "$W/clc-build.log" 2>&1 ||
    { grep -E "error|FAILED" "$W/clc-build.log" | head -20 >&2; die "host tools: build failed"; }
mkdir -p "$W/bin"
ln -sf "$clc/src/compiler/clc/mesa_clc" "$W/bin/mesa_clc"
ln -sf "$clc/src/compiler/spirv/vtn_bindgen2" "$W/bin/vtn_bindgen2"
export PATH=$W/bin:$PATH

# ---- RADV for the console, with EVO's SDK ----
cross=$W/ps5-cross.ini
cat > "$cross" << EOF
[binaries]
c = '$SDK/bin/prospero-clang'
cpp = '$SDK/bin/prospero-clang++'
ar = '$SDK/bin/prospero-ar'
strip = '$SDK/bin/prospero-strip'
pkg-config = '$SDK/bin/prospero-pkg-config'

[host_machine]
system = 'freebsd'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'

[built-in options]
default_library = 'static'
c_args = ['-I$inc']
cpp_args = ['-I$inc']

[properties]
needs_exe_wrapper = true
EOF
build=$W/radv-build
if [[ ! -f $build/build.ninja ]]; then
    meson setup "$build" "$src" --cross-file "$cross" \
        -Dvulkan-drivers=amd -Dgallium-drivers= -Dplatforms= -Dradv-winsys=ps5 \
        -Dllvm=disabled -Damd-use-llvm=false -Dvideo-codecs= \
        -Dbuildtype=debugoptimized -Db_ndebug=true \
        -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled \
        -Dvalgrind=disabled -Dlibunwind=disabled -Dzstd=disabled -Dzlib=enabled --force-fallback-for=zlib \
        -Dexpat=disabled -Dxmlconfig=disabled -Dshader-cache=enabled -Dbuild-tests=false -Dvulkan-layers= -Dtools= \
        -Dmesa-clc=system -Dradv-build-id="$REV" > "$W/radv-setup.log" 2>&1 ||
        { tail -30 "$W/radv-setup.log" >&2; die "RADV: meson setup failed"; }
fi
ninja -C "$build" src/amd/vulkan/libvulkan_radeon.a > "$W/radv-build.log" 2>&1 ||
    { grep -E "error|FAILED" "$W/radv-build.log" | head -30 >&2; die "RADV: build failed"; }

rm -rf "$OUT"
mkdir -p "$OUT/include"
cp "$build/src/amd/vulkan/libvulkan_radeon.a" "$OUT/libvulkan_radeon.ps5.a"
cp -r "$src/include/vulkan" "$OUT/include/vulkan"
{
    echo "RADV for EVO's title, built by tools/build_radv.sh"
    echo "fork: $REPO"
    echo "revision: $REV"
    echo "assertions: off"
    echo "sdk: $SDK ($(prospero-clang --version 2> /dev/null | head -1 || true))"
    echo "archive sha256: $(sha256sum "$OUT/libvulkan_radeon.ps5.a" | cut -d' ' -f1)"
} > "$OUT/PROVENANCE.txt"
echo "  ok RADV at ${REV:0:12} -> $OUT/libvulkan_radeon.ps5.a ($(du -h "$OUT/libvulkan_radeon.ps5.a" | cut -f1))"
