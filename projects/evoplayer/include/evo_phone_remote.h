#ifndef EVO_PHONE_REMOTE_H
#define EVO_PHONE_REMOTE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The phone as a remote (#238): the page at <ps5>:<log port>/remote
 * (evo_log_server.c) posts commands; the frame loop runs them. In every
 * build, not only --usb-remote ones. tools/evo-remote.sh uses the same
 * endpoints when a build has no USB dev remote, so a release build can be
 * driven, read and closed from the PC like a dev build.
 *
 * Commands (one per call, any thread, at most 511 bytes):
 *   key <name>            one-frame press: up down left right cross circle
 *                         triangle square options l1 r1 l2 r2 l3 r3 touchpad
 *                         touchpad_left touchpad_right (aliases x o t sq shot)
 *   hold <name> <ms>      keep a button down up to 10 s (long presses)
 *   pause                 play / pause
 *   seek <+N|-N|N>        seconds, relative or absolute
 *   chapter <+1|-1>
 *   stop                  end playback, back to where it was opened from
 *   quit                  soft close: release everything and park, as
 *                         `evo-remote.sh quit` (GET /remote/status then says
 *                         parked=1, and `close` may kill the title)
 *   exit                  the rail's QUIT EVO: park, then have the system
 *                         close EVO itself
 *   play <path>           open a local file (/mnt/usb0/..., /data/...)
 *   playshare <arg>       open a file on a network share (evo_open_share_path)
 *   screen <id>           go to a screen by ScreenId number
 *   provider <id>         open a provider (iptv xtream emby jellyfin plex ...)
 *   image <path> | text <path>   open the image or text viewer on a file
 *   type <text> | kbdone | kbclose   EVO's virtual keyboard (not the PS5 IME,
 *                         except kbclose, which closes either)
 * Returns 0 if queued, -1 if the command is unknown or the queue is full.
 */
int evo_phone_remote_post(const char *cmd);

/* Main thread, once a frame: runs the queued commands, snapshots the
 * now-playing state for evo_phone_remote_state_json and, while a client has
 * asked for it in the last few seconds, the UI state for _ui_json. */
void evo_phone_remote_poll(void);

/* Main thread: the synthetic button presses the page asked for (same mask as
 * the pad), OR'd into the pad state before input is read. */
unsigned int evo_phone_remote_take_buttons(void);

/* Any thread: {"active","paused","music","pos","dur","title"} from the last
 * poll. Returns the length written. */
size_t evo_phone_remote_state_json(char *out, size_t cap);

/* Any thread: {"seq":N,"t_ms":T,"ui":{...}} - the same document the USB dev
 * remote writes to evo_ui.json (screen, focused element, modal, toast). The
 * call also asks the frame loop to keep it fresh (10 Hz) for the next few
 * seconds, so the first call after a quiet spell may return "ui":null or an
 * old seq: ask again. Returns the length written. */
size_t evo_phone_remote_ui_json(char *out, size_t cap);

/* Main thread, from the soft close once the GPU is idle: the state
 * evo_phone_remote_is_parked() reports from then on. */
void evo_phone_remote_mark_parked(void);
int evo_phone_remote_is_parked(void);

/* Main thread, after a screenshot was written: its path, for GET
 * /remote/shot. Any thread: copies the newest path, 0 if none yet. */
void evo_phone_remote_note_shot(const char *path);
int evo_phone_remote_last_shot(char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
