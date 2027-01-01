/*
 * evo_deint.h - in-place deinterlacing of one woven frame (#188).
 *
 * An interlaced picture (broadcast 1080i, DVB/IPTV MPEG-2 and H.264) holds two
 * fields, two moments 1/50 s apart, on alternate lines. Where the picture
 * moves, the lines disagree and show as a comb. evo_deint keeps the top field
 * as it is and rebuilds each bottom-field line only where it combs: there it is
 * interpolated from the lines above and below along the edge direction (ELA).
 * Still areas keep their full vertical detail, which a plain line blend loses.
 *
 * One frame in, one frame out, at the frame rate (25 fps for 1080i50).
 */
#ifndef EVO_DEINT_H
#define EVO_DEINT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One 8-bit plane, in place. `step` is the distance in bytes between two
 * samples of the same component: 1 for a Y or planar U/V plane, 2 for the
 * interleaved UV plane of NV12. `width` is in bytes. Returns the number of
 * samples it rebuilt (combed), for the log. */
uint32_t evo_deint_plane(uint8_t *plane, int stride, int width, int rows, int step);

#ifdef __cplusplus
}
#endif

#endif
