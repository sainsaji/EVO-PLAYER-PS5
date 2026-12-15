/* PS5 Media Remote (#238): extra pad handles next to the DualSense.
 * Ported from qbyss's NoStream fork (qbyss/nostream 54de0a60, 466350b2).
 * Media Remote port and sample layout adapted from TubeMini's PS5 pad.
 * Both ports, the connected word, the system-status check for bit 31 and the
 * extra key codes follow Nuvio, Stremio-Plus and ProsperoTV (all GPL-3.0).
 * Copyright (C) 2026 BlackBearReloaded and TubeMini contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "evo_media_remote.h"

#include <stddef.h>

typedef struct {
    uint32_t buttons;
    uint8_t reserved0[0x4c - sizeof(uint32_t)];
    int32_t connected;
    uint64_t timestamp_us;
    uint8_t reserved1[0x6c - 0x58];
    uint8_t key;
    uint8_t reserved2[120 - 0x6d];
} remote_sample;

_Static_assert(sizeof(remote_sample) == 120, "scePadRead sample size");
_Static_assert(offsetof(remote_sample, connected) == 0x4c, "remote connected offset");
_Static_assert(offsetof(remote_sample, timestamp_us) == 0x50, "remote timestamp offset");
_Static_assert(offsetof(remote_sample, key) == 0x6c, "remote key offset");

extern int scePadOpen(int user, int type, int index, void *parameters);
extern int scePadRead(int handle, remote_sample *samples, int count);
extern int scePadClose(int handle);

#define INTERCEPTED UINT32_C(0x80000000)
#define OPTIONS UINT32_C(0x0008)
#define SEEK_KEYS (EVO_MEDIA_REWIND | EVO_MEDIA_FORWARD)
#define SEEK_HOLD_MS 220
#define CHAPTER_DOUBLE_TAP_MS 300
#define RETRY_MS 5000

static uint32_t map_buttons(const remote_sample *sample)
{
    /* D-pad, Cross, Circle, Square and the remote's Context/Options bit. */
    const uint32_t buttons = sample->buttons & 0xe0f8u;
    switch (sample->key) {
    case 0x0d: return buttons | 0x4000u;               /* OK: Cross */
    case 0x0f: return buttons | 0x2000u;               /* Back: Circle */
    case 0x12:                                         /* Menu */
    case 0x1b: return buttons | OPTIONS;               /* context menu */
    case 0x16: return buttons | EVO_MEDIA_PLAY;
    case 0x1a: return buttons | EVO_MEDIA_PAUSE;
    case 0x2d: return buttons | EVO_MEDIA_PLAY_PAUSE;
    case 0x17: return buttons | EVO_MEDIA_REWIND;
    case 0x18: return buttons | EVO_MEDIA_FORWARD;
    default:   return buttons;
    }
}

static int have_user(const evo_media_remote *remote)
{
    return remote->user >= 0 && remote->user != 0xff;
}

static void open_ports(evo_media_remote *remote, uint64_t now_ms)
{
    remote->retry_at_ms = now_ms + RETRY_MS;
    evo_media_remote_port *rc = &remote->port[EVO_MEDIA_REMOTE_PORT_REMOTE];
    if (rc->handle < 0 && have_user(remote)) {
        rc->handle = scePadOpen(remote->user, 16, 0, NULL);
        rc->open_step = 1;
    }
    if (rc->handle < 0) {
        rc->handle = scePadOpen(0xff, 16, 0, NULL);
        rc->open_step = 2;
    }
    evo_media_remote_port *u2 = &remote->port[EVO_MEDIA_REMOTE_PORT_USER2];
    if (u2->handle < 0 && have_user(remote)) {
        u2->handle = scePadOpen(remote->user, 2, 0, NULL);
        u2->open_step = 3;
    }
}

static void reset_chapter_gesture(evo_media_remote *remote)
{
    remote->seek_tap = 0;
    remote->chapter_key = 0;
    remote->seek_press_started = 0;
}

static void update_chapter_gesture(evo_media_remote *remote, uint32_t buttons,
                                   uint64_t now_ms, uint32_t *pressed)
{
    const uint32_t seek = buttons & SEEK_KEYS;
    const uint32_t old_seek = remote->buttons & SEEK_KEYS;
    if (seek == old_seek) return;

    if (old_seek && remote->seek_press_started && buttons == 0 &&
        now_ms >= remote->seek_pressed_at_ms &&
        now_ms - remote->seek_pressed_at_ms < SEEK_HOLD_MS) {
        remote->seek_tap = old_seek;
        remote->seek_tap_at_ms = now_ms;
    }
    remote->seek_press_started = 0;
    remote->chapter_key = 0;
    if (!seek) return;

    if (!old_seek && seek == remote->seek_tap &&
        now_ms >= remote->seek_tap_at_ms &&
        now_ms - remote->seek_tap_at_ms <= CHAPTER_DOUBLE_TAP_MS) {
        *pressed &= ~seek;
        *pressed |= seek == EVO_MEDIA_REWIND ? EVO_MEDIA_PREV_CHAPTER : EVO_MEDIA_NEXT_CHAPTER;
        remote->chapter_key = seek;
    } else {
        remote->seek_pressed_at_ms = now_ms;
        remote->seek_press_started = 1;
    }
    remote->seek_tap = 0;
}

