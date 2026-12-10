#ifndef PP_PAL_VRR_H
#define PP_PAL_VRR_H

#include <stdint.h>

/* Keep both 25 and 50 fps above the 48 Hz lower end of the VRR range.
 * A 25 fps stream is presented twice per picture. */
static inline int64_t pp_pal_vrr_period_us(double fps)
{
    if (fps >= 24.95 && fps <= 25.05)
        return (int64_t)(500000.0 / fps + 0.5);
    if (fps >= 49.90 && fps <= 50.10)
        return (int64_t)(1000000.0 / fps + 0.5);
    return 0;
}

/* Return the time to wait for this present. Re-anchor after a missed
 * period instead of issuing a burst of catch-up presents. */
static inline int64_t pp_pal_vrr_wait_us(int64_t *next, int64_t now, int64_t period)
{
    if (period <= 0) {
        *next = 0;
        return 0;
    }
    if (*next == 0 || now - *next >= period) {
        *next = now + period;
        return 0;
    }
    const int64_t delta = *next - now;
    *next += period;
    return delta > 0 ? delta : 0;
}

#endif
