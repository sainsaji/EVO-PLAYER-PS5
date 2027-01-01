#pragma once

#include <stddef.h>
#include <stdint.h>

/* The 8-bit PQ and HLG shaders take NV12. Keep Y untouched and pack
 * the two 4:2:0 chroma planes directly into the RG8 staging surface. */
static inline void evo_pack_uv8(uint8_t *dst, size_t pitch,
                                const uint8_t *u, size_t up, const uint8_t *v, size_t vp,
                                uint32_t width, uint32_t height)
{
    for (size_t y = 0; y < height; ++y) {
        for (size_t x = 0; x < width; ++x) {
            dst[y * pitch + 2 * x] = u[y * up + x];
            dst[y * pitch + 2 * x + 1] = v[y * vp + x];
        }
    }
}
