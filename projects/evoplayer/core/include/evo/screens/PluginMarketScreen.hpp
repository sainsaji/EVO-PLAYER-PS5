#ifndef EVO_PLUGIN_MARKET_SCREEN_HPP
#define EVO_PLUGIN_MARKET_SCREEN_HPP

#include "evo/screens/StatefulScreen.hpp"

namespace evo {

/*
 * Settings -> Plugins -> Marketplace (#400). The catalog (index.json) is read
 * on a worker, with icons; the last good copy is kept for offline use. Cross
 * installs or updates the plugin under the cursor, Triangle (twice) removes
 * it. Downloads and file work run off the main thread; loading the plugin
 * into the registry happens here, on the main thread, when the job is done.
 */
class PluginMarketScreen : public StatefulScreen {
public:
    PluginMarketScreen();
    ~PluginMarketScreen() override = default;

    ScreenId getScreenId() const override { return ScreenId::PluginMarket; }
    void onEnter() override;
    bool handleInput(uint32_t pressed, uint32_t held, uint32_t released) override;
    void render(uint32_t* framebuffer, int width, int height) override;

private:
    void navigate(int delta, int total);

    int m_selectedIndex = 0;
    int m_scrollOffset = 0;
    uint64_t m_removeArmedMs = 0;   /* Triangle once arms, again within 3 s removes */
    int m_removeArmedIndex = -1;
};

/* Main thread, every frame: starts the once-a-day catalog check (#400). */
void pluginMarketTick();
/* Installed plugins with a newer version in the catalog (the Settings badge). */
int pluginMarketUpdateCount();

} // namespace evo

#endif // EVO_PLUGIN_MARKET_SCREEN_HPP
