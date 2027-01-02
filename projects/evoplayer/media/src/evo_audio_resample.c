/*
 * evo_audio_resample.c — libswresample configuration for the audio-out path.
 *
 * The decoder owns the context. Rebuild only on input or port changes.
 */
#include "evo_audio_resample.h"

#include <math.h>
#include <string.h>

#include "evo_boot_log.h"

#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>

/* ---------------------------------------------------------------------------
 * EVO: surround output.
 *
 * Upstream hardcoded stereo everywhere - the AudioOut port was opened with
 * S16_STEREO and libswresample downmixed every layout to 2.0, so a 5.1 or 7.1
 * source lost its surround channels entirely.
 *
 * Verified on hardware (12.70, 5.1 system) by projects/audioout_test:
 *   - sceAudioOutOpen accepts S16_8CH (format 2) from a homebrew app slot
 *   - the PS5's channel interleave order matches FFmpeg's 7.1 order exactly:
 *         FL FR FC LFE BL BR SL SR
 *     confirmed one speaker at a time and with a clockwise rotation test
 *
 * The open port channel count (2 or 8) arrives as `out_channels`.
 * ------------------------------------------------------------------------ */

static SwrContext *prospero_audio_swr = NULL;

static AVChannelLayout prospero_audio_input_layout;
static int prospero_audio_input_layout_valid = 0;

static enum AVSampleFormat prospero_audio_input_format =
    AV_SAMPLE_FMT_NONE;

static int prospero_audio_input_rate = 0;
static int prospero_audio_output_channels = 0;
static const int prospero_audio_output_rate = PROSPERO_AUDIO_OUTPUT_RATE;

/*
 * Rate match by speed (evo_av_speed.h). The render thread sets the target;
 * the decode thread, which owns the SwrContext, applies it before each
 * convert with swr_set_compensation: over SPEED_COMP_DISTANCE output samples,
 * `delta` extra samples are made, so the output holds 1/speed times the
 * content. The compensation runs out after that distance, so it is re-armed
 * every half distance. The applied speed is what the audio clock scales by.
 */
#define SPEED_COMP_DISTANCE (48000 * 600)   /* 10 min of output: 2 ppm steps */
static _Atomic double prospero_audio_target_speed = 1.0;
static _Atomic double prospero_audio_applied_speed = 1.0;
static int64_t prospero_audio_comp_left = 0;

void prospero_audio_resampler_set_speed(double speed) {
    if (!(speed > 0.99 && speed < 1.01))
        speed = 1.0;
    prospero_audio_target_speed = speed;
}

double prospero_audio_resampler_get_speed(void) {
    return prospero_audio_applied_speed;
}

void prospero_audio_resampler_apply_speed(int out_samples_since_last) {
    if (!prospero_audio_swr)
        return;
    prospero_audio_comp_left -= out_samples_since_last;
    const double want = prospero_audio_target_speed;
    if (want == prospero_audio_applied_speed &&
        (want == 1.0 || prospero_audio_comp_left > SPEED_COMP_DISTANCE / 2))
        return;
    const int delta = (int)floor((double)SPEED_COMP_DISTANCE * (1.0 - want) + 0.5);
    /* swr_set_compensation turns the resampler on if the rates match. */
    if (swr_set_compensation(prospero_audio_swr, delta, SPEED_COMP_DISTANCE) < 0) {
        static int s_warned;
        if (!s_warned) {
            s_warned = 1;
            evo_boot_log("audio: speed %.5f refused by swresample, playing at 1.0", want);
        }
        prospero_audio_target_speed = 1.0;
        prospero_audio_applied_speed = 1.0;
        return;
    }
    if (want != prospero_audio_applied_speed)
        evo_boot_log("audio: rate match speed %.5f (delta %d per %d samples)",
                     want, delta, SPEED_COMP_DISTANCE);
    prospero_audio_applied_speed = want;
    prospero_audio_comp_left = SPEED_COMP_DISTANCE;
}


void prospero_audio_resampler_destroy(void) {
    /* A new context starts uncompensated: re-apply on its first convert. */
    prospero_audio_applied_speed = 1.0;
    prospero_audio_comp_left = 0;
    if (prospero_audio_swr) {
        swr_free(&prospero_audio_swr);
    }

    if (prospero_audio_input_layout_valid) {
        av_channel_layout_uninit(
            &prospero_audio_input_layout
        );

        prospero_audio_input_layout_valid = 0;
    }

    prospero_audio_input_format =
        AV_SAMPLE_FMT_NONE;

    prospero_audio_input_rate = 0;
    prospero_audio_output_channels = 0;
}


void prospero_audio_resampler_reset(void) {
    if (!prospero_audio_swr) {
        return;
    }

    swr_close(prospero_audio_swr);

    /* swr_init drops the compensation too. */
    prospero_audio_applied_speed = 1.0;
    prospero_audio_comp_left = 0;

    if (swr_init(prospero_audio_swr) < 0) {
        prospero_audio_resampler_destroy();
    }
}


