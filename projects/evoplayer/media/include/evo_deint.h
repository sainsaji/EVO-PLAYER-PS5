/*
 * evo_deint.h - motion-adaptive deinterlacing at the full field rate.
 *
 * An interlaced picture (broadcast 1080i, DVB/IPTV MPEG-2 and H.264) holds two
 * fields, two moments 1/50 or 1/60 s apart, on alternate lines. Each field
 * becomes a picture: its own lines stay untouched and the missing ones come
 * from the BWDIF filter, which reads the previous and next pictures and keeps
 * full vertical detail where nothing moves. 1080i50 plays at 50 pictures a
 * second, as it was filmed.
 *
 * A picture whose two fields show no comb (film broadcast as interlaced, a
 * still) is passed on whole, once.
 */
#ifndef EVO_DEINT_H
#define EVO_DEINT_H

#include <stdint.h>

#include "pp_frame.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct evo_deint evo_deint;

evo_deint *evo_deint_create(void);
void       evo_deint_destroy(evo_deint *d);
void       evo_deint_reset(evo_deint *d);        /* seek */

/* 1 after the first interlaced picture, until a reset. From then on every
 * picture goes through push() so that the order is kept. */
int evo_deint_active(const evo_deint *d);

/* Copy one decoded picture in display order (out->interlaced tells its kind).
 * Call only when pull() returned 0. Returns 0, or -1 when the format is not
 * 4:2:0 or memory is short. */
int evo_deint_push(evo_deint *d, const pp_frame *in);

/* Next finished picture, 1 or 0. It needs the following picture; `last` says
 * that none will come. The planes stay valid until the next push or pull. */
int evo_deint_pull(evo_deint *d, pp_frame *out, int last);

/* Exposed for tests. Rows with (y ^ parity) & 1 are rebuilt, the others
 * copied. `second` is 0 for the earlier field of `cur`. `width` is in samples
 * (interleaved chroma counts both), strides in bytes. */
void evo_deint_plane(uint8_t *dst, int dst_stride, const uint8_t *prev, const uint8_t *cur,
                     const uint8_t *next, int stride, int width, int rows,
                     int sixteen_bit, int parity, int second, int intra);
int  evo_deint_combed(const uint8_t *luma, int stride, int width, int rows, int sixteen_bit);

#ifdef __cplusplus
}
#endif

#endif
