#ifndef EVO_AGC_PACK_UV_H
#define EVO_AGC_PACK_UV_H

#include <emmintrin.h>
#include <stdint.h>

/* The caller checks destination alignment for streaming stores and fences
 * once per plane. Return the first pixel needing a scalar-store flush. */
static inline uint32_t pack_uv_rg16_row(uint8_t *dst, const uint8_t *u,
                                        const uint8_t *v, uint32_t width, int nt)
{
    const uint32_t vec = width & ~7u;
    for (uint32_t x = 0; x < vec; x += 8u) {
        const __m128i a = _mm_loadu_si128((const __m128i *)(u + 2u * x));
        const __m128i b = _mm_loadu_si128((const __m128i *)(v + 2u * x));
        const __m128i lo = _mm_unpacklo_epi16(a, b);
        const __m128i hi = _mm_unpackhi_epi16(a, b);
        uint8_t *d = dst + 4u * x;
        if (nt) {
            _mm_stream_si128((__m128i *)d, lo);
            _mm_stream_si128((__m128i *)(d + 16), hi);
        } else {
            _mm_storeu_si128((__m128i *)d, lo);
            _mm_storeu_si128((__m128i *)(d + 16), hi);
        }
    }
    /* A source row can start on an odd byte. */
    for (uint32_t x = vec; x < width; ++x) {
        dst[4u * x]     = u[2u * x];
        dst[4u * x + 1] = u[2u * x + 1];
        dst[4u * x + 2] = v[2u * x];
        dst[4u * x + 3] = v[2u * x + 1];
    }
    return vec;
}

#endif
