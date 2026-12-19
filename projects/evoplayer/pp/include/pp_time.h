#pragma once

#include <stdint.h>
#include <time.h>

/* Elapsed time only. Wall clock corrections must not move playback. */
static inline uint64_t pp_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000u;
}
