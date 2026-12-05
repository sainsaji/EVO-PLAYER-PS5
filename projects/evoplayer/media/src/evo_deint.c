/*
 * evo_deint.c - in-place deinterlacing of one woven frame (#188).
 * See evo_deint.h. Pure C, no libc beyond what EVO already imports.
 */
#include "evo_deint.h"

#include <stddef.h>

/* A bottom-field sample combs when it lies outside the range of the top-field
 * samples just above and below it, by more than kCombMargin, while the
 * bottom-field samples two lines up and down agree with it to within
 * kFieldAgree. The second test keeps a still one-line detail (text, a thin
 * horizontal line), which also lies outside its neighbours, but on its own. */
enum { kCombMargin = 10, kFieldAgree = 24 };

static inline int iabs(int v) { return v < 0 ? -v : v; }
static inline int imin(int a, int b) { return a < b ? a : b; }
static inline int imax(int a, int b) { return a > b ? a : b; }

/* Edge-directed interpolation between the line above (a) and below (b) at x:
 * of the directions -2..2 samples, the pair that differs least. */
static inline uint8_t ela(const uint8_t *a, const uint8_t *b, int x, int width, int step)
{
    int best = iabs((int)a[x] - (int)b[x]);
    int val = ((int)a[x] + (int)b[x] + 1) >> 1;
    for (int d = 1; d <= 2; ++d) {
        const int o = d * step;
        if (x - o < 0 || x + o >= width)
            break;
        const int c1 = iabs((int)a[x - o] - (int)b[x + o]);
        if (c1 < best) { best = c1; val = ((int)a[x - o] + (int)b[x + o] + 1) >> 1; }
        const int c2 = iabs((int)a[x + o] - (int)b[x - o]);
        if (c2 < best) { best = c2; val = ((int)a[x + o] + (int)b[x - o] + 1) >> 1; }
    }
    return (uint8_t)val;
}

uint32_t evo_deint_plane(uint8_t *plane, int stride, int width, int rows, int step)
{
    if (!plane || stride <= 0 || width <= 0 || rows < 3 || (step != 1 && step != 2))
        return 0;
    uint32_t rebuilt = 0;
    /* The top field (even rows) is never written, so reading it while the
     * bottom field (odd rows) is rebuilt in place is safe. */
    for (int y = 1; y < rows; y += 2) {
        uint8_t *c = plane + (size_t)y * (size_t)stride;
        const uint8_t *a = c - stride;
        if (y + 1 >= rows)
            break;   /* the last line has nothing below to test against: left as is */
        const uint8_t *b = c + stride;
        const uint8_t *up = y >= 2 ? c - 2 * stride : NULL;          /* same field */
        const uint8_t *dn = y + 2 < rows ? c + 2 * stride : NULL;
        for (int x = 0; x < width; ++x) {
            const int v = c[x];
            const int lo = imin(a[x], b[x]) - kCombMargin;
            const int hi = imax(a[x], b[x]) + kCombMargin;
            if (v >= lo && v <= hi)
                continue;                              /* fits between its neighbours */
            const int agree_up = !up || iabs(v - (int)up[x]) <= kFieldAgree;
            const int agree_dn = !dn || iabs(v - (int)dn[x]) <= kFieldAgree;
            if (!agree_up && !agree_dn)
                continue;                              /* a lone detail, not a comb */
            c[x] = ela(a, b, x, width, step);
            ++rebuilt;
        }
    }
    return rebuilt;
}
