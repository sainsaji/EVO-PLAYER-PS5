PS5_HOST ?= ps5
PS5_PORT ?= 9021

ifdef PS5_PAYLOAD_SDK
    include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
else
    $(error PS5_PAYLOAD_SDK is undefined)
endif

ELF := PS5MediaPlayerPRO.elf

# Progressive 4K product stages: 0=SAFE 1=G_VO 2=G_V8 3=G_AUDIO 4=H_FULL
# Default 4 after G-H stage ladder PASS (2026-07-21). Rollback: STAGE=0
STAGE ?= 4

EVO_VERSION := $(shell tr -d '[:space:]' < VERSION)

EXTRA_CFLAGS ?=

CXXFLAGS := -Wall -g -O2 -std=c++17 $(EXTRA_CFLAGS) \
    -DEVO_PLAYER_VERSION=\"$(EVO_VERSION)\" \
    -DEVO_TARGET_PS5=1 \
    -Icore/include \
    -Iinclude \
    -Ipp/include \
    -Iui/include \
    -Iui_rml/include \
    -Iui_kit/include \
    -Imedia/include \
    -Iaddons/include \
    -I$(PS5_PAYLOAD_SDK)/target/user/homebrew/include/SDL2 \
    -I$(PS5_PAYLOAD_SDK)/target/user/homebrew/include \
    -I$(PS5_PAYLOAD_SDK)/target/user/homebrew/include/freetype2 \
    -DPP_4K_PRODUCT_STAGE=$(STAGE)

CFLAGS := -Wall -g -O2 $(EXTRA_CFLAGS) \
    -DEVO_PLAYER_VERSION=\"$(EVO_VERSION)\" \
    -DEVO_TARGET_PS5=1 \
    -Icore/include \
    -Iinclude \
    -Ipp/include \
    -Iui/include \
    -Iui_rml/include \
    -Imedia/include \
    -Iaddons/include \
    -I$(PS5_PAYLOAD_SDK)/target/user/homebrew/include/SDL2 \
    -I$(PS5_PAYLOAD_SDK)/target/user/homebrew/include \
    -DPP_4K_PRODUCT_STAGE=$(STAGE)

LIBS := \
    $(PS5_PAYLOAD_SDK)/target/user/homebrew/lib/librmlui.a \
    $(PS5_PAYLOAD_SDK)/target/user/homebrew/lib/libfreetype.a \
    $(PS5_PAYLOAD_SDK)/target/user/homebrew/lib/libharfbuzz.a \
    $(PS5_PAYLOAD_SDK)/target/user/homebrew/lib/libpng16.a \
    $(PS5_PAYLOAD_SDK)/target/user/homebrew/lib/libz.a \
    $(PS5_PAYLOAD_SDK)/target/user/homebrew/lib/libbz2.a \
    $(PS5_PAYLOAD_SDK)/target/user/homebrew/lib/liblzma.a \
    $(PS5_PAYLOAD_SDK)/target/user/homebrew/lib/libzstd.a \
    $(PS5_PAYLOAD_SDK)/target/user/homebrew/lib/libSDL2.a \
    $(PS5_PAYLOAD_SDK)/target/user/homebrew/lib/libavformat.a \
    $(PS5_PAYLOAD_SDK)/target/user/homebrew/lib/libavcodec.a \
    $(PS5_PAYLOAD_SDK)/target/user/homebrew/lib/libswresample.a \
    $(PS5_PAYLOAD_SDK)/target/user/homebrew/lib/libavutil.a \
    $(PS5_PAYLOAD_SDK)/target/user/homebrew/lib/libswscale.a \
    $(PS5_PAYLOAD_SDK)/target/user/homebrew/lib/libdav1d.a \
    $(PS5_PAYLOAD_SDK)/target/user/homebrew/lib/libsmb2.a \
    -lssl \
    -lcrypto \
    $(PS5_PAYLOAD_SDK)/target/user/homebrew/lib/libxml2.a \
    $(PS5_PAYLOAD_SDK)/target/user/homebrew/lib/libiconv.a \
    -lSceNotification \
    -lSceSystemService \
    -lSceUserService \
    -lScePad \
    -lSceAudioOut \
    -lSceVideoOut \
    -lSceKeyboard \
    -lSceImeDialog \
    -lc++ -lc++abi -lpthread

