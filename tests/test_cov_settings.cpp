/*
 * tests/test_cov_settings.cpp - the labels the Settings screen shows for each
 * choice (SettingsService::get*Name), the clamping setters, the cast port and
 * name rules, and loading with no settings file.
 *
 * The cast receiver is never switched on here: setCastReceiverEnabled(true)
 * would start SSDP, which multicasts on the network.
 */

#include "evo/services/SettingsService.hpp"
#include "evo/Common.hpp"
#include "evo_data_path.h"

#include <cstdio>
#include <cstring>
#include <string>

extern "C" {
    extern int g_tests_run;
    extern int g_tests_passed;
    extern int g_tests_failed;
}

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

using namespace evo;

static bool same(const char *a, const char *b) { return a && b && std::strcmp(a, b) == 0; }

static void cs_labels(void)
{
    SettingsService s;
    TEST_START("Settings: labels for every choice");
    TEST_ASSERT(same(s.getViewModeName(ViewMode::Fit), "FIT") && same(s.getViewModeName(ViewMode::Fill), "FILL") &&
                same(s.getViewModeName(ViewMode::Stretch), "STRETCH") &&
                same(s.getViewModeName(static_cast<ViewMode>(99)), "FIT"), "view mode");
    TEST_ASSERT(same(s.getDecoderPreferenceBadge(DecoderPreference::Auto), "AUTO") &&
                same(s.getDecoderPreferenceBadge(DecoderPreference::NativeHardware), "HARDWARE (sceVideodec2)") &&
                same(s.getDecoderPreferenceBadge(DecoderPreference::FFmpegSoftware), "SOFTWARE (FFmpeg)") &&
                same(s.getDecoderPreferenceBadge(static_cast<DecoderPreference>(99)), "AUTO"), "decoder");
    TEST_ASSERT(same(s.getUpscalerName(Upscaler::Sharp), "SHARP") && same(s.getUpscalerName(Upscaler::AI), "AI") &&
                same(s.getUpscalerName(Upscaler::Off), "OFF"), "upscaler");
    TEST_ASSERT(same(s.getAiNetworkName(AiNetwork::Standard), "STANDARD") && same(s.getAiNetworkName(AiNetwork::Large), "LARGE") &&
                same(s.getAiNetworkName(AiNetwork::Maximum), "MAXIMUM (PRO)") &&
                same(s.getAiNetworkName(AiNetwork::Live), "LIVE ACTION") && same(s.getAiNetworkName(AiNetwork::Auto), "AUTO"), "ai network");
    TEST_ASSERT(same(s.getMotionSmoothingName(MotionSmoothing::Low), "LOW") &&
                same(s.getMotionSmoothingName(MotionSmoothing::High), "HIGH") &&
                same(s.getMotionSmoothingName(MotionSmoothing::Off), "OFF"), "motion smoothing");
    TEST_ASSERT(same(s.getDeepBlacksName(DeepBlacks::Low), "LOW") && same(s.getDeepBlacksName(DeepBlacks::High), "HIGH") &&
                same(s.getDeepBlacksName(DeepBlacks::Off), "OFF"), "deep blacks");
    TEST_ASSERT(same(s.getHdrOutputModeName(HdrOutputMode::Off), "OFF (TONE-MAP TO SDR)") &&
                same(s.getHdrOutputModeName(HdrOutputMode::Auto), "AUTO (MATCH CONTENT)"), "hdr output");
    TEST_ASSERT(same(s.getHdrPeakName(HdrPeak::Nits800), "800 NITS") && same(s.getHdrPeakName(HdrPeak::Nits1000), "1000 NITS") &&
                same(s.getHdrPeakName(HdrPeak::Nits1500), "1500 NITS") && same(s.getHdrPeakName(HdrPeak::Nits2000), "2000 NITS") &&
                same(s.getHdrPeakName(HdrPeak::Nits3000), "3000 NITS") && same(s.getHdrPeakName(HdrPeak::Off), "OFF (TV DECIDES)"), "hdr peak");
    TEST_ASSERT(same(s.getPreferredLanguageName(PreferredLanguage::Italian), "ITALIANO") &&
                same(s.getPreferredLanguageName(PreferredLanguage::English), "ENGLISH") &&
                same(s.getPreferredLanguageName(PreferredLanguage::Spanish), "ESPA\xC3\x91OL") &&
                same(s.getPreferredLanguageName(PreferredLanguage::French), "FRAN\xC3\x87" "AIS") &&
                same(s.getPreferredLanguageName(PreferredLanguage::German), "DEUTSCH") &&
                same(s.getPreferredLanguageName(PreferredLanguage::Portuguese), "PORTUGU\xC3\x8AS") &&
                same(s.getPreferredLanguageName(PreferredLanguage::Japanese), "JAPANESE") &&
                same(s.getPreferredLanguageName(PreferredLanguage::Auto), "AUTO"), "language");
    TEST_ASSERT(same(s.getAudioOutputChannelsName(AudioOutputChannels::Stereo), "STEREO (2.0)") &&
                same(s.getAudioOutputChannelsName(AudioOutputChannels::Auto), "AUTO"), "channels");
    TEST_ASSERT(same(s.getNetworkBufferName(NetworkBuffer::Min1), "1 MIN") && same(s.getNetworkBufferName(NetworkBuffer::Min2), "2 MIN") &&
                same(s.getNetworkBufferName(NetworkBuffer::Min5), "5 MIN") &&
                same(s.getNetworkBufferName(NetworkBuffer::Sec30), "30 SEC"), "network buffer");
    TEST_ASSERT(same(s.getSkipSegmentsName(SkipSegments::Off), "OFF") && same(s.getSkipSegmentsName(SkipSegments::Auto), "AUTO") &&
                same(s.getSkipSegmentsName(SkipSegments::Ask), "ASK"), "skip segments");
    TEST_ASSERT(same(s.getVolumeBoostName(VolumeBoost::Plus50), "+50%") && same(s.getVolumeBoostName(VolumeBoost::Plus100), "+100%") &&
                same(s.getVolumeBoostName(VolumeBoost::Plus200), "+200%") && same(s.getVolumeBoostName(VolumeBoost::Plus300), "+300%") &&
                same(s.getVolumeBoostName(VolumeBoost::Off), "OFF"), "volume boost");
    TEST_ASSERT(same(s.getRefreshRateModeName(RefreshRateMode::Off), "OFF") &&
                same(s.getRefreshRateModeName(RefreshRateMode::Always), "AUTO (ALWAYS 120 HZ)") &&
                same(s.getRefreshRateModeName(RefreshRateMode::PlaybackOnly), "PLAYBACK ONLY") &&
                same(s.getRefreshRateModeName(static_cast<RefreshRateMode>(99)), "OFF"), "refresh rate");
    TEST_PASS();
}

