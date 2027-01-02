#ifndef EVO_PLUGIN_OPTIONS_SCREEN_HPP
#define EVO_PLUGIN_OPTIONS_SCREEN_HPP

#include "evo/screens/StatefulScreen.hpp"

namespace evo {

/*
 * A plugin's own options (#398): Square on a plugin in Settings -> Plugins.
 * The rows come from the plugin's options() hook; Cross edits one (the
 * keyboard for text, a flip for a toggle, a press for an action) and hands
 * the value to set_option(key, value), then asks options() again. The plugin
 * keeps its values itself (evo.settings); EVO stores nothing here.
 */
class PluginOptionsScreen : public StatefulScreen {
public:
    PluginOptionsScreen();
    ~PluginOptionsScreen() override = default;

    ScreenId getScreenId() const override { return ScreenId::PluginOptions; }
    void onEnter() override;
    bool handleInput(uint32_t pressed, uint32_t held, uint32_t released) override;
    void render(uint32_t* framebuffer, int width, int height) override;

private:
    void navigate(int delta, int total);

    int m_selectedIndex = 0;
    int m_scrollOffset = 0;
};

/* Which plugin the next PluginOptions screen shows. */
void openPluginOptions(const char* pluginId, const char* pluginName);

} // namespace evo

#endif // EVO_PLUGIN_OPTIONS_SCREEN_HPP
