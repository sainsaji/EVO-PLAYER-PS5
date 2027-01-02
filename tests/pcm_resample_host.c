#include "evo_audio_resample.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

void evo_boot_log(const char *fmt, ...) { (void)fmt; }

static void check_layout(AVChannelLayout layout, int channels)
{
    AVFrame frame = {0};
    frame.format = AV_SAMPLE_FMT_S16;
    frame.ch_layout = layout;
    frame.sample_rate = 48000;
    assert(prospero_audio_resampler_configure(&frame, channels, NULL));
    SwrContext *swr = prospero_audio_resampler_ctx();
    assert(prospero_audio_resampler_configure(&frame, channels, NULL));
    assert(swr == prospero_audio_resampler_ctx());
    AVChannelLayout port = channels == 8 ? (AVChannelLayout)AV_CHANNEL_LAYOUT_7POINT1
                                         : (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;
    int16_t input[8] = {0};
    float output[8] = {0};
    const uint8_t *in[] = {(uint8_t *)input};
    uint8_t *out[] = {(uint8_t *)output};
    for (int i = 0; i < layout.nb_channels; ++i) {
        input[i] = i & 1 ? INT16_MAX : INT16_MIN;
        assert(swr_convert(swr, out, 1, in, 1) == 1);
        for (int j = 0; j < channels; ++j) {
            int same = av_channel_layout_channel_from_index(&layout, i) ==
                       av_channel_layout_channel_from_index(&port, j);
            assert(output[j] == (same ? input[i] / 32768.0f : 0));
        }
        input[i] = 0;
    }
    puts("PASS discrete channel impulses");
}

int main(void)
{
    check_layout((AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO, 2);
    check_layout((AVChannelLayout)AV_CHANNEL_LAYOUT_5POINT1, 8);
    check_layout((AVChannelLayout)AV_CHANNEL_LAYOUT_5POINT1_BACK, 8);
    check_layout((AVChannelLayout)AV_CHANNEL_LAYOUT_7POINT1, 8);
    int rates[] = {32000, 44100, 48000, 88200, 96000, 192000};
    for (unsigned r = 0; r < sizeof rates / sizeof rates[0]; ++r) {
        AVFrame frame = {0};
        frame.ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_MONO;
        frame.format = AV_SAMPLE_FMT_FLT;
        frame.sample_rate = rates[r];
        assert(prospero_audio_resampler_configure(&frame, 2, NULL));
        SwrContext *swr = prospero_audio_resampler_ctx();
        static float zeros[192000];
        static float pcm[49000 * 2];
        memset(pcm, 1, sizeof pcm);
        const uint8_t *in[] = {(uint8_t *)zeros};
        uint8_t *out[] = {(uint8_t *)pcm};
        int n = swr_convert(swr, out, 49000, in, rates[r]);
        assert(n > 0 && n <= 48000);
        out[0] += 2 * n * sizeof(float);
        n += swr_convert(swr, out, 49000 - n, NULL, 0);
        assert(n == 48000);
        for (int i = 0; i < n * 2; ++i)
            assert(pcm[i] == 0);
        printf("PASS %d Hz -> 48000 silent frames including drain\n", rates[r]);
    }
    prospero_audio_resampler_destroy();
}