static void cs_setters(void)
{
    TEST_START("Settings: clamps, cast port and name, no file");
    const char *path = evo_data_path("evo_player_settings.cfg");
    char keep[512];
    std::snprintf(keep, sizeof keep, "%s.cov-keep", path);
    std::rename(path, keep);                       /* put back at the end */

    SettingsService s;
    s.setAudioDelayMs(-999);
    TEST_ASSERT(s.getAudioDelayMs() == -500, "low clamp");
    s.setAudioDelayMs(999);
    TEST_ASSERT(s.getAudioDelayMs() == 500, "high clamp");
    s.setAudioDelayMs(123);
    TEST_ASSERT(s.getAudioDelayMs() == 100, "50 ms steps");

    int port = s.getCastPort();
    s.setCastPort(80);
    s.setCastPort(70000);
    TEST_ASSERT(s.getCastPort() == port, "out-of-range ports ignored");
    s.setCastPort(9123);
    TEST_ASSERT(s.getCastPort() == 9123, "port set");
    std::string name = s.getCastDeviceName();
    s.setCastDeviceName("");
    TEST_ASSERT(s.getCastDeviceName() == name, "empty name ignored");
    s.setCastDeviceName("Living Room");
    TEST_ASSERT(s.getCastDeviceName() == "Living Room", "name set");
    s.setCastReceiverEnabled(s.isCastReceiverEnabled());    /* unchanged: nothing starts */

    SettingsService r;
    /* The port is in the settings file; the device name is not (nothing renames it today). */
    TEST_ASSERT(r.loadSettings() && r.getCastPort() == 9123, "port saved by the setter");

    std::remove(path);
    SettingsService none;
    TEST_ASSERT(!none.loadSettings(), "no file: defaults stand");

    std::rename(keep, path);
    TEST_PASS();
}

extern "C" void test_cov_settings(void)
{
    cs_labels();
    cs_setters();
}
