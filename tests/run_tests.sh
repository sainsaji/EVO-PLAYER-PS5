#!/usr/bin/env bash
# =============================================================================
# tests/run_tests.sh — Build & Execute Unit Tests with Code Coverage
# =============================================================================
set -e

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PP="${REPO_ROOT}/projects/evoplayer/pp"
UI="${REPO_ROOT}/projects/evoplayer/ui"
MEDIA="${REPO_ROOT}/projects/evoplayer/media"
ADDONS="${REPO_ROOT}/projects/evoplayer/addons"
EVO="${REPO_ROOT}/projects/evoplayer"
CORE="${REPO_ROOT}/projects/evoplayer/core"
UI_RML="${REPO_ROOT}/projects/evoplayer/ui_rml"
OUT="${REPO_ROOT}/output/tests"
COV_OUT="${REPO_ROOT}/output/coverage"

mkdir -p "${OUT}" "${COV_OUT}"
rm -f "${OUT}"/*.gcda

echo "==> Building EVO Player Test Suite with Coverage Instrumentation..."

if [ -x "/usr/bin/gcc" ]; then
    CC="/usr/bin/gcc"
elif [ -x "/usr/bin/clang" ]; then
    CC="/usr/bin/clang"
else
    CC="gcc"
fi

if [ -x "/usr/bin/g++" ]; then
    CXX="/usr/bin/g++"
elif [ -x "/usr/bin/clang++" ]; then
    CXX="/usr/bin/clang++"
else
    CXX="g++"
fi

SRCS=(
    "${REPO_ROOT}/tests/test_runner.c"
    "${REPO_ROOT}/tests/test_settings.c"
    "${REPO_ROOT}/tests/test_persistence.c"
    "${CORE}/src/services/SettingsService.cpp"
    "${MEDIA}/src/evo_direct_mem.c"
    "${MEDIA}/src/evo_audio_dsp.c"
    "${MEDIA}/src/evo_textreader.c"
    "${MEDIA}/src/evo_playlist_sniff.c"
    "${EVO}/src/evo_error.c"
    "${UI}/src/evo_nav.c"
    "${UI}/src/evo_focus.c"
    "${UI}/src/evo_layout.c"
    "${EVO}/src/evo_data_path.c"
    "${EVO}/src/evo_readdir.c"
    "${PP}/src/evo_theme.c"
    "${PP}/src/evo_ui.c"
    "${ADDONS}/src/addon_emby.c"
    "${ADDONS}/src/evo_net.c"
    "${ADDONS}/src/cJSON.c"
    "${ADDONS}/src/evo_websub_store.c"
    "${PP}/src/pp_clock.c"
    "${PP}/src/pp_playback.c"
    "${REPO_ROOT}/tests/test_cov_pp.c"
    "${REPO_ROOT}/tests/test_cov_leftovers.c"
    # Product files the host build did not compile before (plain logic).
    "${REPO_ROOT}/tests/test_cov_offhost.cpp"   # stands in for sceAudioOutSysGetHdmiMonitorInfo
    "${PP}/src/pp_audio_clock.c"
    "${CORE}/src/audio/bitstream.cpp"
    "${EVO}/browser/browser/navigation.cpp"
    "${EVO}/browser/browser/history.cpp"
    "${EVO}/browser/browser/bookmarks.cpp"
    "${EVO}/browser/browser/browser_settings.cpp"
    "${EVO}/browser/web/css_engine.cpp"
    "${EVO}/browser/web/html_document.cpp"
    # #90: the provider seam. Here so that -DNO_OPENSSL=1 stays a build that
    # works rather than a build nobody tries - evo_net's TLS is the only part
    # of this layer that needs OpenSSL, and everything else has to compile and
    # link without it.
    "${REPO_ROOT}/tests/test_cov_mgr.c"   # includes evo_provider_mgr.c to reach its statics
    "${REPO_ROOT}/tests/test_cov_bundle.c"   # includes evo_provider_bundle.c to reach its statics
    "${REPO_ROOT}/tests/test_cov_iptv.c"   # includes provider_iptv.c to reach its statics
    "${REPO_ROOT}/tests/test_cov_xtream.c"   # includes provider_xtream.c to reach its statics
    "${REPO_ROOT}/tests/test_cov_xtream_epg.c"   # includes xtream_epg.c to reach its statics
    "${MEDIA}/src/evo_audio_gain.c"
    "${MEDIA}/src/evo_langpref.c"
    "${ADDONS}/src/provider_emby.c"
    "${ADDONS}/src/provider_jellyfin.c"
    "${REPO_ROOT}/tests/test_cov_plex.c"   # includes provider_plex.c to reach its statics
    "${ADDONS}/src/provider_nuvio.c"
    "${REPO_ROOT}/tests/test_cov_stremio.c"   # includes provider_stremio.c to reach its statics
    "${ADDONS}/src/evo_online_subs.c"
    "${REPO_ROOT}/tests/test_cov_osubs.c"
    "${REPO_ROOT}/tests/test_cov_stremio_account.c"   # includes evo_stremio_account.c (network shim)
    "${MEDIA}/src/evo_langname.c"
    "${EVO}/src/evo_favorites.c"
    "${EVO}/src/evo_recent.c"
    "${REPO_ROOT}/tests/test_cov_smbio.c"   # includes evo_smb_io.c to reach its statics
    "${REPO_ROOT}/tests/test_smb.cpp"
    "${CORE}/src/services/SmbClient.cpp"
    "${CORE}/src/services/FtpClient.cpp"
    "${CORE}/src/services/NetworkStorageService.cpp"
    "${REPO_ROOT}/tests/test_cov_netstore.cpp"   # fake FTP server: FtpClient, listings, connection test
    "${REPO_ROOT}/tests/test_cov_settings.cpp"
    "${REPO_ROOT}/tests/test_netart.cpp"
    "${CORE}/src/services/NetArtSidecar.cpp"
    "${CORE}/src/services/NetArtCache.cpp"
    "${REPO_ROOT}/tests/test_titles.cpp"
    "${REPO_ROOT}/tests/test_prev_run.cpp"
    "${EVO}/src/evo_prev_run.c"
    "${REPO_ROOT}/tests/test_dtshd.cpp"
    "${REPO_ROOT}/tests/test_pt_damage.cpp"
    "${REPO_ROOT}/tests/test_iec61937.cpp"
    "${CORE}/src/audio/iec61937.cpp"
    "${REPO_ROOT}/tests/test_ntfs.cpp"
    "${REPO_ROOT}/tests/test_cov_ntfs.c"   # includes evo_ntfs.c (fake loopback disk helper)
    "${EVO}/src/evo_elfldr.c"
    "${CORE}/src/services/ReleaseName.cpp"
    "${REPO_ROOT}/tests/test_web_url.cpp"
    "${EVO}/src/evo_web_url.c"
    "${REPO_ROOT}/tests/test_deint.cpp"
    "${MEDIA}/src/evo_deint.c"
    "${REPO_ROOT}/tests/test_dovi_fel.cpp"
    "${MEDIA}/src/evo_dovi_fel.c"
    "${REPO_ROOT}/tests/test_av_speed.cpp"
    "${MEDIA}/src/evo_hevc_au.c"
    "${MEDIA}/src/evo_anime_detect.c"
    "${REPO_ROOT}/tests/test_cast_dial.cpp"
    "${REPO_ROOT}/tests/test_cov_cast.c"   # includes evo_cast_receiver.c to reach its statics
    # The cast receiver plays links through the full-length resolver, which
    # runs yt-dlp's solver in QuickJS (the engine itself is not tested here).
    "${REPO_ROOT}/tests/test_yt_link.cpp"
    "${REPO_ROOT}/tests/test_cov_yt_link.c"   # includes evo_yt_link.c (fake solver, network shim)
    "${ADDONS}/src/evo_ytjs_blob.c"
    "${ADDONS}/src/quickjs-amalgam.c"
    # Pure text helpers: reader, subtitle charset, HLS master playlists.
    "${REPO_ROOT}/tests/test_cov_text.cpp"
    "${REPO_ROOT}/tests/test_cov_ui.c"
    "${REPO_ROOT}/tests/test_http_stub.c"
    "${REPO_ROOT}/tests/test_cov_net.c"
    "${REPO_ROOT}/tests/test_cov_emby.c"
    "${MEDIA}/src/evo_charset.c"
    "${ADDONS}/src/evo_hls_variants.c"
    # FFmpeg headers come from the SDK (-idirafter, C only); the few FFmpeg
    # calls each file makes are faked in its test.
    "${REPO_ROOT}/tests/test_cov_subtitle.c"   # includes evo_subtitle.c to reach its statics
    "${REPO_ROOT}/tests/test_cov_websub.c"     # includes evo_websub.c (canned site replies, zlib)
    "${REPO_ROOT}/tests/test_cov_files.cpp"    # local file browser, copy / move / delete
    "${CORE}/src/services/FileSystemBrowser.cpp"
    "${CORE}/src/services/FileTransferService.cpp"
    "${CORE}/src/services/NetArtFetcher.cpp"
    "${REPO_ROOT}/tests/test_cov_small.cpp"    # fakes the browser engine seam's C calls
    "${REPO_ROOT}/tests/test_agc_upscale_key.c"
    "${REPO_ROOT}/tests/test_media_remote.c"   # PS5 Media Remote (#238), stubs scePad*
    "${EVO}/browser/evo_page_engine.cpp"
    "${EVO}/browser/browser/virtual_cursor.cpp"
    "${UI}/src/evo_input.c"
    "${UI}/src/evo_media_remote.c"
    "${MEDIA}/src/evo_perf_monitor.c"
    "${MEDIA}/src/evo_speaker_cal.c"
    "${REPO_ROOT}/tests/test_cov_audio_queue.c"
    "${EVO}/src/evo_crash_note.c"
    # Lua plugins (#397): the manifest, the sandboxed VM, the registry, and
    # the vendored Lua 5.4 core it runs on.
    "${REPO_ROOT}/tests/test_cov_plugin.c"
    "${ADDONS}/src/evo_plugin_manifest.c"
    "${ADDONS}/src/evo_plugin_lua.c"
    "${ADDONS}/src/evo_plugin_host.c"
    "${ADDONS}/src/evo_plugin_events.c"
    "${ADDONS}/src/evo_plugin_skip.c"
    "${ADDONS}/src/evo_plugin_subs.c"
    "${ADDONS}/src/evo_plugin_source.c"
    "${ADDONS}/src/evo_plugin_playback.c"
    "${ADDONS}/src/evo_plugin_market.c"
    "${ADDONS}/src/evo_plugin_meta.c"
    "${ADDONS}/src/evo_plugin_theme.c"
    "${ADDONS}/src/evo_plugin_audio.c"
)
for f in lapi lcode lctype ldebug ldo ldump lfunc lgc llex lmem lobject lopcodes \
         lparser lstate lstring ltable ltm lundump lvm lzio lauxlib lbaselib \
         lcorolib lmathlib lstrlib ltablib lutf8lib; do
    SRCS+=("${ADDONS}/src/lua/${f}.c")
done

# Version from the same file package-app.sh and release.yml use, rather than a
# fourth hardcoded copy - this said 0.8.0-dev while the app itself said 0.7.6.
EVO_VER="$(tr -d '[:space:]' < "${EVO}/VERSION")"

# EVO_TEST_SANITIZE=1: AddressSanitizer + UBSan, for a crash that only shows on
# big inputs (out-of-bounds, use-after-free). Slower; off by default.
SAN_FLAGS=""
if [[ "${EVO_TEST_SANITIZE:-}" == "1" ]]; then
    SAN_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer"
fi

# evo_websub.c needs zlib. The dev image builds a static one for the native
# tools (EVO_NATIVE_ZLIB in the Dockerfile) and has no zlib1g-dev, so link
# that; a plain Linux host falls back to the system -lz.
if [[ -f "${EVO_NATIVE_ZLIB:-/opt/zlib-native}/lib/libz.a" ]]; then
    ZLIB_LINK="${EVO_NATIVE_ZLIB:-/opt/zlib-native}/lib/libz.a"
else
    ZLIB_LINK="-lz"
fi

OBJS=()
for src in "${SRCS[@]}"; do
    fname="$(basename "${src}")"
    obj="${OUT}/${fname%.*}.o"
    if [[ "${src}" == *.cpp || "${src}" == *"test_settings.c" ]]; then
        $CXX -O0 -g -coverage ${SAN_FLAGS} -Wall -Wextra -std=c++17 -Wno-format-truncation \
            -DNO_OPENSSL=1 \
            -DEVO_PLAYER_VERSION="\"${EVO_VER}\"" \
            -DEVO_THEME_DIR='"/tmp/evo_themes"' \
            -I"${PP}/include" \
            -I"${UI}/include" \
            -I"${UI_RML}/include" \
            -I"${MEDIA}/include" \
            -I"${ADDONS}/include" \
            -I"${EVO}/include" \
            -I"${EVO}" \
            -I"${CORE}/include" \
            -I/opt/ps5-payload-sdk/target/user/homebrew/include \
            -c "${src}" -o "${obj}"
    else
        $CC -O0 -g -coverage ${SAN_FLAGS} -Wall -Wextra -std=gnu11 -Wno-format-truncation \
            -DNO_OPENSSL=1 \
            -DEVO_PLAYER_VERSION="\"${EVO_VER}\"" \
            -DEVO_THEME_DIR='"/tmp/evo_themes"' \
            -I"${PP}/include" \
            -I"${UI}/include" \
            -I"${MEDIA}/include" \
            -I"${ADDONS}/include" \
            -I"${EVO}/include" \
            -I"${EVO}" \
            -idirafter /opt/ps5-payload-sdk/target/user/homebrew/include \
            -c "${src}" -o "${obj}"
    fi
    OBJS+=("${obj}")
done

$CXX -coverage ${SAN_FLAGS} "${OBJS[@]}" -pthread -lm "${ZLIB_LINK}" -o "${OUT}/test_runner"

echo "==> Running Test Suite..."
"${OUT}/test_runner"

echo "==> Generating Code Coverage Summary..."
cd "${OUT}"
gcov -b *.o > "${COV_OUT}/gcov_summary.txt" 2>&1 || true
cp -f *.gcov "${COV_OUT}/" 2>/dev/null || true
cd "${REPO_ROOT}"

if [ -f "${COV_OUT}/gcov_summary.txt" ]; then
    cat "${COV_OUT}/gcov_summary.txt"
fi

if command -v lcov &>/dev/null; then
    lcov --capture --directory "${OUT}" --output-file "${COV_OUT}/coverage.info" --rc lcov_branch_coverage=1 || true
fi

if [ -f "${REPO_ROOT}/scripts/gen-sonar-commands.py" ]; then
    python3 "${REPO_ROOT}/scripts/gen-sonar-commands.py"
fi

echo "==> All Tests and Coverage Generated Successfully!"
