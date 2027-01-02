#ifndef EVO_PCM_BLOCK_H
#define EVO_PCM_BLOCK_H

#include <stdint.h>
#include <string.h>

/* One SPSC slot owns an entire port submission. The last submission can
 * carry fewer media frames than the hardware quantum. */
#define EVO_AUDIO_MAX_CH 8
#define AUDIO_BLOCK_SAMPLES 2048
#define AUDIO_QUEUE_BLOCKS 4

typedef struct evo_pcm_block {
    float data[AUDIO_BLOCK_SAMPLES * EVO_AUDIO_MAX_CH];
    unsigned frames;
} evo_pcm_block;

static inline unsigned evo_pcm_append(evo_pcm_block *block, unsigned offset,
                                      const float *src, unsigned frames, unsigned channels)
{
    if (!block || !src || !channels || channels > EVO_AUDIO_MAX_CH || offset >= AUDIO_BLOCK_SAMPLES)
        return 0;
    unsigned room = AUDIO_BLOCK_SAMPLES - offset;
    unsigned take = frames < room ? frames : room;
    memcpy(block->data + offset * channels, src, take * channels * sizeof(*src));
    block->frames = offset + take;
    return take;
}

static inline void evo_pcm_pad(evo_pcm_block *block, unsigned channels)
{
    if (block->frames < AUDIO_BLOCK_SAMPLES && channels <= EVO_AUDIO_MAX_CH)
        memset(block->data + block->frames * channels, 0,
               (AUDIO_BLOCK_SAMPLES - block->frames) * channels * sizeof(float));
}

/* Decoders may overshoot full scale. Limit here, so the port never has to
 * interpret values outside its range. A NaN becomes silence. */
static inline float evo_pcm_limit(float v)
{
    return v >= 1.0f ? 1.0f : v <= -1.0f ? -1.0f : v == v ? v : 0.0f;
}

static inline void evo_pcm_from_s16(float *dst, const int16_t *src, unsigned samples)
{
    for (unsigned i = 0; i < samples; ++i)
        dst[i] = (float)src[i] * (1.0f / 32768.0f);
}

/* For a port that refuses float. Samples that began as 16 bits return
 * unchanged. */
static inline void evo_pcm_to_s16(int16_t *dst, const float *src, unsigned samples)
{
    for (unsigned i = 0; i < samples; ++i) {
        float v = evo_pcm_limit(src[i]) * 32768.0f;
        int n = (int)(v + (v < 0.0f ? -0.5f : 0.5f));
        dst[i] = (int16_t)(n > 32767 ? 32767 : n);
    }
}

/* AudioOut reports errors as negative results. Never credit padding or
 * emergency silence to the media timeline. */
static inline unsigned evo_pcm_accepted(const evo_pcm_block *block, int result)
{
    return result < 0 || !block ? 0 : block->frames;
}

/* Estimate position within the most recently accepted quantum. Do not
 * extrapolate across an underrun. Hardware latency is not observable here. */
static inline int64_t evo_pcm_position(int64_t start, int64_t end, uint64_t accepted,
                                       uint64_t now, unsigned frames)
{
    if (!frames || end <= start || now <= accepted)
        return start;
    uint64_t elapsed = now - accepted;
    uint64_t duration = ((uint64_t)frames * 1000000 + 24000) / 48000;
    if (elapsed >= duration)
        return end;
    return start + (int64_t)(elapsed * (uint64_t)(end - start) / duration);
}

#endif