# GL-4 (#80) Stage 3: the CPU YUV->BGRA converters (pp_converter[_parallel
# |_fused], pp_compute_pipeline) and the tiled VideoOut blit (tile_copy) are
# gone - the video goes up as R8/RG8 planes + a GLSL shader.
# GL-6 (#82): the hand-rolled sceAgc present/geo/OSD path (pp_agc*) and the
# sceVideoOut buffer manager (pp_videoout) are deleted - ps5-opengl owns
# sceAgc + sceVideoOut for the whole session (evo_gl_context_device.cpp).
PP_SRCS := \
    pp/src/pp_audio_clock.c \
    pp/src/pp_stage_breadcrumb.c \
    pp/src/pp_clock.c \
    pp/src/pp_playback.c \
    pp/src/evo_theme.c \
    pp/src/evo_ui.c

UI_SRCS := \
    ui/src/evo_nav.c \
    ui/src/evo_focus.c \
    ui/src/evo_input.c \
    ui/src/evo_media_remote.c \
    ui/src/evo_feedback.c \
    ui/src/evo_layout.c \
    ui/src/evo_keyboard.c \
    ui/src/qrcodegen.c

MEDIA_SRCS := \
    media/src/evo_audio_dsp.c \
    media/src/evo_anime_detect.c \
    media/src/prospero_thumbnail.c \
    media/src/evo_textreader.c \
    media/src/evo_direct_mem.c \
    media/src/evo_stream_io.c \
    media/src/evo_smb_io.c \
    media/src/evo_playlist_sniff.c \
    media/src/evo_parallel_io.c \
    media/src/evo_packet_queue.c \
    media/src/evo_audio_resample.c \
    media/src/evo_audio_gain.c \
    media/src/evo_audio_out.c \
    media/src/evo_controller_speaker.c \
    media/src/evo_subtitle.c \
    media/src/evo_charset.c \
    media/src/evo_langname.c \
    media/src/evo_langpref.c \
    media/src/evo_subsync.c \
    media/src/evo_hw.c \
    media/src/evo_perf_monitor.c \
    media/src/evo_demux.c \
    media/src/evo_vdec_ffmpeg.c \
    media/src/evo_dovi.c \
    media/src/evo_deint.c \
    media/src/evo_adec_native.c \
    media/src/evo_vdec_native.c \
    media/src/evo_hevc_au.c \
    media/src/evo_sweep.c \
    media/src/evo_speaker_cal.c \
    media/src/evo_playback.c \
    src/evo_toast.c \
    src/evo_recent.c \
    src/evo_favorites.c \
    src/evo_data_path.c \
    src/evo_readdir.c \
    src/evo_boot_log.c \
    src/evo_prev_run.c \
    src/evo_ntfs.c \
    src/generated/evo_ntfs_helper_elf.c \
    src/generated/evo_elevate_helper_elf.c \
    src/generated/evo_pkg_install_helper_elf.c \
    src/evo_elfldr.c \
    src/evo_browser_bps5.c \
    src/evo_elf_loader.c \
    src/evo_webkit_imports.c \
    src/evo_webkit_shims.c \
    src/evo_webkit_memory.c \
    src/evo_web_host.c \
    src/evo_web_url.c \
    src/evo_error.c \
    src/evo_log_server.c \
    src/evo_stats.c \
    src/evo_crash_note.c \
    src/evo_usb_remote.c \
    src/evo_iobench.c \
    src/evo_pt_probe.c \
    src/evo_cast_receiver.c \
    src/evo_webui.c \
    src/evo_jailbreak.c

