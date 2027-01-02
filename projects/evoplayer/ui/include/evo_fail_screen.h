/*
 * evo_fail_screen.h - the screen EVO shows when its interface cannot start.
 *
 * Every EVO screen is drawn by the kit (ui_kit/). If the kit does not start
 * (its fonts or shaders are missing, the GPU batch will not initialise, or
 * /mnt/usb0/evo_no_hui asks for this screen on purpose), EVO draws this
 * instead: plain text from an 8x8 bitmap font, written straight into the UI
 * buffer, so it depends on nothing the kit needs. The reason is logged too.
 */
#ifndef EVO_FAIL_SCREEN_H
#define EVO_FAIL_SCREEN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Fill `fb` (w x h, 0xAABBGGRR, opaque) with the error screen: what failed,
 * `reason`, and how to close EVO. Text outside ASCII shows as '?'. */
void evo_fail_screen_draw(uint32_t *fb, int w, int h, const char *reason);

#ifdef __cplusplus
}
#endif

#endif
