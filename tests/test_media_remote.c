#include "evo_media_remote.h"

#include <stdio.h>
#include <string.h>

/* Handle 41: type 16 (remote control), handle 42: type 2 on user 7. */
static uint8_t samples[2][16][120];
static int sample_count[2];
static int open_attempts;
static int closed;
static int fail_read;
static int type16_opens;   /* scePadOpen(…, 16, …) succeeds */
static int screen_owned;   /* what the system-status stub answers */
static int screen_asks;

int scePadOpen(int user, int type, int index, void *parameters)
{
    (void)index;
    (void)parameters;
    ++open_attempts;
    if (type == 16 && type16_opens && user == 7) return 41;
    return user == 7 && type == 2 ? 42 : -1;
}

int scePadRead(int handle, void *out, int count)
{
    if ((handle != 41 && handle != 42) || count != 16) return -1;
    const int q = handle - 41;
    if (q == 1 && fail_read) return -1;
    const int got = sample_count[q];
    memcpy(out, samples[q], (size_t)got * sizeof(samples[q][0]));
    sample_count[q] = 0;
    return got;
}

int scePadClose(int handle)
{
    if (handle == 41 || handle == 42) ++closed;
    return 0;
}

static int system_screen(void)
{
    ++screen_asks;
    return screen_owned;
}

static void sample_on(int q, uint32_t buttons, uint8_t key)
{
    uint8_t *bytes = samples[q][sample_count[q]++];
    const int32_t connected = 1;
    memset(bytes, 0, 120);
    memcpy(bytes, &buttons, sizeof buttons);
    memcpy(bytes + 0x4c, &connected, sizeof connected);
    bytes[0x6c] = key;
}

static void sample(uint32_t buttons, uint8_t key) { sample_on(1, buttons, key); }

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "Media Remote: %s (line %d)\n", #expr, __LINE__); return 0; } } while (0)