# Lua 5.4.7 (MIT), unchanged, for plugins (#397). Only the core and the safe
# libraries; io/os/package/debug are left out on purpose. evo_lua_user.h pins
# the decimal point so Lua needs no localeconv (a new libc import).
LUA_SRCS := $(addprefix addons/src/lua/, lapi.c lcode.c lctype.c ldebug.c ldo.c \
    ldump.c lfunc.c lgc.c llex.c lmem.c lobject.c lopcodes.c lparser.c lstate.c \
    lstring.c ltable.c ltm.c lundump.c lvm.c lzio.c lauxlib.c lbaselib.c \
    lcorolib.c lmathlib.c lstrlib.c ltablib.c lutf8lib.c)
$(LUA_SRCS:.c=.o): CFLAGS += -w -include addons/src/lua/evo_lua_user.h

ADDON_SRCS := \
    addons/src/cJSON.c \
    addons/src/evo_net.c \
    addons/src/evo_http_avio.c \
    addons/src/evo_updater.c \
    addons/src/addon_emby.c \
    addons/src/evo_provider_mgr.c \
    addons/src/evo_provider_bundle.c \
    addons/src/evo_hls_variants.c \
    addons/src/provider_iptv.c \
    addons/src/provider_xtream.c \
    addons/src/xtream_epg.c \
    addons/src/provider_emby.c \
    addons/src/provider_jellyfin.c \
    addons/src/provider_plex.c \
    addons/src/provider_nuvio.c \
    addons/src/provider_stremio.c \
    addons/src/evo_online_subs.c \
    addons/src/evo_websub.c \
    addons/src/evo_websub_store.c \
    addons/src/evo_stremio_account.c \
    addons/src/evo_yt_link.c \
    addons/src/evo_ytjs_blob.c \
    addons/src/quickjs-amalgam.c \
    addons/src/evo_plugin_manifest.c \
    addons/src/evo_plugin_lua.c \
    addons/src/evo_plugin_host.c \
    addons/src/evo_plugin_glue.c \
    addons/src/evo_plugin_events.c \
    addons/src/evo_plugin_skip.c \
    addons/src/evo_plugin_subs.c \
    addons/src/evo_plugin_source.c \
    addons/src/evo_plugin_playback.c \
    addons/src/evo_plugin_market.c \
    addons/src/evo_plugin_meta.c \
    addons/src/evo_plugin_theme.c \
    addons/src/evo_plugin_audio.c \
    $(LUA_SRCS)

# QuickJS-NG v0.17.0 amalgamation (MIT), unchanged: third-party code, so no
# -Wall noise. Runs yt-dlp's YouTube challenge solver (evo_yt_link.c).
addons/src/quickjs-amalgam.o: CFLAGS += -w

# The bare-metal AGC device context and its 100% GPU RmlUi render interface
# are the only device render path - the AGC runtime owns sceAgc and
# sceVideoOut outright. The OpenGL path, the ps5-opengl submodule and the
# --gl / --gl-smoke / --gl-hdr-probe build modes were removed. This is off
# only for the host compile check, which has no graphics at all.
AGC_DEVICE ?= 1
ifeq ($(AGC_DEVICE),1)
    MEDIA_SRCS += \
        media/src/evo_agc_transient_ring.c \
        media/src/evo_agc_writer.c \
        media/src/evo_agc_shader_header.c \
        media/src/evo_agc_runtime.c
    # EVO_AGC_HAVE_VIDEO_PIPES: the four video pipelines are converted to .pipe
    # and compiled by tools/build_agc_pipes.py, so the video present path is
    # live. Drop it to bring the runtime up with the UI pipeline only.
    CFLAGS   += -DEVO_AGC_DEVICE=1 -DEVO_AGC_HAVE_VIDEO_PIPES=1 -Ishaders/agc
    CXXFLAGS += -DEVO_AGC_DEVICE=1 -DEVO_AGC_HAVE_VIDEO_PIPES=1 -Ishaders/agc
endif

C_SRCS := $(PP_SRCS) $(UI_SRCS) $(MEDIA_SRCS) $(ADDON_SRCS)
C_OBJS := $(C_SRCS:.c=.o)

