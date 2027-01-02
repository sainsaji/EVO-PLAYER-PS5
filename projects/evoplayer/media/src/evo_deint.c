/*
 * evo_deint.c - motion-adaptive deinterlacing at the field rate. See evo_deint.h.
 *
 * The filter is BWDIF (Thomas Mundt, FFmpeg libavfilter/vf_bwdif.c, LGPL 2.1+):
 * yadif's temporal and spatial checks with the w3fdif interpolation filters.
 * Rewritten without branches so that the compiler can vectorise the rows. The
 * output matches FFmpeg's sample for sample.
 */
#include "evo_deint.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

static inline int imin(int a, int b) { return a < b ? a : b; }
static inline int imax(int a, int b) { return a > b ? a : b; }
static inline int iabs(int a) { return a < 0 ? -a : a; }

/* One missing row. `s` is the row distance within the whole picture, in
 * samples. The row's own field lines sit at +-1 and +-3, the other field's at
 * 0, +-2 and +-4. `taps`: 2 full filter, 1 near the edge, 0 at the edge. */
#define DEINT_ROW(NAME, T, MAXV)                                                        \
static inline __attribute__((always_inline))                                            \
void NAME(T *restrict dst, const T *prev, const T *cur, const T *next,                  \
                 int w, ptrdiff_t s, ptrdiff_t up, ptrdiff_t dn, int second, int taps)  \
{                                                                                       \
    const T *p2 = second ? cur : prev, *n2 = second ? next : cur;                       \
    const ptrdiff_t s2 = taps ? 2 * s : 0, s3 = taps == 2 ? 3 * s : 0,                  \
                    s4 = taps == 2 ? 4 * s : 0;                                         \
    for (int x = 0; x < w; ++x) {                                                       \
        const int c = cur[x + up], e = cur[x + dn];                                     \
        const int d = (p2[x] + n2[x]) >> 1;                                             \
        const int td0 = iabs(p2[x] - n2[x]);                                            \
        const int td1 = (iabs(prev[x + up] - c) + iabs(prev[x + dn] - e)) >> 1;         \
        const int td2 = (iabs(next[x + up] - c) + iabs(next[x + dn] - e)) >> 1;         \
        const int still = imax(imax(td0 >> 1, td1), td2);                               \
        int diff = still;                                                               \
        if (taps) {                                                                     \
            const int b = ((p2[x - s2] + n2[x - s2]) >> 1) - c;                         \
            const int f = ((p2[x + s2] + n2[x + s2]) >> 1) - e;                         \
            const int dc = d - c, de = d - e;                                           \
            const int hi = imax(imax(de, dc), imin(b, f));                              \
            const int lo = imin(imin(de, dc), imax(b, f));                              \
            diff = imax(imax(diff, lo), -hi);                                           \
        }                                                                               \
        int v;                                                                          \
        if (taps == 2) {                                                                \
            const int far = cur[x - s3] + cur[x + s3];                                  \
            const int moving = (((5570 * (p2[x] + n2[x])                                \
                - 3801 * (p2[x - s2] + n2[x - s2] + p2[x + s2] + n2[x + s2])            \
                + 1016 * (p2[x - s4] + n2[x - s4] + p2[x + s4] + n2[x + s4])) >> 2)     \
                + 4309 * (c + e) - 213 * far) >> 13;                                    \
            const int spatial = (5077 * (c + e) - 981 * far) >> 13;                     \
            v = iabs(c - e) > td0 ? moving : spatial;                                   \
        } else {                                                                        \
            v = (c + e) >> 1;                                                           \
        }                                                                               \
        v = imin(imax(v, d - diff), d + diff);                                          \
        v = still ? v : d;                                                              \
        dst[x] = (T)imin(imax(v, 0), MAXV);                                             \
    }                                                                                   \
}

