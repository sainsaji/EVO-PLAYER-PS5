/*
 * evo_av_speed.h - rate match by speed (experimental, part of MATCH VIDEO
 * FRAME RATE).
 *
 * When the panel cannot be switched to the video's own rate, a film still
 * plays evenly if the refresh is a whole multiple of its frame rate:
 * 23.976 fps on 119.88 Hz is exactly 5 refreshes a frame. A 24.000 fps file
 * on the same 119.88 Hz is 0.1 % off, so one frame in every thousand is held
 * a refresh longer - a visible hitch about every 42 s. 30 and 60 fps web video
 * on a 59.94 / 119.88 Hz output has the same problem.
 *
 * The cure players such as mpv (display-resample) and the PAL-speedup
 * tradition use: play the file that 0.1 % slower, so every frame lasts the
 * same whole number of refreshes, and resample the audio by the same ratio
 * so sync holds. 0.1 % is 1.7 cents of pitch, far below what anyone hears.
 *
 * Only a frame rate that is one of the standard rates (within 0.004 fps, so
 * 23.976 and 24 stay apart) and lands within 0.15 % of a multiple of the
 * refresh is touched; anything else plays at normal speed. Pure and
 * header-only so the host tests can pin it.
 */
#ifndef EVO_AV_SPEED_H
#define EVO_AV_SPEED_H

#include <math.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EVO_AV_SPEED_MAX_DEV 0.0015

/* `fps` snapped to the standard rate it reports, or 0 when it is none. */
static inline double evo_av_standard_fps(double fps)
{
    static const double k_rates[] = {
        24000.0 / 1001.0, 24.0, 25.0, 30000.0 / 1001.0, 30.0,
        48.0, 50.0, 60000.0 / 1001.0, 60.0,
    };
    for (unsigned i = 0; i < sizeof k_rates / sizeof k_rates[0]; ++i)
        if (fabs(fps - k_rates[i]) < 0.004)
            return k_rates[i];
    return 0.0;
}

/*
 * The playback speed that makes every frame last a whole number of refreshes
 * on a `hz` panel: hz / (k * fps) for the k in 1..6 that lands within
 * EVO_AV_SPEED_MAX_DEV of 1, else 1.0 (also when it is already exact).
 */
static inline double evo_av_speed_for(double fps, double hz)
{
    const double f = evo_av_standard_fps(fps);
    if (!(f > 0.0) || !(hz > 1.0))
        return 1.0;
    for (int k = 1; k <= 6; ++k) {
        const double r = hz / ((double)k * f);
        if (fabs(r - 1.0) <= EVO_AV_SPEED_MAX_DEV)
            return fabs(r - 1.0) < 1e-6 ? 1.0 : r;
    }
    return 1.0;
}

#ifdef __cplusplus
}
#endif

#endif /* EVO_AV_SPEED_H */
