/*
 * evo_audio_dsp - EVO's own audio effects on decoded PCM (#402): night mode
 * (a compressor), dialogue boost (the centre channel; the mid signal's speech
 * band on stereo), a three-band EQ and a soft limiter. Lua `audio` plugins
 * only pick the values (presets); this does the work.
 *
 * Runs in audio_queue_push (evo_audio_out.c) on every decoded block, after
 * the speaker trims and before the volume boost. Bitstream passthrough never
 * gets there. With every value neutral it returns at once: the samples are
 * bit-identical to no DSP at all.
 *
 * Thread model: set/get run on the UI thread; process and reset on the audio
 * decode thread. A new setting is picked up at the start of the next block.
 * Interleave: S16, FL FR FC LFE BL BR SL SR for 8 channels (2 = FL FR).
 */
#ifndef EVO_AUDIO_DSP_H
#define EVO_AUDIO_DSP_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct evo_audio_dsp_params {
    int   night;          /* 0 off .. 100 strongest compression */
    float dialogue_db;    /* 0 .. +12 dB on dialogue */
    float bass_db;        /* -12 .. +12 dB, shelf at 120 Hz */
    float mid_db;         /* -12 .. +12 dB, bell at 1 kHz */
    float treble_db;      /* -12 .. +12 dB, shelf at 8 kHz */
} evo_audio_dsp_params_t;

/* NULL or all-neutral = off. Values are clamped to the ranges above. */
void evo_audio_dsp_set(const evo_audio_dsp_params_t *p);
void evo_audio_dsp_get(evo_audio_dsp_params_t *out);
int  evo_audio_dsp_active(void);

/* In place; frames * channels samples. rate in Hz (EVO's port: 48000). */
void evo_audio_dsp_process(int16_t *buf, int frames, int channels, int rate);
/* Forget filter and envelope state (a seek or a new file). */
void evo_audio_dsp_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* EVO_AUDIO_DSP_H */
