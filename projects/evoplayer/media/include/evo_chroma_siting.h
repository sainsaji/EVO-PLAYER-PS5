/*
 * evo_chroma_siting.h - where a 4:2:0 stream puts its chroma samples, and the
 * texture-coordinate shift that makes the YUV->RGB pass read them there.
 *
 * The video pipelines sample the half-size chroma planes at the luma
 * coordinate. A texture lookup puts chroma texel j at the centre of its 2x2
 * luma block, so that lookup is only right for "centre" siting (MPEG-1, JPEG).
 * MPEG-2, H.264, HEVC, VP9 and AV1 default to "left" (the sample sits on the
 * even luma column), and UHD BT.2020 masters often say "top-left". Read as
 * centre-sited, their colour lands half a luma pixel to the right (and down),
 * which shows as colour fringes on sharp coloured edges and text.
 *
 * Pure and header-only so the host tests can check it without a GPU.
 */
#ifndef EVO_CHROMA_SITING_H
#define EVO_CHROMA_SITING_H

#include <libavutil/pixfmt.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Offset of the chroma sample from the centre of its 2x2 luma block, in luma
 * pixels: h = -0.5 left (co-sited with the even column), 0 centre; v = -0.5
 * top, 0 centre, +0.5 bottom. `unspecified_is_centre` picks the default for an
 * untagged stream: 0 for MPEG-2/H.264/HEVC/VP9/AV1 (left, the rule every
 * player follows), 1 for MPEG-1 and JPEG-style sources (centre).
 */
static inline void evo_chroma_siting_offsets(int av_chroma_location,
                                             int unspecified_is_centre,
                                             float *h, float *v)
{
    float oh = -0.5f, ov = 0.0f;   /* AVCHROMA_LOC_LEFT */
    switch (av_chroma_location) {
    case AVCHROMA_LOC_LEFT:        oh = -0.5f; ov =  0.0f; break;
    case AVCHROMA_LOC_CENTER:      oh =  0.0f; ov =  0.0f; break;
    case AVCHROMA_LOC_TOPLEFT:     oh = -0.5f; ov = -0.5f; break;
    case AVCHROMA_LOC_TOP:         oh =  0.0f; ov = -0.5f; break;
    case AVCHROMA_LOC_BOTTOMLEFT:  oh = -0.5f; ov =  0.5f; break;
    case AVCHROMA_LOC_BOTTOM:      oh =  0.0f; ov =  0.5f; break;
    default:
        if (unspecified_is_centre)
            oh = 0.0f;
        break;
    }
    if (h) *h = oh;
    if (v) *v = ov;
}

/*
 * The normalized UV shift to add to the luma coordinate for the chroma
 * lookup. The real chroma sample j sits at luma position 2j+1+h while the
 * texture puts it at 2j+1, so the value for luma position x is read at x - h.
 * `coded_w` / `coded_h` are the luma plane's texture size (the chroma planes
 * are exactly half of it), which is what the normalized coordinates span.
 * Left siting gives +0.5/coded_w, a quarter of a chroma texel.
 */
static inline void evo_chroma_uv_shift(float h, float v, int coded_w, int coded_h,
                                       float out[2])
{
    out[0] = coded_w > 0 ? -h / (float)coded_w : 0.0f;
    out[1] = coded_h > 0 ? -v / (float)coded_h : 0.0f;
}

#ifdef __cplusplus
}
#endif

#endif /* EVO_CHROMA_SITING_H */
