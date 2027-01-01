#ifndef EVO_AGC_UPSCALE_KEY_H
#define EVO_AGC_UPSCALE_KEY_H

#include "evo_agc_runtime.h"
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
static_assert(sizeof(float) == sizeof(uint32_t), "uv_bits expects 32-bit float");
#else
_Static_assert(sizeof(float) == sizeof(uint32_t), "uv_bits expects 32-bit float");
#endif

/* Typed reuse key for the upscaler's cached network output in the scratch
 * slots. Always populate via evo_agc_up_build_key() so any padding bytes stay
 * zeroed for memcmp(). Note: chroma siting is not present on this branch. */
typedef struct evo_agc_up_net_key {
    int      mode;
    int      net;
    int      ten_bit;        /* 0 today (no 10-bit upscale path on main yet) */
    uint32_t src_w;
    uint32_t src_h;
    int      x0;
    int      y0;
    int      x1;
    int      y1;
    uint32_t uv_bits[4];     /* exact IEEE-754 bytes of uv[0..3], no float sum */
    int      pipe_id;
    int      is_hdr;
    int      color_trc;
    int      deep_black;
    int      hdr_peak_nits;
    int      hdr_map_mode;
    int      restore;
    int      has_dovi;       /* 1 when a DoviParams block is bound (never reuses) */
} evo_agc_up_net_key_t;

static inline void evo_agc_up_build_key(evo_agc_up_net_key_t *out,
                                        int mode, int net, int ten_bit,
                                        uint32_t src_w, uint32_t src_h,
                                        int x0, int y0, int x1, int y1,
                                        const float uv[4],
                                        int pipe_id, int is_hdr, int color_trc,
                                        int deep_black, int hdr_peak_nits,
                                        int hdr_map_mode, int restore,
                                        int has_dovi)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    out->mode = mode;
    out->net = net;
    out->ten_bit = ten_bit ? 1 : 0;
    out->src_w = src_w;
    out->src_h = src_h;
    out->x0 = x0;
    out->y0 = y0;
    out->x1 = x1;
    out->y1 = y1;
    if (uv)
        memcpy(out->uv_bits, uv, sizeof(out->uv_bits));
    out->pipe_id = pipe_id;
    out->is_hdr = is_hdr ? 1 : 0;
    out->color_trc = color_trc;
    out->deep_black = deep_black;
    out->hdr_peak_nits = hdr_peak_nits;
    out->hdr_map_mode = hdr_map_mode;
    out->restore = restore ? 1 : 0;
    out->has_dovi = has_dovi ? 1 : 0;
}

static inline int evo_agc_up_key_reusable(const evo_agc_up_net_key_t *key)
{
    if (!key)
        return 0;
    if (key->mode == EVO_AGC_UPSCALE_OFF)
        return 0;
    /* AI Standard (net 0) never reuses: it sometimes draws a corrupted patch
     * (issue #293), which a reuse would hold on screen while paused. Sharp
     * also leaves net == 0 and stays reusable. */
    if (key->mode == EVO_AGC_UPSCALE_AI && key->net == 0)
        return 0;
    /* Never reuse while a Dolby Vision parameter block is bound. */
    if (key->has_dovi)
        return 0;
    return 1;
}

static inline int evo_agc_up_can_reuse(int net_valid, int64_t net_pts,
                                       const evo_agc_up_net_key_t *net_key,
                                       int64_t pts_us,
                                       const evo_agc_up_net_key_t *key)
{
    if (!net_valid || !net_key || !key)
        return 0;
    if (pts_us == INT64_MIN || net_pts != pts_us)
        return 0;
    if (!evo_agc_up_key_reusable(key))
        return 0;
    return memcmp(key, net_key, sizeof(*key)) == 0;
}

#ifdef __cplusplus
}
#endif

#endif /* EVO_AGC_UPSCALE_KEY_H */