/* No other picture to read: the last one of a stream. */
#define DEINT_INTRA(NAME, T, MAXV)                                                      \
static void NAME(T *restrict dst, const T *cur, int w, ptrdiff_t up, ptrdiff_t dn,      \
                 ptrdiff_t up3, ptrdiff_t dn3)                                          \
{                                                                                       \
    for (int x = 0; x < w; ++x) {                                                       \
        const int v = (5077 * (cur[x + up] + cur[x + dn])                               \
                       - 981 * (cur[x + up3] + cur[x + dn3])) >> 13;                    \
        dst[x] = (T)imin(imax(v, 0), MAXV);                                             \
    }                                                                                   \
}

DEINT_ROW(row8, uint8_t, 255)
DEINT_ROW(row16, uint16_t, 65535)
DEINT_INTRA(intra8, uint8_t, 255)
DEINT_INTRA(intra16, uint16_t, 65535)

void evo_deint_plane(uint8_t *dst, int dst_stride, const uint8_t *prev, const uint8_t *cur,
                     const uint8_t *next, int stride, int width, int rows,
                     int sixteen_bit, int parity, int second, int intra)
{
    const int bytes = sixteen_bit ? 2 : 1;
    const ptrdiff_t s = stride / bytes;
    for (int y = 0; y < rows; ++y) {
        uint8_t *out = dst + (ptrdiff_t)y * dst_stride;
        const ptrdiff_t at = (ptrdiff_t)y * stride;
        if (!((y ^ parity) & 1) || rows < 2) {
            memcpy(out, cur + at, (size_t)width * bytes);
            continue;
        }
        const ptrdiff_t up = y ? -s : s, dn = y + 1 < rows ? s : -s;
        if (intra) {
            const ptrdiff_t up3 = y > 2 ? -3 * s : up, dn3 = y + 3 < rows ? 3 * s : dn;
            if (sixteen_bit)
                intra16((uint16_t *)out, (const uint16_t *)(cur + at), width, up, dn, up3, dn3);
            else
                intra8(out, cur + at, width, up, dn, up3, dn3);
            continue;
        }
        const int taps = y < 2 || y + 3 > rows ? 0 : y < 4 || y + 5 > rows ? 1 : 2;
        /* Constant `taps` gives the compiler one plain loop per case. */
#define ROW(taps)                                                                       \
        do {                                                                            \
            if (sixteen_bit)                                                            \
                row16((uint16_t *)out, (const uint16_t *)(prev + at),                   \
                      (const uint16_t *)(cur + at), (const uint16_t *)(next + at),      \
                      width, s, up, dn, second, taps);                                  \
            else                                                                        \
                row8(out, prev + at, cur + at, next + at, width, s, up, dn, second,     \
                     taps);                                                             \
        } while (0)
        if (taps == 2)
            ROW(2);
        else if (taps == 1)
            ROW(1);
        else
            ROW(0);
#undef ROW
    }
}

/* Does the picture hold two moments? Where it does and something moves, a line
 * differs more from the lines next to it (the other field) than from the lines
 * two away (its own field). In a film frame it is the other way round. Compared
 * per block of 32 x 16 samples, so that a small moving caption is enough and
 * fine detail elsewhere does not hide it. */
#define BLOCK_SUMS(NAME, T)                                                             \
static void NAME(const T *c, ptrdiff_t s, int blocks, unsigned *near, unsigned *own)    \
{                                                                                       \
    for (int b = 0; b < blocks; ++b, c += 32) {                                         \
        unsigned n = 0, o = 0;                                                          \
        for (int x = 0; x < 32; ++x) {                                                  \
            const int v = c[x];                                                         \
            n += (unsigned)(iabs(v - c[x - s]) + iabs(v - c[x + s]));                   \
            o += (unsigned)(iabs(v - c[x - 2 * s]) + iabs(v - c[x + 2 * s]));           \
        }                                                                               \
        near[b] += n;                                                                   \
        own[b] += o;                                                                    \
    }                                                                                   \
}
BLOCK_SUMS(sums8, uint8_t)
BLOCK_SUMS(sums16, uint16_t)