# #237: PS5_Vulkan's GPU broker (owner side), vendored in gpu_broker/. EVO, the
# app, submits GPU work for the browser engine's processes (payloads cannot).
# compat/ stands in for the few Mesa util headers radv_ps5_platform.c uses.
# The transport is BrowserPS5's packet_io_tcp.c (TCP + named shared memory, in
# place of the broker's socketpair + SCM_RIGHTS packet_io.c): its clients are
# BrowserPS5's WebProcess payloads (src/evo_browser_bps5.c).
GPUB_OBJS :=
ifeq ($(AGC_DEVICE),1)
    GPUB_OBJS := gpu_broker/packet_io_tcp.o gpu_broker/radv_ps5_platform.o \
                 gpu_broker/server.o gpu_broker/evo_gpu_broker.o
endif
GPUB_INC := -Igpu_broker -Igpu_broker/compat

gpu_broker/%.o: gpu_broker/%.c
	$(CCACHE) $(CC) $(CFLAGS) $(GPUB_INC) $(DEPFLAGS) -c -o $@ $<

gpu_broker/%.o: gpu_broker/%.cpp
	$(CCACHE) $(CXX) $(CXXFLAGS) $(GPUB_INC) $(DEPFLAGS) -c -o $@ $<

CORE_SRCS := \
    main.cpp \
    core/src/Application.cpp \
    core/src/Bridge.cpp \
    core/src/services/SettingsService.cpp \
    core/src/services/MediaMetadataService.cpp \
    core/src/services/ReleaseName.cpp \
    core/src/services/CoverArtService.cpp \
    core/src/services/SoundEffectEngine.cpp \
    core/src/services/SurroundTestService.cpp \
    core/src/services/SpeakerCalibrationService.cpp \
    core/src/services/FtpClient.cpp \
    core/src/services/NetArtSidecar.cpp \
    core/src/services/NetArtCache.cpp \
    core/src/services/NetArtFetcher.cpp \
    core/src/services/SmbClient.cpp \
    core/src/services/NetworkStorageService.cpp \
    core/src/services/FileSystemBrowser.cpp \
    core/src/services/FileTransferService.cpp \
    core/src/services/CastService.cpp \
    core/src/services/PhoneRemote.cpp \
    core/src/services/PlaybackController.cpp \
    core/src/audio/iec61937.cpp \
    core/src/audio/bitstream.cpp \
    core/src/audio/evo_pt.cpp \
    core/src/screens/ScreenManager.cpp \
    core/src/screens/LaunchScreen.cpp \
    core/src/screens/BrowserScreen.cpp \
    core/src/screens/PlayerScreen.cpp \
    core/src/screens/SettingsScreen.cpp \
    core/src/screens/SubtitlePickerScreen.cpp \
    core/src/screens/AudioTrackPickerScreen.cpp \
    core/src/screens/ChapterPickerScreen.cpp \
    core/src/screens/PlayerMenuScreen.cpp \
    core/src/screens/PluginMarketScreen.cpp \
    core/src/screens/PluginOptionsScreen.cpp \
    core/src/screens/SubtitleFileScreen.cpp \
    core/src/screens/TextReaderScreen.cpp \
    core/src/screens/MediaInfoScreen.cpp \
    core/src/screens/SurroundTestScreen.cpp \
    core/src/screens/DeveloperToolsScreen.cpp \
    core/src/screens/EmbyScreen.cpp \
    core/src/screens/ProviderHostScreen.cpp \
    core/src/screens/RecentFilesScreen.cpp \
    core/src/screens/FavoritesScreen.cpp \
    core/src/screens/AboutSupportScreen.cpp \
    core/src/screens/SafeToCloseScreen.cpp \
    core/src/screens/ChangelogScreen.cpp \
    core/src/screens/ImageViewerScreen.cpp \
    core/src/screens/WebScreens.cpp \
    core/src/screens/ModalDialogScreen.cpp \
    core/src/screens/StatefulScreen.cpp