int prospero_audio_resampler_configure(
    const AVFrame *frame,
    int out_channels,
    const AVCodecContext *audio_ctx
) {
    if (!frame || (out_channels != 2 && out_channels != 8)) {
        return 0;
    }

    int input_rate =
        frame->sample_rate > 0
            ? frame->sample_rate
            : (
                audio_ctx &&
                audio_ctx->sample_rate > 0
                    ? audio_ctx->sample_rate
                    : 48000
            );

    AVChannelLayout input_layout;

    memset(
        &input_layout,
        0,
        sizeof(input_layout)
    );

    if (frame->ch_layout.nb_channels > 0) {
        if (
            av_channel_layout_copy(
                &input_layout,
                &frame->ch_layout
            ) < 0
        ) {
            return 0;
        }
    } else if (
        audio_ctx &&
        audio_ctx->ch_layout.nb_channels > 0
    ) {
        if (
            av_channel_layout_copy(
                &input_layout,
                &audio_ctx->ch_layout
            ) < 0
        ) {
            return 0;
        }
    } else {
        av_channel_layout_default(
            &input_layout,
            2
        );
    }

    int unchanged =
        prospero_audio_swr &&
        prospero_audio_input_layout_valid &&
        prospero_audio_input_format ==
            (enum AVSampleFormat)frame->format &&
        prospero_audio_input_rate ==
            input_rate &&
        /* #117: the port can be 2.0 or 7.1 for the same source. */
        prospero_audio_output_channels ==
            out_channels &&
        av_channel_layout_compare(
            &prospero_audio_input_layout,
            &input_layout
        ) == 0;

    if (unchanged) {
        av_channel_layout_uninit(
            &input_layout
        );

        return 1;
    }

    prospero_audio_resampler_destroy();

    /* EVO: match the resampler's output layout to the port that is actually
     * open. Upstream always used AV_CHANNEL_LAYOUT_STEREO here, which is what
     * discarded the surround channels before they ever reached AudioOut.
     *
     * FFmpeg's 7.1 order (FL FR FC LFE BL BR SL SR) matches the PS5's
     * interleave order exactly - verified per speaker on hardware - so no
     * channel remapping is needed. */
    AVChannelLayout output_layout =
        (out_channels == 8)
            ? (AVChannelLayout)AV_CHANNEL_LAYOUT_7POINT1
            : (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;

    if (
        swr_alloc_set_opts2(
            &prospero_audio_swr,
            &output_layout,
            AV_SAMPLE_FMT_FLT,
            prospero_audio_output_rate,
            &input_layout,
            (enum AVSampleFormat)frame->format,
            input_rate,
            0,
            NULL
        ) < 0
    ) {
        av_channel_layout_uninit(
            &input_layout
        );

        prospero_audio_resampler_destroy();
        return 0;
    }

    av_opt_set_double(
        prospero_audio_swr,
        "rematrix_maxval",
        1.0,
        0
    );

    av_opt_set_double(
        prospero_audio_swr,
        "center_mix_level",
        0.70710678,
        0
    );

    av_opt_set_double(
        prospero_audio_swr,
        "surround_mix_level",
        0.70710678,
        0
    );

    av_opt_set_double(
        prospero_audio_swr,
        "lfe_mix_level",
        0.5,
        0
    );

    /* A longer filter with interpolated phases. Against the defaults the error
     * on a full-band tone falls from -96 dB to below -120 dB, also while the
     * speed is matched to the display. */
    av_opt_set_int(prospero_audio_swr, "filter_size", 64, 0);
    av_opt_set_int(prospero_audio_swr, "linear_interp", 1, 0);
    av_opt_set_int(prospero_audio_swr, "filter_type", SWR_FILTER_TYPE_KAISER, 0);
    av_opt_set_int(prospero_audio_swr, "kaiser_beta", 12, 0);

    if (swr_init(prospero_audio_swr) < 0) {
        av_channel_layout_uninit(
            &input_layout
        );

        prospero_audio_resampler_destroy();
        return 0;
    }

    if (
        av_channel_layout_copy(
            &prospero_audio_input_layout,
            &input_layout
        ) < 0
    ) {
        av_channel_layout_uninit(
            &input_layout
        );

        prospero_audio_resampler_destroy();
        return 0;
    }

    prospero_audio_input_layout_valid = 1;

    prospero_audio_input_format =
        (enum AVSampleFormat)frame->format;

    prospero_audio_input_rate =
        input_rate;

    prospero_audio_output_channels =
        out_channels;

    av_channel_layout_uninit(
        &input_layout
    );

    return 1;
}


SwrContext *prospero_audio_resampler_ctx(void) {
    return prospero_audio_swr;
}


int prospero_audio_resampler_input_rate(void) {
    return prospero_audio_input_rate;
}
