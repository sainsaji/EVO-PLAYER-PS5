#ifndef EVO_PLAYER_MENU_SCREEN_HPP
#define EVO_PLAYER_MENU_SCREEN_HPP

#include "evo/screens/StatefulScreen.hpp"

namespace evo {

/*
 * The player menu (#398): hold Options in the player. Lists what the running
 * `playback` plugins offer for the file on screen (their actions(media)), as
 * their answers arrive; Cross runs one (action(id, media)) and goes back to the
 * player. Nothing here waits on a plugin.
 */
class PlayerMenuScreen : public StatefulScreen {
public:
    PlayerMenuScreen();
    ~PlayerMenuScreen() override = default;

    ScreenId getScreenId() const override { return ScreenId::PlayerMenu; }
    void onEnter() override;
    bool handleInput(uint32_t pressed, uint32_t held, uint32_t released) override;
    void render(uint32_t* framebuffer, int width, int height) override;

private:
    void navigate(int delta);
    void leave();

    int m_selectedIndex = 0;
    int m_scrollOffset = 0;
};

/* Carries out player commands a playback plugin returned ({pause, stop, seek,
 * seek_by, next, previous}); does nothing unless a file is playing. Main
 * thread. Defined in PlayerScreen.cpp, next to the player's own actions. */
void applyPluginCommands(const char* json, const char* pluginId);

} // namespace evo

#endif // EVO_PLAYER_MENU_SCREEN_HPP
