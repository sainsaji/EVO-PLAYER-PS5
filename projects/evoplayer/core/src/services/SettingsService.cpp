#include "evo/services/SettingsService.hpp"
#include "evo_cast_receiver.h"
#include "evo_browser_engine.h"
#include "evo_boot_log.h"
#include "evo_data_path.h"
#include "evo_theme.h"
#include "evo_toast.h"
#include "evo_feedback.h"
#include "evo_keyboard.h"
#include "evo_rmlui_bridge.h"
#include "evo_subtitle.h"
#include "evo_vdec.h"
#include "evo_langpref.h"

#include <cerrno>
#include <cstdio>
#include <cstring>

namespace evo {

SettingsService::SettingsService() {
    m_themeName = "EVO Dark";
}

const char* SettingsService::getViewModeName(ViewMode mode) const {
    switch (mode) {
        case ViewMode::Fit:     return "FIT";
        case ViewMode::Fill:    return "FILL";
        case ViewMode::Stretch: return "STRETCH";
        default:                return "FIT";
    }
}

const char* SettingsService::getDecoderPreferenceBadge(DecoderPreference preference) const {
    switch (preference) {
        case DecoderPreference::Auto:           return "AUTO";
        case DecoderPreference::NativeHardware: return "HARDWARE (sceVideodec2)";
        case DecoderPreference::FFmpegSoftware: return "SOFTWARE (FFmpeg)";
        default:                                return "AUTO";
    }
}

const char* SettingsService::getUpscalerName(Upscaler upscaler) const {
    switch (upscaler) {
        case Upscaler::Sharp: return "SHARP";
        case Upscaler::AI:    return "AI";
        case Upscaler::Auto:  return "AUTO";
        case Upscaler::Off:
        default:              return "OFF";
    }
}

const char* SettingsService::getAiNetworkName(AiNetwork network) const {
    switch (network) {
        case AiNetwork::Standard: return "STANDARD";
        case AiNetwork::Large:    return "LARGE";
        case AiNetwork::Maximum:  return "MAXIMUM (PRO)";
        case AiNetwork::Live:     return "LIVE ACTION";
        case AiNetwork::MaximumPlus: return "MAXIMUM+ (ANIME)";
        case AiNetwork::Auto:
        default:                  return "AUTO";
    }
}

const char* SettingsService::getMotionSmoothingName(MotionSmoothing smoothing) const {
    switch (smoothing) {
        case MotionSmoothing::Low:  return "LOW";
        case MotionSmoothing::High: return "HIGH";
        case MotionSmoothing::Off:
        default:                    return "OFF";
    }
}

const char* SettingsService::getDeepBlacksName(DeepBlacks mode) const {
    switch (mode) {
        case DeepBlacks::Low:  return "LOW";
        case DeepBlacks::High: return "HIGH";
        case DeepBlacks::Off:
        default:               return "OFF";
    }
}

const char* SettingsService::getHdrOutputModeName(HdrOutputMode mode) const {
    switch (mode) {
        case HdrOutputMode::Off:  return "OFF (TONE-MAP TO SDR)";
        case HdrOutputMode::Auto:
        default:                  return "AUTO (MATCH CONTENT)";
    }
}

const char* SettingsService::getHdrPeakName(HdrPeak peak) const {
    switch (peak) {
        case HdrPeak::Nits800:  return "800 NITS";
        case HdrPeak::Nits1000: return "1000 NITS";
        case HdrPeak::Nits1500: return "1500 NITS";
        case HdrPeak::Nits2000: return "2000 NITS";
        case HdrPeak::Nits3000: return "3000 NITS";
        case HdrPeak::Off:
        default:                return "OFF (TV DECIDES)";
    }
}

const char* SettingsService::getPreferredLanguageName(PreferredLanguage lang) const {
    switch (lang) {
        case PreferredLanguage::Italian:    return "ITALIANO";
        case PreferredLanguage::English:    return "ENGLISH";
        case PreferredLanguage::Spanish:    return "ESPAÑOL";
        case PreferredLanguage::French:     return "FRANÇAIS";
        case PreferredLanguage::German:     return "DEUTSCH";
        case PreferredLanguage::Portuguese: return "PORTUGUÊS";
        case PreferredLanguage::Japanese:   return "JAPANESE";
        case PreferredLanguage::Auto:
        default:                            return "AUTO";
    }
}

void SettingsService::setAudioLanguage(PreferredLanguage lang) {
    m_audioLanguage = lang;
    evo_langpref_set_audio(getPreferredLanguageCode(lang));
}

void SettingsService::setSubtitleLanguage(PreferredLanguage lang) {
    m_subtitleLanguage = lang;
    evo_langpref_set_subtitle(getPreferredLanguageCode(lang));
}

const char* SettingsService::getAudioOutputChannelsName(AudioOutputChannels channels) const {
    switch (channels) {
        case AudioOutputChannels::Stereo: return "STEREO (2.0)";
        case AudioOutputChannels::Auto:
        default:                          return "AUTO";
    }
}

const char* SettingsService::getNetworkBufferName(NetworkBuffer buffer) const {
    switch (buffer) {
        case NetworkBuffer::Min1: return "1 MIN";
        case NetworkBuffer::Min2: return "2 MIN";
        case NetworkBuffer::Min5: return "5 MIN";
        case NetworkBuffer::Sec30:
        default:                  return "30 SEC";
    }
}

const char* SettingsService::getSkipSegmentsName(SkipSegments mode) const {
    switch (mode) {
        case SkipSegments::Off:  return "OFF";
        case SkipSegments::Auto: return "AUTO";
        case SkipSegments::Ask:
        default:                 return "ASK";
    }
}

const char* SettingsService::getVolumeBoostName(VolumeBoost boost) const {
    switch (boost) {
        case VolumeBoost::Plus50:  return "+50%";
        case VolumeBoost::Plus100: return "+100%";
        case VolumeBoost::Plus200: return "+200%";
        case VolumeBoost::Plus300: return "+300%";
        case VolumeBoost::Off:
        default:                   return "OFF";
    }
}

void SettingsService::setAudioDelayMs(int delayMs) {
    if (delayMs < -500) delayMs = -500;
    else if (delayMs > 500) delayMs = 500;
    m_audioDelayMs = (delayMs / 50) * 50;
}

const char* SettingsService::getRefreshRateModeName(RefreshRateMode mode) const {
    switch (mode) {
        case RefreshRateMode::Off:          return "OFF";
        case RefreshRateMode::Always:       return "AUTO (ALWAYS 120 HZ)";
        case RefreshRateMode::PlaybackOnly: return "PLAYBACK ONLY";
        default:                           return "OFF";
    }
}

void SettingsService::setThemeName(const std::string& themeName) {

    m_themeName = themeName;
    evo_theme_set_by_name(m_themeName.c_str());
    syncThemeToRmlUi();
    evo_feedback_refresh_lightbar();
}

void SettingsService::setSoundFeedbackEnabled(bool enabled) {
    m_soundFeedbackEnabled = enabled;
    evo_feedback_set_sound(enabled ? 1 : 0);
}

void SettingsService::setLightbarFeedbackEnabled(bool enabled) {
    m_lightbarFeedbackEnabled = enabled;
    evo_feedback_set_lightbar(enabled ? 1 : 0);
}

void SettingsService::setKeyboardType(int type) {
    m_keyboardType = type;
    evo_keyboard_set_type(type);
}

/*
 * The secondary caption's look is read by the player through the subtitle
 * engine's globals, next to prospero_subtitle_face, so a change is pushed
 * there as well as remembered here. Out-of-range values are refused rather than
 * clamped: they can only come from a hand-edited or newer settings file.
 */
void SettingsService::setSecondarySubtitlePosition(int position) {
    if (position < PROSPERO_SECONDARY_POS_STACKED || position > PROSPERO_SECONDARY_POS_TOP) return;
    m_secondarySubtitlePosition = position;
    prospero_secondary_position = position;
}

void SettingsService::setSecondarySubtitleColor(int color) {
    if (color < 0 || color >= PROSPERO_SECONDARY_COLORS) return;
    m_secondarySubtitleColor = color;
    prospero_secondary_color = color;
}

void SettingsService::setSecondarySubtitleSize(int size) {
    if (size < 0 || size >= PROSPERO_SUBTITLE_SIZES) return;
    m_secondarySubtitleSize = size;
    prospero_secondary_face = size + 1;
}

void SettingsService::setSecondarySubtitleBackground(int background) {
    if (background < 0 || background >= PROSPERO_SUBTITLE_BACKGROUNDS) return;
    m_secondarySubtitleBackground = background;
    prospero_secondary_background = background;
}

void SettingsService::setSubtitleFontFace(int face) {
    if (face < 0 || face >= PROSPERO_SUBTITLE_STYLES) return;
    m_subtitleFontFace = face;
    prospero_subtitle_style = face;
}

static bool s_webBrowserEnabled = false;

void SettingsService::setWebBrowserEnabled(bool enabled) {
    if (m_webBrowser == enabled) return;
    m_webBrowser = enabled;
    s_webBrowserEnabled = enabled;
    saveSettings();
    if (enabled) {
        evo_browser_engine_boot();
    } else {
        evo_browser_engine_stop();
    }
}

void SettingsService::setCastReceiverEnabled(bool enabled) {
    if (m_castReceiverEnabled == enabled) return;
    m_castReceiverEnabled = enabled;
    saveSettings();
    if (enabled) {
        evo_cast_receiver_start(m_castDeviceName.c_str(), m_castPort);
    } else {
        evo_cast_receiver_stop();
    }
}

void SettingsService::setCastPort(int port) {
    if (port < 1024 || port > 65535) return;
    m_castPort = port;
    saveSettings();
}

void SettingsService::setCastDeviceName(const std::string& name) {
    if (name.empty()) return;
    m_castDeviceName = name;
    evo_cast_receiver_set_friendly_name(name.c_str());
    saveSettings();
}

void SettingsService::setCastNativePlayerEnabled(bool enabled) {
    if (m_castNativePlayerEnabled == enabled) return;
    m_castNativePlayerEnabled = enabled;
    saveSettings();
}

/* #231: the primary caption's look, pushed to the subtitle engine like the
 * secondary's. Size index 0..3 is prospero_subtitle_face 1..4. */
void SettingsService::setSubtitleSize(int size) {
    if (size < 0 || size >= PROSPERO_SUBTITLE_SIZES) return;
    m_subtitleSize = size;
    prospero_subtitle_face = size + 1;
}

void SettingsService::setSubtitleColor(int color) {
    if (color < 0 || color >= PROSPERO_SUBTITLE_COLORS) return;
    m_subtitleColor = color;
    prospero_subtitle_color = color;
}

void SettingsService::setSubtitleLift(int lift) {
    if (lift < 0 || lift >= PROSPERO_SUBTITLE_LIFTS) return;
    m_subtitleLift = lift;
    prospero_subtitle_lift = lift;
}

void SettingsService::setSubtitleBackground(int background) {
    if (background < 0 || background >= PROSPERO_SUBTITLE_BACKGROUNDS) return;
    m_subtitleBackground = background;
    prospero_subtitle_background = background;
}

/* Bumped when a release must reset saved values once on upgrade (see loadSettings). */
static const int kSettingsSchema = 2;

bool SettingsService::saveSettings() {
    const char* filePath = evo_data_path("evo_player_settings.cfg");
    FILE* file = std::fopen(filePath, "w");
    if (!file) {
        EVO_LOGE("settings", "cannot save %s (errno %d)", filePath, errno);
        toast("SETTINGS", "SAVE FAILED");
        return false;
    }

    /* #399: the user's choice, not the theme on screen: a theme plugin that has
     * not loaded yet (or is switched off) shows MIDNIGHT meanwhile, and saving
     * then must not forget the choice. */
    const char* activeTheme = m_themeName.c_str();
    if (!activeTheme[0] || m_themeName == "EVO Dark") {
        activeTheme = evo_theme_name(evo_theme_index());
        if (!activeTheme) activeTheme = "MIDNIGHT";
    }

    std::fprintf(file,
        "%d\n%d\n%d\n%d\n%d\n%d\n%s\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n",
        0, // legacy dummy profile
        m_resumePlaybackEnabled ? 1 : 0,
        static_cast<int>(m_defaultViewMode),
        m_autoSubtitlesEnabled ? 1 : 0,
        m_debugOverlayEnabled ? 1 : 0,
        m_sortFoldersFirst ? 1 : 0,
        activeTheme,
        m_soundFeedbackEnabled ? 1 : 0,
        m_lightbarFeedbackEnabled ? 1 : 0,
        m_subtitleFontFace,
        m_keyboardType,
        static_cast<int>(m_decoderPreference),
        2, // keyboard preference saved with the native-IME default (see loadSettings)
        static_cast<int>(m_upscaler), // line 14 (#103)
        static_cast<int>(m_aiNetwork), // line 15 (#103)
        static_cast<int>(m_refreshRateMode), // line 16 (120 Hz output mode)
        static_cast<int>(m_hdrOutputMode),   // line 17 (HDR10 output)
        m_secondarySubtitlePosition,         // line 18 (#110)
        m_secondarySubtitleColor,            // line 19 (#110)
        m_askStream ? 1 : 0,                 // line 20 (live TV stream picker)
        static_cast<int>(m_audioOutputChannels), // line 21 (#117 stereo downmix)
        static_cast<int>(m_motionSmoothing), // line 22 (#105 motion smoothing)
        static_cast<int>(m_deepBlacks),      // line 23 (#119 deep blacks)
        m_audioPassthroughEnabled ? 1 : 0,   // line 24 (HDMI bitstream passthrough)
        m_matchVideoRate ? 1 : 0,            // line 25 (experimental: match video frame rate)
        static_cast<int>(m_volumeBoost),     // line 26 (#166 volume boost)
        static_cast<int>(m_networkBuffer),   // line 27 (#199 network buffer)
        m_audioDelayMs,                      // line 28 (#170 audio delay ms)
        evo_log_server_saved_port(),         // line 29 (#227 phone & log port)
        kSettingsSchema,                     // line 30 (#233: experimental defaults applied)
        static_cast<int>(m_hdrPeak),         // line 31 (HDR peak mapping)
        static_cast<int>(m_audioLanguage),   // line 32 (preferred audio language)
        static_cast<int>(m_subtitleLanguage), // line 33 (preferred subtitle language)
        m_addonAutoPick ? 1 : 0,             // line 34 (addons: play the best stream at once)
        static_cast<int>(m_skipSegments),    // line 35 (skip intros & credits: Off=0, Ask=1, Auto=2)
        m_webBrowser ? 1 : 0,                // line 36 (experimental: web browser)
        m_subtitleSize,                      // line 37 (#231 subtitle size: 0 small .. 3 extra large)
        m_subtitleColor,                     // line 38 (#231 subtitle colour)
        m_subtitleLift,                      // line 39 (#231 subtitle position)
        m_subtitleBackground,                // line 40 (#231 subtitle background)
        m_stereoUpmixEnabled ? 1 : 0,        // line 41 (stereo 4.0 upmix)
        m_phoneSpeakerEnabled ? 1 : 0,       // line 42 (controller phone audio)
        m_castReceiverEnabled ? 1 : 0,       // line 43 (DIAL phone cast receiver)
        m_castPort,                          // line 44 (DIAL port)
        m_castNativePlayerEnabled ? 1 : 0,   // line 45 (play cast in EVO player instead of WebKit)
        m_secondarySubtitleSize,             // line 46 (secondary subtitle size: 0 small .. 3 extra large)
        m_secondarySubtitleBackground,       // line 47 (secondary subtitle background: 0 box .. 3 none)
        m_autoPlayNext ? 1 : 0,              // line 48 (#267 auto play next)
        m_aiRestoreEnabled ? 1 : 0,          // line 49 (AI RESTORE: Anime4K Restore before the AI upscaler)
        m_startScreen,                       // line 50
        m_homeHero ? 1 : 0,                  // line 51
        m_homeRecent ? 1 : 0,                // line 52
        m_homeShortcut[0],                   // line 53
        m_homeShortcut[1]                    // line 54
    );

    if (std::fclose(file) != 0)
        EVO_LOGE("settings", "writing %s failed (errno %d)", filePath, errno);
    return true;
}

bool SettingsService::loadSettings() {
    const char* filePath = evo_data_path("evo_player_settings.cfg");
    FILE* file = std::fopen(filePath, "r");
    if (!file) {
        evo_log_server_set_port(evo_log_server_saved_port());   /* nothing saved: the default stands */
        return false;
    }

    int rawProfile = 0;
    int rawResume = 1;
    int rawViewMode = 0;
    int rawAutoSubs = 1;
    int rawDebugOverlay = 0;
    int rawSortFolders = 1;
    char themeBuffer[128] = {0};
    int rawSoundFeedback = 1;
    int rawLightbarFeedback = 1;
    int rawSubtitleFace = 1;
    int rawKeyboardType = 0;
    int rawDecoderPref = EVO_VDEC_PREF_AUTO;
    int explicitKeyboardMarker = 0;
    int rawUpscaler = 0;
    int rawAiNetwork = 0;
    int rawRefreshRateMode = 0;
    int rawHdrOutputMode = 0;
    int rawSecondaryPosition = 0;
    int rawSecondaryColor = 0;
    int rawAskStream = 1;
    int rawAudioChannels = 0;
    int rawMotionSmoothing = 0;
    int rawDeepBlacks = 0;
    int rawAudioPassthrough = 0;
    int rawMatchVideoRate = 0;
    int rawVolumeBoost = 0;
    int rawNetworkBuffer = 0;
    int rawAudioDelay = 0;
    int rawLogPort = EVO_LOG_SERVER_PORT;
    int rawSchema = 0;
    int rawHdrPeak = 0;
    int rawAudioLanguage = 0;
    int rawSubtitleLanguage = 0;
    int rawAddonAutoPick = 1;
    int rawSkipSegments = static_cast<int>(SkipSegments::Ask);
    int rawWebBrowser = 0;
    int rawSubtitleSize = 1;
    int rawSubtitleColor = 0;
    int rawSubtitleLift = 0;
    int rawSubtitleBackground = 0;
    int rawStereoUpmix = 0;
    int rawPhoneSpeaker = 0;
    int rawCastEnabled = 1;
    int rawCastPort = EVO_CAST_DEFAULT_PORT;
    int rawCastNativePlayer = 1;
    int rawSecondarySize = 1;
    int rawSecondaryBackground = 0;
    int rawAutoPlayNext = 1;
    int rawAiRestore = 0;
    int rawStartScreen = 0;
    int rawHomeHero = 1;
    int rawHomeRecent = 1;
    int rawShortcut1 = kShortcutProviders;
    int rawShortcut2 = kShortcutAbout;

    int readCount = std::fscanf(file,
        "%d\n%d\n%d\n%d\n%d\n%d\n%127[^\n]\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d",
        &rawProfile,
        &rawResume,
        &rawViewMode,
        &rawAutoSubs,
        &rawDebugOverlay,
        &rawSortFolders,
        themeBuffer,
        &rawSoundFeedback,
        &rawLightbarFeedback,
        &rawSubtitleFace,
        &rawKeyboardType,
        &rawDecoderPref,
        &explicitKeyboardMarker,
        &rawUpscaler,
        &rawAiNetwork,
        &rawRefreshRateMode,
        &rawHdrOutputMode,
        &rawSecondaryPosition,
        &rawSecondaryColor,
        &rawAskStream,
        &rawAudioChannels,
        &rawMotionSmoothing,
        &rawDeepBlacks,
        &rawAudioPassthrough,
        &rawMatchVideoRate,
        &rawVolumeBoost,
        &rawNetworkBuffer,
        &rawAudioDelay,
        &rawLogPort,
        &rawSchema,
        &rawHdrPeak,
        &rawAudioLanguage,
        &rawSubtitleLanguage,
        &rawAddonAutoPick,
        &rawSkipSegments,
        &rawWebBrowser,
        &rawSubtitleSize,
        &rawSubtitleColor,
        &rawSubtitleLift,
        &rawSubtitleBackground,
        &rawStereoUpmix,
        &rawPhoneSpeaker,
        &rawCastEnabled,
        &rawCastPort,
        &rawCastNativePlayer,
        &rawSecondarySize,
        &rawSecondaryBackground,
        &rawAutoPlayNext,
        &rawAiRestore,
        &rawStartScreen,
        &rawHomeHero,
        &rawHomeRecent,
        &rawShortcut1,
        &rawShortcut2
    );

    std::fclose(file);

    (void)rawProfile;
    if (readCount >= 2) m_resumePlaybackEnabled = (rawResume != 0);
    if (readCount >= 3) {
        if (rawViewMode >= 0 && rawViewMode <= 2) {
            m_defaultViewMode = static_cast<ViewMode>(rawViewMode);
        }
    }
    if (readCount >= 4) m_autoSubtitlesEnabled = (rawAutoSubs != 0);
    if (readCount >= 5) m_debugOverlayEnabled = (rawDebugOverlay != 0);
    if (readCount >= 6) m_sortFoldersFirst = (rawSortFolders != 0);
    if (readCount >= 7 && themeBuffer[0] != '\0') {
        m_themeName = themeBuffer;
        evo_theme_set_by_name(themeBuffer);
    }
    if (readCount >= 8) {
        m_soundFeedbackEnabled = (rawSoundFeedback != 0);
        evo_feedback_set_sound(rawSoundFeedback);
    }
    if (readCount >= 9) {
        m_lightbarFeedbackEnabled = (rawLightbarFeedback != 0);
        evo_feedback_set_lightbar(rawLightbarFeedback);
    }
    if (readCount >= 10) {
        setSubtitleFontFace(rawSubtitleFace);
    }
    if (readCount >= 11) {
        /* Marker 2 = saved with the corrected default. Files carrying
         * marker 1 were written by builds whose default was secretly the
         * virtual keyboard, so their value is not a real choice: they get
         * the native IME back, once, and are re-saved with marker 2. */
        if (readCount >= 13 && explicitKeyboardMarker == 2) {
            m_keyboardType = rawKeyboardType;
        } else {
            m_keyboardType = EVO_KEYBOARD_TYPE_NATIVE;
        }
        evo_keyboard_set_type(m_keyboardType);
    }
    if (readCount >= 12) {
        m_decoderPreference = static_cast<DecoderPreference>(rawDecoderPref);
    }
    if (readCount >= 14 && rawUpscaler >= 0 && rawUpscaler <= static_cast<int>(Upscaler::Auto)) {
        m_upscaler = static_cast<Upscaler>(rawUpscaler);
    }
    if (readCount >= 15 && rawAiNetwork >= 0 && rawAiNetwork <= static_cast<int>(AiNetwork::MaximumPlus)) {
        m_aiNetwork = static_cast<AiNetwork>(rawAiNetwork);
    }
    if (readCount >= 16 && rawRefreshRateMode >= 0 && rawRefreshRateMode <= 2) {
        m_refreshRateMode = static_cast<RefreshRateMode>(rawRefreshRateMode);
    }
    if (readCount >= 17 && rawHdrOutputMode >= 0 && rawHdrOutputMode <= 1) {
        m_hdrOutputMode = static_cast<HdrOutputMode>(rawHdrOutputMode);
    }
    if (readCount >= 18) setSecondarySubtitlePosition(rawSecondaryPosition);
    if (readCount >= 19) setSecondarySubtitleColor(rawSecondaryColor);
    if (readCount >= 20) m_askStream = (rawAskStream != 0);
    if (readCount >= 21 && rawAudioChannels >= 0 && rawAudioChannels <= 1) {
        m_audioOutputChannels = static_cast<AudioOutputChannels>(rawAudioChannels);
    }
    if (readCount >= 22 && rawMotionSmoothing >= 0 && rawMotionSmoothing <= 2) {
        m_motionSmoothing = static_cast<MotionSmoothing>(rawMotionSmoothing);
    }
    if (readCount >= 23 && rawDeepBlacks >= 0 && rawDeepBlacks <= 2) {
        m_deepBlacks = static_cast<DeepBlacks>(rawDeepBlacks);
    }
    if (readCount >= 24) {
        m_audioPassthroughEnabled = (rawAudioPassthrough != 0);
    }
    if (readCount >= 25) m_matchVideoRate = (rawMatchVideoRate != 0);
    if (readCount >= 26 && rawVolumeBoost >= 0 && rawVolumeBoost <= 4) {
        m_volumeBoost = static_cast<VolumeBoost>(rawVolumeBoost);
    }
    if (readCount >= 27 && rawNetworkBuffer >= 0 && rawNetworkBuffer <= 3) {
        m_networkBuffer = static_cast<NetworkBuffer>(rawNetworkBuffer);
    }
    if (readCount >= 28 && rawAudioDelay >= -500 && rawAudioDelay <= 500) {
        m_audioDelayMs = (rawAudioDelay / 50) * 50;
    }
    /* An older file has no port line: the default stands, and the server may bind it. */
    evo_log_server_set_port(readCount >= 29 ? rawLogPort : evo_log_server_saved_port());   /* ignores out-of-range */
    EVO_LOGI("settings", "loaded %d of 53 fields from %s", readCount, filePath);
    if (readCount >= 31 && rawHdrPeak >= 0 && rawHdrPeak <= 5) {
        m_hdrPeak = static_cast<HdrPeak>(rawHdrPeak);
    }
    if (readCount >= 32 && rawAudioLanguage >= 0 && rawAudioLanguage < kPreferredLanguageCount) {
        setAudioLanguage(static_cast<PreferredLanguage>(rawAudioLanguage));
    }
    if (readCount >= 33 && rawSubtitleLanguage >= 0 && rawSubtitleLanguage < kPreferredLanguageCount) {
        setSubtitleLanguage(static_cast<PreferredLanguage>(rawSubtitleLanguage));
    }
    if (readCount >= 34) m_addonAutoPick = (rawAddonAutoPick != 0);
    if (readCount >= 35 && rawSkipSegments >= 0 && rawSkipSegments <= 2) {
        m_skipSegments = static_cast<SkipSegments>(rawSkipSegments);
    }
    if (readCount >= 36) m_webBrowser = (rawWebBrowser != 0);
    s_webBrowserEnabled = m_webBrowser;
    /* #231: an older file has none of these, so the old look stands. The
     * setters refuse out-of-range values. */
    if (readCount >= 37) setSubtitleSize(rawSubtitleSize);
    if (readCount >= 38) setSubtitleColor(rawSubtitleColor);
    if (readCount >= 39) setSubtitleLift(rawSubtitleLift);
    if (readCount >= 40) setSubtitleBackground(rawSubtitleBackground);
    if (readCount >= 41) m_stereoUpmixEnabled = (rawStereoUpmix != 0);
    if (readCount >= 42) m_phoneSpeakerEnabled = (rawPhoneSpeaker != 0);
    if (readCount >= 43) m_castReceiverEnabled = (rawCastEnabled != 0);
    if (readCount >= 44 && rawCastPort >= 1024 && rawCastPort <= 65535) m_castPort = rawCastPort;
    if (readCount >= 45) m_castNativePlayerEnabled = (rawCastNativePlayer != 0);
    if (readCount >= 46 && rawSecondarySize >= 0 && rawSecondarySize <= 3) setSecondarySubtitleSize(rawSecondarySize);
    if (readCount >= 47 && rawSecondaryBackground >= 0 && rawSecondaryBackground <= 3) setSecondarySubtitleBackground(rawSecondaryBackground);
    if (readCount >= 48) m_autoPlayNext = (rawAutoPlayNext != 0);
    if (readCount >= 49) m_aiRestoreEnabled = (rawAiRestore != 0);
    setStartScreen(rawStartScreen);
    m_homeHero = (rawHomeHero != 0);
    m_homeRecent = (rawHomeRecent != 0);
    setHomeShortcut(0, rawShortcut1);
    setHomeShortcut(1, rawShortcut2);

    /* #233: Deep Blacks, Motion Smoothing and Match Video Rate moved to
     * Experimental, where everything starts off. A file from before that
     * still carried "Deep Blacks HIGH", so it stayed on where nobody looked
     * for it. Reset them once and save; the user's later choice sticks. */
    const int schema = readCount >= 30 ? rawSchema : 0;
    if (schema < 1) {
        if (m_deepBlacks != DeepBlacks::Off || m_motionSmoothing != MotionSmoothing::Off || m_matchVideoRate || m_webBrowser)
            EVO_LOGW("settings", "experimental settings reset to off (deep blacks %d, motion %d, match rate %d, web %d)",
                     static_cast<int>(m_deepBlacks), static_cast<int>(m_motionSmoothing), m_matchVideoRate ? 1 : 0, m_webBrowser ? 1 : 0);
        m_deepBlacks = DeepBlacks::Off;
        m_motionSmoothing = MotionSmoothing::Off;
        m_matchVideoRate = false;
        m_webBrowser = false;
        s_webBrowserEnabled = false;
    }
    /* DEFAULT FONT STYLE was saved but never drawn before schema 2, and its
     * old default (1) now means LIGHT: start everyone on STANDARD once. */
    if (schema < 2) setSubtitleFontFace(0);
    if (schema < kSettingsSchema) saveSettings();

    syncThemeToRmlUi();
    evo_feedback_refresh_lightbar();
    return true;
}

void SettingsService::setStartScreen(int index) {
    m_startScreen = (index >= 0 && index < kStartScreenCount) ? index : 0;
}

int SettingsService::getHomeShortcut(int slot) const {
    return (slot >= 0 && slot < 2) ? m_homeShortcut[slot] : kShortcutNone;
}

void SettingsService::setHomeShortcut(int slot, int index) {
    if (slot < 0 || slot >= 2) return;
    m_homeShortcut[slot] = (index >= 0 && index < kHomeShortcutCount) ? index
                         : (slot == 0 ? kShortcutProviders : kShortcutAbout);
}

void SettingsService::syncThemeToRmlUi() {
    const evo_theme* t = evo_theme_current();
    if (!t) return;

    evo_rmlui_theme_t rmlUiTheme;
    rmlUiTheme.name = t->name;
    rmlUiTheme.bg_top = t->bg_top;
    rmlUiTheme.bg_bottom = t->bg_bottom;
    rmlUiTheme.surface = t->surface;
    rmlUiTheme.surface_sel = t->surface_sel;
    rmlUiTheme.border = t->border;
    rmlUiTheme.border_sel = t->border_sel;
    rmlUiTheme.accent = t->accent;
    rmlUiTheme.accent_soft = t->accent_soft;
    rmlUiTheme.accent_alt = t->accent_alt;
    rmlUiTheme.text_primary = t->text_primary;
    rmlUiTheme.text_secondary = t->text_secondary;
    rmlUiTheme.text_muted = t->text_muted;

    evo_rmlui_set_theme(&rmlUiTheme);
}

} // namespace evo

extern "C" int evo_settings_web_browser_enabled(void) {
    return evo::s_webBrowserEnabled ? 1 : 0;
}
