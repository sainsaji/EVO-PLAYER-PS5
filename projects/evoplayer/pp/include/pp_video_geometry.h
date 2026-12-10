#ifndef PP_VIDEO_GEOMETRY_H
#define PP_VIDEO_GEOMETRY_H

#include <math.h>

#include "pp_frame.h"

/* Quad half-extents in normalized display coordinates. Sample aspect affects
 * the quad only. Visible dimensions still bound texture reads. */
static inline void pp_video_quad_scale(int width, int height, float sample_aspect,
                                       int output_width, int output_height,
                                       int view_mode, float *sx, float *sy)
{
    *sx = *sy = 1.0f;
    if (view_mode == PP_ASPECT_STRETCH || width <= 0 || height <= 0 ||
        output_width <= 0 || output_height <= 0)
        return;

    if (!(sample_aspect > 0.0f) || !isfinite(sample_aspect))
        sample_aspect = 1.0f;
    const double video_aspect = (double)width * sample_aspect / height;
    const double output_aspect = (double)output_width / output_height;

    if (view_mode == PP_ASPECT_FIT) {
        if (video_aspect > output_aspect) *sy = (float)(output_aspect / video_aspect);
        else *sx = (float)(video_aspect / output_aspect);
    } else {
        if (video_aspect > output_aspect) *sx = (float)(video_aspect / output_aspect);
        else *sy = (float)(output_aspect / video_aspect);
    }
}

#endif
