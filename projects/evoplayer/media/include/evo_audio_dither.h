#ifndef EVO_AUDIO_DITHER_H
#define EVO_AUDIO_DITHER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EVO_AUDIO_DITHER_MAX_CHANNELS 8

/* Noise state of one output stream. All zero is a valid start. */
typedef struct {
    uint32_t seed;
    float    last[EVO_AUDIO_DITHER_MAX_CHANNELS];
} evo_audio_dither;

/**
 * Interleaved float PCM to S16 with high-passed triangular (TPDF) dither.
 *
 * Out-of-range samples are clamped. A sample that is exactly zero stays zero, so
 * silence and the channels a source does not have carry no noise.
 */
void evo_audio_dither_s16(evo_audio_dither *d, const float *in, int16_t *out,
                          int frames, int channels);

#ifdef __cplusplus
}
#endif

#endif /* EVO_AUDIO_DITHER_H */