static uint32_t all_ports(const evo_media_remote *remote)
{
    uint32_t buttons = 0;
    for (int p = 0; p < EVO_MEDIA_REMOTE_PORTS; ++p) buttons |= remote->port[p].buttons;
    return buttons;
}

static void close_port(evo_media_remote_port *port)
{
    if (port->handle >= 0) scePadClose(port->handle);
    port->handle = -1;
    port->connected = 0;
    port->last_key = 0;
    port->buttons = 0;
    port->suppressed = 0;
}

void evo_media_remote_init(evo_media_remote *remote, int user, int (*system_has_screen)(void))
{
    *remote = (evo_media_remote){0};
    remote->user = user;
    remote->system_has_screen = system_has_screen;
    for (int p = 0; p < EVO_MEDIA_REMOTE_PORTS; ++p) remote->port[p].handle = -1;
}

void evo_media_remote_close(evo_media_remote *remote)
{
    for (int p = 0; p < EVO_MEDIA_REMOTE_PORTS; ++p) close_port(&remote->port[p]);
    remote->buttons = 0;
    reset_chapter_gesture(remote);
}

uint32_t evo_media_remote_poll(evo_media_remote *remote, uint64_t now_ms,
                              uint32_t standard, uint32_t previous, int chapter_gestures,
                              uint32_t *pressed, uint32_t *released)
{
    standard &= ~EVO_MEDIA_TRANSPORT;
    if (!chapter_gestures) reset_chapter_gesture(remote);
    uint32_t merged = standard | (remote->buttons & ~(EVO_MEDIA_PRESS_ONLY | remote->chapter_key));
    *pressed = merged & ~previous;
    *released = previous & ~merged;

    if (now_ms >= remote->retry_at_ms)
        for (int p = 0; p < EVO_MEDIA_REMOTE_PORTS; ++p)
            if (remote->port[p].handle < 0) { open_ports(remote, now_ms); break; }

    int screen = -1;   /* system UI has the screen: asked at most once a poll */
    for (int p = 0; p < EVO_MEDIA_REMOTE_PORTS; ++p) {
        evo_media_remote_port *port = &remote->port[p];
        if (port->handle < 0) continue;

        remote_sample samples[16];
        const int count = scePadRead(port->handle, samples, 16);
        if (count < 0) {
            close_port(port);
            remote->retry_at_ms = now_ms + RETRY_MS;
            const uint32_t buttons = all_ports(remote);
            if (buttons != remote->buttons) reset_chapter_gesture(remote);
            const uint32_t next = standard | (buttons & ~(EVO_MEDIA_PRESS_ONLY | remote->chapter_key));
            *released |= merged & ~next;
            remote->buttons = buttons;
            merged = next;
            continue;
        }

        for (int i = 0; i < count && i < 16; ++i) {
            const remote_sample *s = &samples[i];
            const uint32_t mapped = map_buttons(s);
            port->connected = s->connected != 0;
            port->last_key = s->key;
            /* Bit 31 alone is not proof: it can be set while EVO has the
             * screen (ProsperoTV). Ask the system, and then hold back what is
             * down until it is let go, so the press that closes the PS menu
             * does not reach EVO. */
            int overlay = 0;
            if (s->buttons & INTERCEPTED) {
                if (screen < 0)
                    screen = remote->system_has_screen ? (remote->system_has_screen() != 0) : 1;
                overlay = screen;
            }
            if (overlay) {
                port->suppressed |= mapped;
                reset_chapter_gesture(remote);
            }
            port->suppressed &= mapped;
            const uint32_t mine = mapped & ~port->suppressed;

            uint32_t buttons = mine;
            for (int q = 0; q < EVO_MEDIA_REMOTE_PORTS; ++q)
                if (q != p) buttons |= remote->port[q].buttons;

            if (chapter_gestures && !overlay) {
                if (buttons & ~SEEK_KEYS) remote->seek_tap = 0;
                const uint64_t sample_ms = s->timestamp_us ? s->timestamp_us / 1000 : now_ms;
                update_chapter_gesture(remote, buttons, sample_ms, pressed);
            }
            const uint32_t next = standard | (buttons & ~(EVO_MEDIA_PRESS_ONLY | remote->chapter_key));
            *pressed |= (next & ~merged) | (buttons & ~remote->buttons & EVO_MEDIA_PRESS_ONLY);
            *released |= merged & ~next;
            port->buttons = mine;
            remote->buttons = buttons;
            merged = next;
        }
    }
    return merged;
}
