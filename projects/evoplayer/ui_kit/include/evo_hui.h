/*
 * evo_hui.h - EVO's ps5-homebrew-ui screens, as seen by the UI bridge.
 *
 * The bridge (ui_kit/src/evo_ui_bridge.cpp) hands every update to these. A render call returns 1 when the kit drew the screen into the
 * current AGC frame. If the kit cannot start (ui_sdf.pipe missing, fonts
 * failed), Application draws the kit-free error screen instead of any screen
 * (ui/include/evo_fail_screen.h). Main thread only.
 *
 * Test switch: /mnt/usb0/evo_no_hui keeps the kit off, so the error screen
 * shows.
 */
#ifndef EVO_HUI_H
#define EVO_HUI_H

#include "evo_ui_bridge.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Start the kit (fonts, GPU pipeline). 1 when it is up. Called once before
 * the frame loop; later calls return the same answer. */
int  evo_hui_start(void);
/* Why the kit did not start, in words for the error screen; "" when it is up. */
const char *evo_hui_fail_reason(void);
void evo_hui_shutdown(void);

/* 1 while a kit screen is up and animating: the device loop must keep
 * drawing frames. */
int  evo_hui_wants_frame(void);
/* Once per presented frame. */
void evo_hui_end_frame(void);

void evo_hui_set_theme(const evo_ui_theme_t* theme);
/* #399: the active theme changed: drop cached icons and images, so files a
 * theme plugin replaces (icons/, wallpaper/) are read again. */
void evo_hui_theme_assets_changed(void);
void evo_hui_update_nav(const evo_ui_nav_params_t* params);

/* Dev remote (#115): the kit screen on display and its focused item, or NULL
 * when no kit screen drew last frame. `*screen_doc` is the screen's name
 * ("hui_home"); `*modal` is "keyboard" or "dialog" when one of those has the
 * cursor, else NULL. The return value is one JSON object (id, text, doc,
 * index, total, rect, focusable) or "null". Static storage. */
const char* evo_hui_dev_focus_json(const char** screen_doc, const char** modal);

void evo_hui_update_launch(const evo_ui_launch_params_t* params);
int  evo_hui_render_launch(int width, int height);

void evo_hui_update_list(const evo_ui_list_params_t* params);
int  evo_hui_render_list(int width, int height);

void evo_hui_update_browser(const evo_ui_browser_params_t* params);
int  evo_hui_render_browser(int width, int height);

void evo_hui_update_settings(const evo_ui_settings_params_t* params);
int  evo_hui_render_settings(int width, int height);

/* Player OSD. Caption characters none of the kit's fonts have draw as '?'. */
void evo_hui_update_playback(const evo_playback_osd_params_t* params);
void evo_hui_update_perf_hud(const evo_perf_hud_t* hud);
int  evo_hui_render_playback_osd(int width, int height);

void evo_hui_update_subtitles(const evo_ui_subtitles_params_t* params);
int  evo_hui_render_subtitles(int width, int height);
void evo_hui_update_mediainfo(const evo_ui_mediainfo_params_t* params);
int  evo_hui_render_mediainfo(int width, int height);

void evo_hui_update_about(const evo_ui_about_params_t* params);
int  evo_hui_render_about(int width, int height);
void evo_hui_update_changelog(const evo_ui_changelog_params_t* params);
int  evo_hui_render_changelog(int width, int height);
int  evo_hui_render_closed(int width, int height);

/* Overlays, drawn over whatever screen this frame already has. */
void evo_hui_update_dialog(const evo_ui_dialog_params_t* params);
int  evo_hui_render_dialog(int width, int height);
void evo_hui_update_toast(const evo_ui_toast_params_t* params);
int  evo_hui_render_toast(int width, int height);

void evo_hui_update_reader(const evo_ui_reader_params_t* params);
int  evo_hui_render_reader(int width, int height);
void evo_hui_update_image(const evo_ui_image_params_t* params);
int  evo_hui_render_image(int width, int height);
void evo_hui_update_surround(const evo_ui_surround_params_t* params);
int  evo_hui_render_surround(int width, int height);
void evo_hui_update_provider(const evo_hui_provider_params_t* params);
int  evo_hui_render_provider(int width, int height);
/* The virtual keyboard: an overlay that draws only while it is visible. */
void evo_hui_update_keyboard(const evo_keyboard_params_t* params);
int  evo_hui_render_keyboard(int width, int height);
/* #237 spike S2b: the browser engine's frame over the whole screen; 0 when
 * no engine host is sending frames. */
int  evo_hui_render_webframe(int width, int height);

/* #237: the Web section. Prospero Browser's app and kit UI (browser/, see
 * ui_kit/src/evo_hui_web.cpp), right of EVO's rail (EVO_HUI_WEBPAGE_X wide);
 * the page in it is the browser engine's newest frame. */
#define EVO_HUI_WEBPAGE_X     128   /* NavRail::kWidth */

int  evo_hui_render_webpage(int width, int height);

/* Pad input for it, from the core screen. evo_hui_web_input() returns 0 when
 * the press leaves the browser (D-pad Left on its leftmost header button:
 * EVO's rail), else 1. */
enum {
    EVO_HUI_WEB_UP = 1, EVO_HUI_WEB_DOWN, EVO_HUI_WEB_LEFT, EVO_HUI_WEB_RIGHT,
    EVO_HUI_WEB_CROSS_DOWN, EVO_HUI_WEB_CROSS_UP, EVO_HUI_WEB_CIRCLE, EVO_HUI_WEB_TRIANGLE,
    EVO_HUI_WEB_SQUARE, EVO_HUI_WEB_OPTIONS, EVO_HUI_WEB_L1, EVO_HUI_WEB_R1, EVO_HUI_WEB_TOUCHPAD,
};
int  evo_hui_web_input(int what);
/* Sticks -1..1 (y down), triggers 0..1, every frame the screen is active. */
void evo_hui_web_sticks(float lx, float ly, float rx, float ry, float l2, float r2, float dt);
/* Dev remote `pointer x y`: put the free pointer at screen pixel (x, y) of the
 * 1920x1080 UI (what a screenshot shows, rail included) and leave D-pad mode,
 * as a left-stick move would. Applied on the next draw. */
void evo_hui_web_pointer(int x, int y);
/* Dev remote `weburl <url>`: open <url> in the Web section's tab, as the
 * address bar would. Frame-loop thread only. */
void evo_hui_web_open(const char* url);
/* 1 once after the page focused a text field (EVO opens its keyboard). */
int  evo_hui_web_take_text_focus(void);
void evo_hui_web_insert_text(const char* utf8);
/* 0 while EVO shows another screen: the engine stops painting. */
void evo_hui_web_set_visible(int visible);

#ifdef __cplusplus
}
#endif

#endif /* EVO_HUI_H */
