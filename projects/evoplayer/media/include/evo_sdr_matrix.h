#pragma once

#include <libavutil/pixfmt.h>

/* Only the two matrices supported by the 8-bit SDR shaders are explicit.
 * Preserve the resolution heuristic for unknown or unsupported tags. */
static inline int evo_sdr_use_709(int space, int height)
{
    switch (space) {
    case AVCOL_SPC_BT709: return 1;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M: return 0;
    default: return height > 576;
    }
}
