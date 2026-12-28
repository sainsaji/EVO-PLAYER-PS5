/*
 * evo_audio_dither.c - float PCM to the S16 AudioOut port, with TPDF dither.
 *
 * Plain rounding leaves an error that follows the signal: distortion in quiet
 * passages and fade-outs. The difference of two consecutive uniform random numbers
 * is triangular and high-passed, and turns it into a steady noise floor.
 *
 * libswresample's own dither_method is not usable here. It mixes the noise into its
 * work buffers in place, and the buffers of output channels without a source (the
 * back pair when 5.1 goes to the 8-channel port) are never cleared again, so the
 * noise there grows for as long as the stream plays.
 */
#include "evo_audio_dither.h"

void evo_audio_dither_s16(evo_audio_dither *d, const float *in, int16_t *out,
                          int frames, int channels)
{
    if (!d || !in || !out || channels <= 0 || channels > EVO_AUDIO_DITHER_MAX_CHANNELS)
        return;

    for (int i = 0; i < frames; i++) {
        for (int c = 0; c < channels; c++) {
            d->seed = d->seed * 1664525u + 1013904223u;
            const float r = (float)(d->seed >> 8) * (1.0f / 16777216.0f);
            const float noise = r - d->last[c];
            d->last[c] = r;

            const float x = *in++;
            const double v = x == 0.0f ? 0.0 : (double)x * 32768.0 + noise;
            if (v >= 32767.0)
                *out++ = 32767;
            else if (v > -32768.0)
                *out++ = (int16_t)((int)(v + 32768.5) - 32768);   /* nearest, no libm */
            else
                *out++ = -32768;
        }
    }
}
