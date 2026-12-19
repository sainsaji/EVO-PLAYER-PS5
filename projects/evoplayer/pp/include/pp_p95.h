#pragma once

#include <stdint.h>
#include <string.h>

/* Decode, publish and present all record the last 256 costs. Keep the
 * historical zero-based floor(0.95 * n) rank, even for small samples. */
static inline uint64_t pp_p95_us(const uint64_t *ring, uint32_t count)
{
    uint64_t tmp[256];
    const uint32_t n = count > 256 ? 256 : count;
    if (!n)
        return 0;
    memcpy(tmp, ring, n * sizeof(*tmp));
    for (uint32_t i = 1; i < n; ++i) {
        const uint64_t value = tmp[i];
        uint32_t j = i;
        while (j && tmp[j - 1] > value) {
            tmp[j] = tmp[j - 1];
            --j;
        }
        tmp[j] = value;
    }
    return tmp[n * 95u / 100u];
}