CORE_OBJS := $(CORE_SRCS:.cpp=.o)

RMLUI_SRCS := \
    ui_rml/src/evo_rmlui_render.cpp \
    ui_rml/src/evo_rmlui_system.cpp \
    ui_rml/src/evo_rmlui_app.cpp \
    ui_rml/src/evo_rmlui_bridge.cpp \
    ui_rml/src/evo_rmlui_fileinterface.cpp \
    ui_rml/src/evo_rmlui_bundle.cpp \
    ui_rml/src/evo_rmlui_bundle_data.cpp \
    ui_rml/src/evo_rmlui_provider.cpp \
    ui_rml/src/evo_rmlui_provider_art.cpp \
    ui_rml/src/evo_rmlui_devstate.cpp

ifeq ($(AGC_DEVICE),1)
    RMLUI_SRCS += ui_rml/src/evo_rmlui_render_agc.cpp
endif

RMLUI_OBJS := $(RMLUI_SRCS:.cpp=.o)

# ps5-homebrew-ui (third_party/ps5-homebrew-ui): the UI kit EVO's own screens
# are moving to. Only the parts that build a DrawList are compiled - the kit's
# OpenGL backend (gfx/gl_*, renderer, canvas, backdrop), its platform layer and
# the music player (needs stb_vorbis) are not; ui_kit/src/hui_agc_batch.cpp
# draws the lists through sceAgc instead. The kit is C++20; its objects land
# under ui_kit/obj so the vendored tree stays untouched.
HUI_ROOT := ../../third_party/ps5-homebrew-ui
HUI_SRCS := \
    gfx/draw_list.cpp gfx/font.cpp gfx/triangulate.cpp \
    $(patsubst $(HUI_ROOT)/src/%,%,$(wildcard $(HUI_ROOT)/src/ui/*.cpp)) \
    $(patsubst $(HUI_ROOT)/src/%,%,$(wildcard $(HUI_ROOT)/src/ui/components/*.cpp)) \
    $(patsubst $(HUI_ROOT)/src/%,%,$(wildcard $(HUI_ROOT)/src/core/*.cpp)) \
    audio/cues.cpp audio/mixer.cpp audio/wav.cpp
HUI_OBJS := $(addprefix ui_kit/obj/hui/,$(HUI_SRCS:.cpp=.o))

UI_KIT_SRCS :=
ifeq ($(AGC_DEVICE),1)
    UI_KIT_SRCS += ui_kit/src/hui_agc_batch.cpp ui_kit/src/evo_hui_app.cpp \
                   ui_kit/src/evo_hui_screens.cpp ui_kit/src/evo_hui_browser.cpp \
                   ui_kit/src/evo_hui_settings.cpp \
                   ui_kit/src/evo_hui_settings_preview.cpp \
                   ui_kit/src/evo_hui_osd.cpp \
                   ui_kit/src/evo_hui_modals.cpp \
                   ui_kit/src/evo_hui_misc.cpp \
                   ui_kit/src/evo_hui_extra.cpp \
                   ui_kit/src/evo_hui_surround.cpp \
                   ui_kit/src/evo_hui_provider.cpp \
                   ui_kit/src/evo_hui_complex.cpp \
                   ui_kit/src/evo_hui_web.cpp
    # #237: Prospero Browser's app and kit UI, copied (browser/), on EVO's engine.
    UI_KIT_SRCS += browser/browser/browser_app.cpp browser/browser/tab_manager.cpp \
                   browser/browser/page_view.cpp browser/browser/bookmarks.cpp \
                   browser/browser/history.cpp browser/browser/browser_settings.cpp \
                   browser/browser/navigation.cpp browser/browser/virtual_cursor.cpp \
                   browser/web/html_document.cpp browser/web/css_engine.cpp \
                   browser/ui/browser_ui.cpp \
                   browser/evo_page_engine.cpp browser/evo_shims.cpp
endif
UI_KIT_OBJS := $(UI_KIT_SRCS:.cpp=.o)

HUI_CXXFLAGS := $(filter-out -std=c++17,$(CXXFLAGS)) -std=c++20 \
    -I$(HUI_ROOT)/src -I$(HUI_ROOT) -Iui_kit/include

ui_kit/obj/hui/%.o: $(HUI_ROOT)/src/%.cpp
	@mkdir -p $(dir $@)
	$(CCACHE) $(CXX) $(HUI_CXXFLAGS) $(DEPFLAGS) -c -o $@ $<

ui_kit/src/%.o: ui_kit/src/%.cpp
	$(CCACHE) $(CXX) $(HUI_CXXFLAGS) $(DEPFLAGS) -c -o $@ $<

# -Ibrowser: the copies include "platform/ps5/webkit_dialog.hpp" (EVO's
# stand-in there) next to the kit's own platform/ps5/system.hpp.
browser/%.o: browser/%.cpp
	$(CCACHE) $(CXX) $(HUI_CXXFLAGS) -Ibrowser $(DEPFLAGS) -c -o $@ $<

# -MMD -MP: emit a .d next to each .o listing its header prerequisites, so an
# object rebuilds when a header it includes changes. Without this, editing e.g.
# a shared ABI header left stale .o files linked against the old ABI (#28, cost
# real hardware cycles). package-app.sh's app-cflags.stamp only force-cleans on
# a *flag* change, not a header edit.
DEPFLAGS := -MMD -MP
ALL_DEPS := $(GPUB_OBJS:.o=.d) $(C_OBJS:.o=.d) $(RMLUI_OBJS:.o=.d) $(CORE_OBJS:.o=.d) $(HUI_OBJS:.o=.d) $(UI_KIT_OBJS:.o=.d)

# CCACHE=ccache (set by scripts/package-app.sh and build-evoplayer.sh) caches each
# object by its preprocessed source + flags, so switching between the payload
# compile check and the app-module build, or between --usb-remote and release,
# does not recompile unchanged files. Empty = compile directly.
CCACHE ?=

%.o: %.c
	$(CCACHE) $(CC) $(CFLAGS) $(DEPFLAGS) -c -o $@ $<

%.o: %.cpp
	$(CCACHE) $(CXX) $(CXXFLAGS) $(DEPFLAGS) -c -o $@ $<

all: $(ELF)

-include $(ALL_DEPS)

# -----------------------------------------------------------------------------
# App-module packaging hooks (Phase 1b - docs/evo-pro/phase-1b-app-module.md).
# scripts/package-app.sh compiles the object set with the native-app toolchain
# (prospero-clang18: -femulated-tls -fno-plt -fno-stack-protector) and does its
# own link/convert/sign, so it needs the objects without the SDK-crt link.
#   objects        build every .o, no ELF
#   print-objects  emit the object paths (relative to this dir), space-separated
# -----------------------------------------------------------------------------
.PHONY: objects print-objects
objects: $(GPUB_OBJS) $(C_OBJS) $(RMLUI_OBJS) $(CORE_OBJS) $(HUI_OBJS) $(UI_KIT_OBJS)

print-objects:
	@echo $(GPUB_OBJS) $(C_OBJS) $(RMLUI_OBJS) $(CORE_OBJS) $(HUI_OBJS) $(UI_KIT_OBJS)

$(ELF): $(GPUB_OBJS) $(C_OBJS) $(RMLUI_OBJS) $(CORE_OBJS) $(HUI_OBJS) $(UI_KIT_OBJS)
	$(CXX) $(CFLAGS) -o $@ $^ $(LIBS)
	@echo "STAGE=$(STAGE)"
	@sha256sum $@
	@ls -la $@

clean:
	rm -f $(ELF) $(GPUB_OBJS) $(C_OBJS) $(RMLUI_OBJS) $(CORE_OBJS) $(HUI_OBJS) $(UI_KIT_OBJS) $(ALL_DEPS)
	rm -rf artifacts/4k_stages ui_kit/obj