int test_media_remote(void)
{
    const uint32_t cross = 0x4000u, circle = 0x2000u;
    const uint32_t options = 0x0008u, up = 0x0010u;
    evo_media_remote remote;
    evo_media_remote_init(&remote, 7, NULL);
    uint32_t pressed, released, held;

    /* Key codes: OK, Back, Menu, context menu, Play, Pause, Play/Pause, Rewind, Forward. */
    const struct { uint8_t key; uint32_t action; } keys[] = {
        {0x0d, cross}, {0x0f, circle}, {0x12, options}, {0x1b, options},
        {0x16, EVO_MEDIA_PLAY}, {0x1a, EVO_MEDIA_PAUSE}, {0x2d, EVO_MEDIA_PLAY_PAUSE},
        {0x17, EVO_MEDIA_REWIND}, {0x18, EVO_MEDIA_FORWARD}
    };
    for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        sample(0, keys[i].key);
        sample(0, 0);
        held = evo_media_remote_poll(&remote, i, 0, 0, 0, &pressed, &released);
        CHECK(held == 0 && pressed == keys[i].action);
        CHECK(released == (keys[i].action & ~EVO_MEDIA_PRESS_ONLY));
    }
    /* Type 16 refused for the user and for 0xff, type 2 opened. */
    CHECK(open_attempts == 3 && remote.port[1].handle == 42 && remote.port[0].handle < 0);
    CHECK(remote.port[1].connected == 1);

    sample(options, 0);
    sample(0, 0);
    held = evo_media_remote_poll(&remote, 9, 0, 0, 0, &pressed, &released);
    CHECK(held == 0 && pressed == options && released == options);

    sample(options | up, 0);
    held = evo_media_remote_poll(&remote, 10, options, options, 0, &pressed, &released);
    CHECK(held == (options | up) && pressed == up);
    sample(0, 0);
    held = evo_media_remote_poll(&remote, 11, options, held, 0, &pressed, &released);
    CHECK(held == options && pressed == 0 && released == up);

    sample(0, 0x2d);
    sample(0, 0x2d);
    evo_media_remote_poll(&remote, 12, 0, 0, 0, &pressed, &released);
    CHECK(pressed == EVO_MEDIA_PLAY_PAUSE);
    sample(0, 0x2d);
    evo_media_remote_poll(&remote, 13, 0, 0, 0, &pressed, &released);
    CHECK(pressed == 0);
    CHECK(remote.port[1].last_key == 0x2d);

    sample(0, 0x18);
    held = evo_media_remote_poll(&remote, 14, 0, 0, 0, &pressed, &released);
    CHECK(held == EVO_MEDIA_FORWARD && pressed == EVO_MEDIA_FORWARD && released == 0);
    held = evo_media_remote_poll(&remote, 400, 0, held, 0, &pressed, &released);
    CHECK(held == EVO_MEDIA_FORWARD && pressed == 0 && released == 0);
    sample(0, 0x17);
    held = evo_media_remote_poll(&remote, 500, 0, held, 0, &pressed, &released);
    CHECK(held == EVO_MEDIA_REWIND && pressed == EVO_MEDIA_REWIND && released == EVO_MEDIA_FORWARD);
    sample(0, 0);
    held = evo_media_remote_poll(&remote, 501, 0, held, 0, &pressed, &released);
    CHECK(held == 0 && pressed == 0 && released == EVO_MEDIA_REWIND);

    /* Bit 31 with no system-status check: the key held then stays out
     * until it is let go. */
    sample(0x80000000u, 0x18);
    sample(0, 0x18);
    evo_media_remote_poll(&remote, 502, 0, 0, 0, &pressed, &released);
    CHECK(pressed == 0);
    sample(0, 0);
    sample(up, 0);
    held = evo_media_remote_poll(&remote, 503, 0, 0, 0, &pressed, &released);
    CHECK(held == up && pressed == up);
    fail_read = 1;
    held = evo_media_remote_poll(&remote, 504, 0, held, 0, &pressed, &released);
    CHECK(held == 0 && released == up && closed == 1);
    fail_read = 0;
    evo_media_remote_poll(&remote, 505, 0, 0, 0, &pressed, &released);
    CHECK(open_attempts == 3);
    evo_media_remote_poll(&remote, 5504, 0, 0, 0, &pressed, &released);
    CHECK(open_attempts == 6);
    sample(0, 0x18);
    sample(0, 0);
    sample(0, 0x18);
    held = evo_media_remote_poll(&remote, 5600, 0, 0, 1, &pressed, &released);
    CHECK(held == 0 && pressed == EVO_MEDIA_NEXT_CHAPTER);
    held = evo_media_remote_poll(&remote, 5900, 0, held, 1, &pressed, &released);
    CHECK(held == 0 && pressed == 0);
    sample(0, 0);
    sample(0, 0x17);
    held = evo_media_remote_poll(&remote, 5901, 0, held, 1, &pressed, &released);
    CHECK(held == EVO_MEDIA_REWIND && pressed == EVO_MEDIA_REWIND);
    sample(0, 0);
    held = evo_media_remote_poll(&remote, 6000, 0, held, 1, &pressed, &released);
    CHECK(held == 0 && pressed == 0);
    sample(0, 0x17);
    held = evo_media_remote_poll(&remote, 6140, 0, held, 1, &pressed, &released);
    CHECK(held == 0 && pressed == EVO_MEDIA_PREV_CHAPTER);
    sample(0, 0);
    sample(0, 0x18);
    held = evo_media_remote_poll(&remote, 6150, 0, held, 1, &pressed, &released);
    CHECK(held == EVO_MEDIA_FORWARD && pressed == EVO_MEDIA_FORWARD);
    sample(0, 0);
    sample(0, 0x18);
    held = evo_media_remote_poll(&remote, 6650, 0, held, 1, &pressed, &released);
    CHECK(held == EVO_MEDIA_FORWARD && pressed == EVO_MEDIA_FORWARD);

    sample(0, 0);
    held = evo_media_remote_poll(&remote, 6700, 0, held, 1, &pressed, &released);
    CHECK(held == 0 && pressed == 0);
    sample(0, 0x18);
    held = evo_media_remote_poll(&remote, 7100, 0, held, 1, &pressed, &released);
    CHECK(held == EVO_MEDIA_FORWARD && pressed == EVO_MEDIA_FORWARD);
    sample(0, 0);
    sample(0, 0x18);
    held = evo_media_remote_poll(&remote, 7150, 0, held, 0, &pressed, &released);
    CHECK(held == EVO_MEDIA_FORWARD && pressed == EVO_MEDIA_FORWARD);

    evo_media_remote_close(&remote);
    CHECK(closed == 2);

    /* Both ports open: their keys merge, and letting go on one keeps the
     * other's held. */
    type16_opens = 1;
    open_attempts = 0;
    evo_media_remote_init(&remote, 7, system_screen);
    sample_on(0, up, 0);
    sample_on(1, 0, 0x0d);
    held = evo_media_remote_poll(&remote, 0, 0, 0, 0, &pressed, &released);
    CHECK(open_attempts == 2 && remote.port[0].handle == 41 && remote.port[1].handle == 42);
    CHECK(remote.port[0].open_step == 1 && remote.port[1].open_step == 3);
    CHECK(held == (up | cross) && pressed == (up | cross));
    sample_on(1, 0, 0);
    held = evo_media_remote_poll(&remote, 1, 0, held, 0, &pressed, &released);
    CHECK(held == up && released == cross && pressed == 0);
    sample_on(0, 0, 0);
    held = evo_media_remote_poll(&remote, 2, 0, held, 0, &pressed, &released);
    CHECK(held == 0 && released == up);

    /* Bit 31 while EVO has the screen (the system says so): the key counts. */
    screen_owned = 0;
    sample_on(0, 0x80000000u, 0x2d);
    evo_media_remote_poll(&remote, 3, 0, 0, 0, &pressed, &released);
    CHECK(pressed == EVO_MEDIA_PLAY_PAUSE && screen_asks == 1);
    sample_on(0, 0, 0);
    evo_media_remote_poll(&remote, 4, 0, 0, 0, &pressed, &released);
    CHECK(screen_asks == 1);   /* asked only for bit-31 samples */
    /* Bit 31 with the PS menu up: held back until let go, even after the
     * menu has gone. */
    screen_owned = 1;
    sample_on(0, 0x80000000u, 0x0d);
    held = evo_media_remote_poll(&remote, 5, 0, 0, 0, &pressed, &released);
    CHECK(held == 0 && pressed == 0);
    screen_owned = 0;
    sample_on(0, 0, 0x0d);
    held = evo_media_remote_poll(&remote, 6, 0, held, 0, &pressed, &released);
    CHECK(held == 0 && pressed == 0);
    sample_on(0, 0, 0);
    sample_on(0, 0, 0x0d);
    held = evo_media_remote_poll(&remote, 7, 0, held, 0, &pressed, &released);
    CHECK(held == cross && pressed == cross);
    evo_media_remote_close(&remote);
    CHECK(closed == 4);

    puts("  Media Remote mappings, both ports, overlay check and chapter double taps [ PASS ]");
    return 1;
}
