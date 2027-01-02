/*
 * evo_ui_devstate.h - #115: the UI state as text, for the dev remote.
 *
 * Driving EVO from tools/evo-remote.sh used to mean key -> screenshot -> look
 * at the picture to find out where the cursor went. The kit already knows:
 * this reports the screen, the focused item (evo_hui_dev_focus_json), any
 * modal (keyboard, dialog) and toast, as one JSON document.
 *
 * Every build: evo_usb_remote.c writes it to /mnt/usb0/evo_ui.json in dev
 * builds, and the phone remote serves it as GET /remote/ui (PhoneRemote.cpp),
 * which is how tools/evo-remote.sh reads a release build. It is only built
 * while someone asks, so it costs nothing otherwise.
 *
 * Implemented in ui_kit/src/evo_ui_bridge.cpp.
 */
#ifndef EVO_UI_DEVSTATE_H
#define EVO_UI_DEVSTATE_H

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The current UI state as a JSON object (no trailing newline). The pointer is
 * to static storage, valid until the next call. Main thread only - it reads
 * the kit's state. `screen_id` is main.c's `screen`, `paused` the player state.
 */
const char* evo_ui_dev_ui_json(int screen_id, int paused);

/* From evo_ui_update_playback_params(): what the player OSD showed this
 * frame. The OSD is not an EVO screen of its own, so this is how the snapshot
 * knows whether the chrome is up. */
void evo_ui_dev_note_osd(int chrome_visible, int show_stats, int scrub_active);

#ifdef __cplusplus
}
#endif

#endif /* EVO_UI_DEVSTATE_H */
