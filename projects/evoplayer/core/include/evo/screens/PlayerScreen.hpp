#ifndef EVO_PLAYER_SCREEN_HPP
#define EVO_PLAYER_SCREEN_HPP

#include "evo/screens/StatefulScreen.hpp"
#include "evo/fsm/StateMachine.hpp"

#include <string>
#include <vector>

namespace evo {

/**
 * @brief Discrete UI states for the media player presentation layer.
 */
enum class PlayerScreenState : int {
    NormalPlayback = 0,
    OsdVisible = 1,
    Scrubbing = 2,
    StatsOverlay = 3
};

/**
 * @brief Discrete trigger events for the player presenter state machine.
 */
enum class PlayerScreenEvent : int {
    ShowOsd = 0,
    HideOsd = 1,
    StartScrub = 2,
    EndScrub = 3,
    ToggleStats = 4
};

class PlayerScreen : public StatefulScreen {
public:
    PlayerScreen();
    ~PlayerScreen() override = default;

    // --- IStatefulFeature ---
    IStateMachine* getStateMachine() override { return &m_playerFsm; }
    const IStateMachine* getStateMachine() const override { return &m_playerFsm; }

    PlayerScreenState getPlayerState() const {
        return m_playerFsm.getCurrentState();
    }

    ScreenId getScreenId() const override { return ScreenId::Player; }
    void onEnter() override;
    void onExit() override;
    bool handleInput(uint32_t pressed, uint32_t held, uint32_t released) override;
    void update(double deltaMs) override;
    void render(uint32_t* framebuffer, int width, int height) override;

    bool isStatsForNerdsVisible() const { return m_showStatsForNerds; }
    void toggleStatsForNerds();
    bool hasActiveOverlay() const;
    double subtitleClockSeconds() const;

    /*
     * #267: the folder a file was started from, as the browser lists it (paths
     * and display names, same order, one category). When the playing file is
     * in it, the next entry is "up next": it plays at the end of the file
     * (Settings -> AUTO PLAY NEXT) and the credits button offers it.
     */
    static void setFolderQueue(const std::vector<std::string>& paths,
                               const std::vector<std::string>& names);

private:
    void initPlayerStateMachine();
    void feedPerformanceHud();

    StateMachine<PlayerScreenState, PlayerScreenEvent> m_playerFsm;
    int m_osdVisibilityAlpha = 255;
    uint64_t m_controlsLastUsedMs = 0;
    bool m_stallToastShown = false;   /* "connection lost" is up; say when it is back */
    bool m_scrubThumbActive = false;  /* a scrub preview session is running (baseline taken) */
    uint64_t m_lastPlayPauseToggleMs = 0;
    /* #395: L1/R1 held. A short press jumps a chapter on release; held
     * kEpisodeHoldMs it goes to the previous / next episode instead. */
    int      m_chapKeyDir = 0;          /* -1 L1, +1 R1, 0 none down */
    uint64_t m_chapKeyDownMs = 0;
    bool     m_chapKeyFired = false;
    /* #398: Options. A press toggles the stats on release; held
     * kMenuHoldMs it opens the player menu (plugin actions). */
    bool     m_optDown = false;
    uint64_t m_optDownMs = 0;
    bool     m_optFired = false;
    uint64_t m_lastPluginTickMs = 0;   /* playback plugins: on_tick every 5 s */
    bool m_showStatsForNerds = false;
};

} // namespace evo

#endif // EVO_PLAYER_SCREEN_HPP
