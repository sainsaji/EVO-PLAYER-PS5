#include "evo/screens/AudioTrackPickerScreen.hpp"
#include "evo/Application.hpp"
#include "evo_ui_bridge.h"
#include "evo_feedback.h"
#include "evo_toast.h"
#include "evo_nav.h"
#include "evo_langname.h"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <utility>

namespace evo {

AudioTrackPickerScreen::AudioTrackPickerScreen()
    : StatefulScreen("AudioTrackPickerScreen") {
}

void AudioTrackPickerScreen::onEnter() {
    StatefulScreen::onEnter();
    refreshTracks();
    m_selectedIndex = m_activeIndex;
    m_scrollOffset = 0;
    if (m_selectedIndex >= EVO_UI_LIST_ROWS) {
        m_scrollOffset = m_selectedIndex - EVO_UI_LIST_ROWS + 1;
    }
}

void AudioTrackPickerScreen::onExit() {
    if (m_threadLive) {                 /* never leave the worker behind the screen */
        pthread_join(m_thread, nullptr);
        m_threadLive = false;
    }
    m_switchState = 0;
    StatefulScreen::onExit();
}

void AudioTrackPickerScreen::refreshTracks() {
    m_tracks.clear();
    m_activeIndex = 0;
    m_hasQuality = false;

    auto playback = Application::getInstance().getPlaybackController();
    if (!playback) return;

    /*
     * Quality first: an AUTO row and one row per video variant, best first. Only
     * offered when there is a choice - a file with one video stream has nothing
     * to pick and keeps the audio-only list it always had.
     */
    const auto variants = playback->getVideoVariants();
    if (variants.size() > 1) {
        m_hasQuality = true;
        const bool pinned = playback->isVideoQualityPinned();
        const int activeVideo = playback->getActiveVideoStream();

        Entry a;
        a.kind = KindAuto;
        a.streamIndex = -1;
        a.label = "AUTO";
        a.detail = "EVO picks the best quality available";
        a.badge = pinned ? "" : "PLAYING";
        a.pills = pinned ? "BEST QUALITY" : "+PLAYING\tBEST QUALITY";
        a.facts = {{"Mode", "Automatic"}, {"Behaviour", "EVO picks the best quality available"}};
        if (!pinned) m_activeIndex = static_cast<int>(m_tracks.size());
        m_tracks.push_back(std::move(a));

        for (const auto& v : variants) {
            Entry e;
            e.kind = KindVideo;
            e.streamIndex = v.streamIndex;

            char label[32];
            std::snprintf(label, sizeof(label), "%dp", v.height);
            e.label = label;

            std::string d;
            char part[48];
            std::snprintf(part, sizeof(part), "%dx%d", v.width, v.height);
            d = part;
            if (!v.codecName.empty()) {
                std::string c = v.codecName;
                std::transform(c.begin(), c.end(), c.begin(),
                               [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
                d += "  -  " + c;
            }
            if (v.bitrate > 0) {
                std::snprintf(part, sizeof(part), "%.1f Mbps", static_cast<double>(v.bitrate) / 1e6);
                d += "  -  ";
                d += part;
            }
            if (v.fps > 0.5) {
                std::snprintf(part, sizeof(part), "%.0f fps", v.fps);
                d += "  -  ";
                d += part;
            }
            e.detail = d;
            e.badge = (v.streamIndex == activeVideo) ? "PLAYING" : "";

            {
                std::string codec = v.codecName;
                std::transform(codec.begin(), codec.end(), codec.begin(),
                               [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
                char b[48];
                std::snprintf(b, sizeof(b), "%dx%d", v.width, v.height);
                e.pills = (v.streamIndex == activeVideo) ? "+PLAYING\t" : "";
                e.pills += std::string("+") + label;
                if (!codec.empty()) e.pills += "\t" + codec;
                e.pills += "\t";
                e.pills += b;
                e.facts.emplace_back("Resolution", b);
                if (!codec.empty()) e.facts.emplace_back("Codec", codec);
                if (v.bitrate > 0) {
                    std::snprintf(b, sizeof(b), "%.1f Mbps", static_cast<double>(v.bitrate) / 1e6);
                    e.pills += "\t";
                    e.pills += b;
                    e.facts.emplace_back("Bitrate", b);
                }
                if (v.fps > 0.5) {
                    std::snprintf(b, sizeof(b), "%.0f fps", v.fps);
                    e.pills += "\t";
                    e.pills += b;
                    e.facts.emplace_back("Frame rate", b);
                }
            }

            if (pinned && v.streamIndex == activeVideo)
                m_activeIndex = static_cast<int>(m_tracks.size());
            m_tracks.push_back(std::move(e));
        }
    }

    int active = playback->getActiveAudioStream();
    int audioOrdinal = 0;
    for (const auto& t : playback->getAudioTracks()) {
        Entry e;
        e.kind = KindAudio;
        e.streamIndex = t.streamIndex;
        const char* native = evo_language_native_name(t.language.c_str());
        /* "und" is the file saying nobody set the language: say that, and number the
         * track so two of them can be told apart. */
        std::string lowLang = t.language;
        std::transform(lowLang.begin(), lowLang.end(), lowLang.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        const bool langUnset = lowLang.empty() || lowLang == "und" || lowLang == "unk" || lowLang == "zxx";
        ++audioOrdinal;
        if (native) {
            e.label = native;
        } else if (langUnset) {
            e.label = "Unknown language - track " + std::to_string(audioOrdinal);
        } else {
            e.label = t.language;
        }
        if (!t.title.empty()) {
            e.label = t.title;
        }

        char detail[96];
        std::snprintf(detail, sizeof(detail), "%s  %d CH  %d Hz",
                      t.codecName.c_str(), t.channels, t.sampleRate);
        e.detail = detail;

        char badge[16];
        if (t.channels > 6)      std::snprintf(badge, sizeof(badge), "7.1");
        else if (t.channels > 2) std::snprintf(badge, sizeof(badge), "5.1");
        else if (t.channels == 2)std::snprintf(badge, sizeof(badge), "STEREO");
        else                     std::snprintf(badge, sizeof(badge), "MONO");
        e.badge = badge;

        {
            /* Chips for the row and the facts for the card. Only what the file says:
             * language, codec, channels, sample rate. */
            std::string codec = t.codecName;
            std::transform(codec.begin(), codec.end(), codec.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
            std::string codec_full = codec;
            if (codec == "AC3")        { codec = "DD";    codec_full = "Dolby Digital"; }
            else if (codec == "EAC3")  { codec = "DD+";   codec_full = "Dolby Digital Plus"; }
            else if (codec == "TRUEHD"){ codec_full = "Dolby TrueHD"; }
            else if (codec == "DTS")   { codec_full = "DTS"; }
            else if (codec == "AAC")   { codec_full = "AAC"; }
            std::string layout;
            if (t.channels == 1)      layout = "Mono";
            else if (t.channels == 2) layout = "Stereo";
            else if (t.channels == 6) layout = "5.1";
            else if (t.channels == 8) layout = "7.1";
            else if (t.channels > 0)  layout = std::to_string(t.channels) + " ch";
            char rate[24] = "";
            if (t.sampleRate > 0) std::snprintf(rate, sizeof(rate), "%g kHz", t.sampleRate / 1000.0);

            const bool live = (t.streamIndex == active);
            if (live) e.pills = "+PLAYING";
            auto chip = [&e](const std::string& s) {
                if (s.empty()) return;
                if (!e.pills.empty()) e.pills += "\t";
                e.pills += s;
            };
            chip(codec);
            chip(layout);
            chip(rate);

            e.facts.emplace_back("Language", native ? std::string(native)
                                              : (langUnset ? std::string("Not set in the file") : t.language));
            if (!t.title.empty()) e.facts.emplace_back("Track title", t.title);
            if (!codec_full.empty()) e.facts.emplace_back("Codec", codec_full);
            if (!layout.empty()) e.facts.emplace_back("Channels", layout);
            if (rate[0]) e.facts.emplace_back("Sample rate", rate);
            if (live) e.facts.emplace_back("Status", "Playing now");
        }

        if (t.streamIndex == active) {
            e.detail += "  -  PLAYING";
            /* With a quality section the cursor starts on the playing quality;
             * without one it starts on the playing audio track, as before. */
            if (!m_hasQuality) m_activeIndex = static_cast<int>(m_tracks.size());
        }
        m_tracks.push_back(std::move(e));
    }
}

void AudioTrackPickerScreen::navigate(int delta) {
    if (m_tracks.empty()) return;
    int n = static_cast<int>(m_tracks.size());
    int next = m_selectedIndex + delta;
    if (next < 0)      { m_selectedIndex = 0;     evo_feedback(EVO_FB_BOUNDARY); return; }
    if (next >= n)     { m_selectedIndex = n - 1; evo_feedback(EVO_FB_BOUNDARY); return; }
    m_selectedIndex = next;

    if (m_selectedIndex >= m_scrollOffset + EVO_UI_LIST_ROWS) {
        m_scrollOffset = m_selectedIndex - EVO_UI_LIST_ROWS + 1;
    } else if (m_selectedIndex < m_scrollOffset) {
        m_scrollOffset = m_selectedIndex;
    }

    evo_feedback(EVO_FB_MOVE);
}

void AudioTrackPickerScreen::activateSelection() {
    auto sm = Application::getInstance().getScreenManager();
    auto playback = Application::getInstance().getPlaybackController();
    if (!playback || m_tracks.empty() ||
        m_selectedIndex < 0 || m_selectedIndex >= static_cast<int>(m_tracks.size())) {
        return;
    }

    const Entry e = m_tracks[m_selectedIndex];       /* a copy: the reopen rebuilds the list */
    evo_feedback(EVO_FB_CONFIRM);

    /* The live audio track needs no reopen: just leave. Quality rows always reopen. */
    if (e.kind == KindAudio && e.streamIndex == playback->getActiveAudioStream()) {
        goBack();
        return;
    }
    (void)sm;

    m_switchEntry = e;
    m_switchState = 1;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 2 * 1024 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_JOINABLE);
    const int rc = pthread_create(&m_thread, &attr, &AudioTrackPickerScreen::switchWorker, this);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        m_switchState = 0;
        toast(e.kind == KindAudio ? "AUDIO TRACK" : "QUALITY", "SWITCH FAILED");
        return;
    }
    m_threadLive = true;
}

void* AudioTrackPickerScreen::switchWorker(void* arg) {
    auto* self = static_cast<AudioTrackPickerScreen*>(arg);
    auto playback = Application::getInstance().getPlaybackController();
    bool ok = false;
    if (playback) {
        const Entry& e = self->m_switchEntry;
        if (e.kind == KindAuto)       ok = playback->switchVideoVariant(-1);   /* back to EVO's choice */
        else if (e.kind == KindVideo) ok = playback->switchVideoVariant(e.streamIndex);
        else                          ok = playback->switchAudioTrack(e.streamIndex);
    }
    self->m_switchState = ok ? 2 : 3;
    return nullptr;
}

void AudioTrackPickerScreen::goBack() {
    if (auto sm = Application::getInstance().getScreenManager()) {
        if (!sm->navigateBack()) {
            sm->navigateTo(ScreenId::Player);
        }
    }
}

bool AudioTrackPickerScreen::handleInput(uint32_t pressed, uint32_t held, uint32_t released) {
    (void)held;
    (void)released;
    if (m_switchState == 1) return true;       /* busy: the reopen is running */

    if (pressed & PadButtons::Up)    { navigate(-1); return true; }
    if (pressed & PadButtons::Down)  { navigate(1);  return true; }
    if (pressed & PadButtons::Cross) { activateSelection(); return true; }
    if (pressed & PadButtons::Circle) {
        evo_feedback(EVO_FB_CANCEL);
        if (auto sm = Application::getInstance().getScreenManager()) {
            if (!sm->navigateBack()) {
                sm->navigateTo(ScreenId::Player);
            }
        }
        return true;
    }
    return false;
}

void AudioTrackPickerScreen::update(double deltaMs) {
    StatefulScreen::update(deltaMs);
    const int st = m_switchState;
    if (st >= 2) {                             /* the worker finished: report and leave */
        if (m_threadLive) {
            pthread_join(m_thread, nullptr);
            m_threadLive = false;
        }
        m_switchState = 0;
        const bool audio = m_switchEntry.kind == KindAudio;
        const char* what = audio ? "AUDIO TRACK" : "QUALITY";
        if (st == 2) {
            toast(what, m_switchEntry.kind == KindAuto ? "AUTO" : m_switchEntry.label.c_str());
        } else {
            toast(what, "SWITCH FAILED");
        }
        goBack();
    }
}

void AudioTrackPickerScreen::render(uint32_t* framebuffer, int width, int height) {
    evo_ui_list_params_t params;
    std::memset(&params, 0, sizeof(params));

    params.title = m_hasQuality ? "QUALITY & AUDIO" : "AUDIO TRACKS";
    params.subtitle = m_hasQuality ? "Pick the video quality and the audio track"
                                   : "Select the audio stream for this file";
    params.section = -1;          /* not a rail destination */
    params.rail_focused = 0;

    int total = static_cast<int>(m_tracks.size());
    params.total_count = total;
    params.cursor_index = total ? m_selectedIndex : -1;

    if (total == 0) {
        params.is_empty = 1;
        params.empty_title = "No audio tracks";
        params.empty_hint = "This file has no decodable audio stream.";
        params.empty_icon = "../icons/icon_folder.png";
    } else {
        int rowsToDisplay = std::min(EVO_UI_LIST_ROWS, std::max(0, total - m_scrollOffset));
        params.row_count = rowsToDisplay;
        for (int i = 0; i < rowsToDisplay; ++i) {
            int idx = m_scrollOffset + i;
            params.rows[i].title = m_tracks[idx].label.c_str();
            params.rows[i].detail = m_tracks[idx].detail.c_str();
            params.rows[i].pills = m_tracks[idx].pills.c_str();
            /* Chips say it all; a badge only when there are none (the PLAYING of a quality row). */
            params.rows[i].badge = (m_tracks[idx].kind == KindAudio || !m_tracks[idx].pills.empty())
                                 ? "" : m_tracks[idx].badge.c_str();
            params.rows[i].icon_path = (m_tracks[idx].kind == KindAudio)
                                     ? "../icons/icon_aspect.png" : "../icons/icon_tv.png";
            params.rows[i].progress = -1;
            params.rows[i].has_chevron = 0;
            params.rows[i].is_focused = (idx == m_selectedIndex);
        }

        /* The card for the track under the cursor. */
        if (m_selectedIndex >= 0 && m_selectedIndex < total) {
            const Entry& sel = m_tracks[m_selectedIndex];
            int n = 0;
            for (const auto& f : sel.facts) {
                if (n >= 10) break;
                params.panel[n].label = f.first.c_str();
                params.panel[n].value = f.second.c_str();
                ++n;
            }
            params.panel_count = n;
            params.panel_eyebrow = sel.kind == KindAudio ? "TRACK DETAILS" : "QUALITY DETAILS";
            params.panel_title = sel.label.c_str();
        }
    }

    if (m_switchState == 1) {
        params.loading = 1;
        params.loading_text = m_switchEntry.kind == KindAudio ? "Switching audio..." : "Switching quality...";
    }

    params.hint_count = 2;
    params.hints[0].glyph_path = "../icons/btn_cross.png";
    params.hints[0].label = "SELECT";
    params.hints[1].glyph_path = "../icons/btn_circle.png";
    params.hints[1].label = "BACK";

    evo_ui_update_list(&params);
    evo_ui_render_list(framebuffer, width, height);
}

} // namespace evo