int evo_deint_combed(const uint8_t *luma, int stride, int width, int rows, int sixteen_bit)
{
    enum { MAX_BLOCKS = 256 };
    const ptrdiff_t s = stride / (sixteen_bit ? 2 : 1);
    const int blocks = imin(width / 32, MAX_BLOCKS);
    const unsigned margin = sixteen_bit ? 8192u : 2048u;
    int found = 0;
    for (int top = 0; top + 18 <= rows; top += 16) {
        unsigned near[MAX_BLOCKS] = { 0 }, own[MAX_BLOCKS] = { 0 };
        for (int y = top + 3; y < top + 16; y += 4) {
            const uint8_t *p = luma + (ptrdiff_t)y * stride;
            if (sixteen_bit)
                sums16((const uint16_t *)p, s, blocks, near, own);
            else
                sums8(p, s, blocks, near, own);
        }
        for (int b = 0; b < blocks; ++b)
            found += 4u * near[b] > 5u * own[b] + margin;
        if (found > 3)
            return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------------ */

typedef struct deint_picture {
    uint8_t *mem;
    size_t   cap;
    pp_frame f;
    int      valid;
} deint_picture;

struct evo_deint {
    deint_picture pic[3];       /* ring: previous, current, next */
    int      at;                /* index of the current picture */
    int      active;
    int      fields_out;        /* pictures already made from the current one */
    int      comb;              /* the current picture needs the filter */
    int64_t  half_us;           /* last known field duration */
    uint8_t *out;
    size_t   out_cap;
};

evo_deint *evo_deint_create(void)
{
    evo_deint *d = calloc(1, sizeof(*d));
    if (d)
        evo_deint_reset(d);
    return d;
}

void evo_deint_destroy(evo_deint *d)
{
    if (!d)
        return;
    for (int i = 0; i < 3; ++i)
        free(d->pic[i].mem);
    free(d->out);
    free(d);
}

void evo_deint_reset(evo_deint *d)
{
    if (!d)
        return;
    for (int i = 0; i < 3; ++i)
        d->pic[i].valid = 0;
    d->at = 0;
    d->active = 0;
    d->fields_out = 0;
    d->comb = -1;
    d->half_us = 20000;
}

int evo_deint_active(const evo_deint *d)
{
    return d && d->active;
}

static int plane_count(const pp_frame *f) { return f->format == PP_FRAME_YUV420P ||
                                                   f->format == PP_FRAME_YUV420P10 ? 3 : 2; }
static int is_wide(const pp_frame *f) { return f->format == PP_FRAME_YUV420P10 ||
                                               f->format == PP_FRAME_NV12_10; }

/* Samples per row and rows of one plane. */
static void plane_size(const pp_frame *f, int i, int *w, int *h)
{
    const int cw = ((int)f->width + 1) / 2;
    *w = !i ? (int)f->width : plane_count(f) == 3 ? cw : 2 * cw;
    *h = !i ? (int)f->height : ((int)f->height + 1) / 2;
}

/* Lay the planes of `f` out in `mem`, rows aligned for the GPU copy. */
static int layout(pp_frame *f, uint8_t **mem, size_t *cap)
{
    const int bytes = is_wide(f) ? 2 : 1;
    size_t total = 0, off[3] = { 0, 0, 0 };
    int w, h;
    for (int i = 0; i < plane_count(f); ++i) {
        plane_size(f, i, &w, &h);
        f->strides[i] = (w * bytes + 63) & ~63;
        off[i] = total;
        total += (size_t)f->strides[i] * (size_t)h;
    }
    if (total > *cap) {
        uint8_t *grown = realloc(*mem, total);
        if (!grown)
            return -1;
        *mem = grown;
        *cap = total;
    }
    for (int i = 0; i < 4; ++i)
        f->planes[i] = i < plane_count(f) ? *mem + off[i] : NULL;
    f->coded_height = 0;
    f->native_refs = NULL;
    return 0;
}

int evo_deint_push(evo_deint *d, const pp_frame *in)
{
    if (!d || !in || (in->format != PP_FRAME_NV12 && in->format != PP_FRAME_YUV420P &&
                      in->format != PP_FRAME_YUV420P10 && in->format != PP_FRAME_NV12_10))
        return -1;
    const pp_frame *near = &d->pic[(d->at + 1) % 3].f;
    if (d->pic[(d->at + 1) % 3].valid &&
        (near->width != in->width || near->height != in->height || near->format != in->format))
        evo_deint_reset(d);         /* a new size starts over */

    const int oldest = (d->at + 2) % 3;
    deint_picture *p = &d->pic[oldest];
    p->f = *in;
    p->valid = 0;
    if (layout(&p->f, &p->mem, &p->cap) != 0)
        return -1;
    for (int i = 0; i < plane_count(in); ++i) {
        int w, h;
        plane_size(in, i, &w, &h);
        const size_t row = (size_t)w * (is_wide(in) ? 2u : 1u);
        for (int y = 0; y < h; ++y)
            memcpy((uint8_t *)p->f.planes[i] + (ptrdiff_t)y * p->f.strides[i],
                   in->planes[i] + (ptrdiff_t)y * in->strides[i], row);
    }
    p->valid = 1;
    d->active |= in->interlaced != 0;
    d->at = (d->at + 1) % 3;        /* the old "next" is current now */
    d->fields_out = 0;
    d->comb = -1;
    return 0;
}

int evo_deint_pull(evo_deint *d, pp_frame *out, int last)
{
    if (!d || !out)
        return 0;
    deint_picture *cur = &d->pic[d->at], *next = &d->pic[(d->at + 1) % 3];
    const int done = cur->valid && d->comb >= 0 && d->fields_out > d->comb;
    if (last && next->valid && (done || !cur->valid)) {
        /* No picture follows. Step to the last one. */
        d->pic[(d->at + 2) % 3].valid = 0;
        d->at = (d->at + 1) % 3;
        d->fields_out = 0;
        d->comb = -1;
        cur = next;
        next = &d->pic[(d->at + 1) % 3];
    }
    if (!cur->valid || (!next->valid && !last))
        return 0;
    if (d->comb < 0)
        d->comb = cur->f.interlaced &&
                  evo_deint_combed(cur->f.planes[0], cur->f.strides[0], (int)cur->f.width,
                                   (int)cur->f.height, is_wide(&cur->f));
    if (d->fields_out > d->comb)
        return 0;
    if (!d->comb) {
        *out = cur->f;
        out->interlaced = 0;
        ++d->fields_out;
        return 1;
    }

    const deint_picture *prev = &d->pic[(d->at + 2) % 3];
    const pp_frame *p = prev->valid ? &prev->f : &cur->f;
    const pp_frame *n = next->valid ? &next->f : &cur->f;
    if (next->valid && next->f.pts_us != INT64_MIN && cur->f.pts_us != INT64_MIN) {
        const int64_t gap = next->f.pts_us - cur->f.pts_us;
        if (gap > 0 && gap <= 100000)
            d->half_us = gap / 2;
    }
    const int second = d->fields_out;
    const int top_first = cur->f.interlaced != 2;
    pp_frame f = cur->f;
    if (layout(&f, &d->out, &d->out_cap) != 0) {
        *out = cur->f;              /* memory is short: show it woven */
        d->fields_out = 2;
        out->interlaced = 0;
        return 1;
    }
    for (int i = 0; i < plane_count(&f); ++i) {
        int w, h;
        plane_size(&f, i, &w, &h);
        evo_deint_plane((uint8_t *)f.planes[i], f.strides[i], p->planes[i], cur->f.planes[i],
                        n->planes[i], f.strides[i], w, h, is_wide(&f),
                        top_first ^ !second, second, !next->valid && second);
    }
    f.interlaced = 0;
    if (second && f.pts_us != INT64_MIN)
        f.pts_us += d->half_us;
    *out = f;
    ++d->fields_out;
    return 1;
}
