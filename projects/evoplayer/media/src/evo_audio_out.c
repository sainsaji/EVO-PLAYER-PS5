/*
 * evo_audio_out.c — media audio output path: decode → resample → AudioOut.
 *
 * Verbatim move of the audio-out ring / output thread, the audio sample mix,
 * the audio decode thread, and the AUDIO_TRACK_SWITCH region from main.c
 * (Track A step A3 of docs/architecture/architecture.md). No behaviour change: the
 * only edits are `static` → external linkage on the state main.c still touches
 * and the transitional extern block below for the playback-core / subtitle /
 * resume globals this code reads. All of that collapses into the evo_pb_*()
 * façade at A8.
 */
#include "evo_audio_out.h"
#include "evo_playback.h"

#include <math.h>
#include <string.h>
#include <unistd.h>

#include <libavutil/channel_layout.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>

#include "evo_packet_queue.h"
#include "evo_audio_resample.h"
#include "evo_adec.h"
#include "evo_pt.h"
#include "pp_playback.h"
#include "evo_boot_log.h"
#include "evo_speaker_cal.h"
#include "evo_audio_gain.h"
#include "evo_audio_dsp.h"
#include <time.h>
#include "evo_controller_speaker.h"

#ifndef SCREEN_PLAYER
#define SCREEN_PLAYER 2
#endif

int sceAudioOutOutput(int handle, const void *ptr);

/* ---------------------------------------------------------------------------
 * TRANSITIONAL: playback-core, subtitle and resume state still owned by
 * main.c. Replaced by evo_pb_*() / evo_subtitle_*() accessors at A8 / A4.
 * ------------------------------------------------------------------------ */
extern int               screen;
extern pp_playback       g_pp_pb;
extern int               player_paused;
/* Start-of-stream pre-buffer hold - see the note in Bridge.cpp. */
extern volatile int      pb_prebuffer_hold;
extern volatile int      pb_scrub_hold;
extern double            video_clock_seconds;
extern double            first_video_pts_seconds;
extern int               video_stream_index;
extern int               video_decode_ready;
extern int               video_decode_done;
extern int               audio_stream_index;
extern int               evo_audio_channels;
extern AVFormatContext  *play_fmt;
extern AVCodecContext   *audio_ctx;
extern PacketQueue       audio_packet_queue;
extern double            resume_base_offset_seconds;
double evo_media_start_seconds(void);   /* evo_demux.c (#385) */
extern double            media_duration_sec;
extern double            requested_resume_seek_pos;
extern long long         controls_last_used_ms;
extern int               prospero_subtitle_enabled;
extern int               prospero_subtitle_use_external;
extern int               prospero_embedded_subtitle_stream_index;
extern int               prospero_subtitle_requested_stream;
extern char              current_media_path[512];

void     toast(const char *title, const char *msg);
long long now_ms(void);

/* ---------------------------------------------------------------------------
 * Audio-out session state (exported via evo_audio_out.h).
 * ------------------------------------------------------------------------ */
int audio_handle = -1;
static int16_t audio_accum[2048 * EVO_AUDIO_MAX_CH];

static int16_t audio_queue[AUDIO_QUEUE_BLOCKS][AUDIO_BLOCK_SAMPLES * EVO_AUDIO_MAX_CH];
static evo_audio_queue_state g_audio_q = { 0, 0, 0, 0, 0u };

/* Seek park handshake (access via evo_audio_park_* helpers). */
volatile int audio_decode_hold = 0;
volatile int audio_decode_parked = 1;
volatile int audio_output_parked = 1;

int evo_audio_queue_count(void)
{
    return evo_audio_queue_state_count(&g_audio_q);
}

uint64_t evo_audio_queue_drops(void)
{
    return evo_audio_queue_state_drops(&g_audio_q);
}

void evo_audio_queue_reset(void)
{
    evo_audio_queue_state_reset(&g_audio_q);
}

void evo_audio_queue_reset_drops(void)
{
    evo_audio_queue_state_reset_drops(&g_audio_q);
}

void evo_audio_park_reset(void)
{
    evo_audio_park_hold_set(&audio_decode_hold, 0);
    evo_audio_park_set_parked(&audio_decode_parked, 1);
    evo_audio_park_set_parked(&audio_output_parked, 1);
}
volatile long long audio_samples_played = 0;
volatile long long audio_samples_decoded = 0;
volatile double audio_clock_seconds = 0.0;
volatile int64_t audio_clock_host_us = 0;

static void audio_clock_stamp(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    audio_clock_host_us = (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/*
 * Rate match by speed (evo_av_speed.h). The decode thread re-arms the
 * resampler's compensation before each convert with what the last convert
 * produced; the output thread turns played samples into content time at the
 * speed the output carries. The clock is re-anchored whenever the speed
 * changes, so a change never makes it jump, and a seek (samples back to 0)
 * resets the anchor. At speed 1.0 it is samples / 48000 exactly, as before.
 */
static int s_speed_converted;
static long long s_speed_base_n;
static double s_speed_base_clock;
static double s_speed_cur = 1.0;

static double audio_clock_for_samples(long long n)
{
    const double sp = prospero_audio_resampler_get_speed();
    if (n < s_speed_base_n) {
        s_speed_base_n = 0;
        s_speed_base_clock = 0.0;
    }
    if (sp != s_speed_cur) {
        s_speed_base_clock += (double)(n - s_speed_base_n) * s_speed_cur / 48000.0;
        s_speed_base_n = n;
        s_speed_cur = sp;
    }
    return s_speed_base_clock + (double)(n - s_speed_base_n) * s_speed_cur / 48000.0;
}
volatile double audio_pts_seconds = 0.0;
double first_audio_pts_seconds = -1.0;
/* Set by the resume path (PlaybackController::open): that seek lands on the
 * keyframe before the saved position, not on it, and nothing drops the run-up
 * the way the in-place seek's gates do. The audio clock counts from the first
 * decoded frame, so that frame's PTS is where playback really restarted -
 * re-anchor the base to it, or every readout (OSD, subtitle cues) runs ahead
 * by the keyframe gap. Holds the resume position the base was seeded with. */
volatile double resume_base_anchor_pending = -1.0;

static void anchor_resume_base(void)
{
    const double want = resume_base_anchor_pending;
    if (want < 0.0)
        return;
    resume_base_anchor_pending = -1.0;
    const double landed = first_audio_pts_seconds - evo_media_start_seconds();
    /* A keyframe lands at or a few seconds before the resume point, or (an
     * MPEG-TS seek) a GOP or so after it; anything further is a timestamp
     * origin we don't understand - keep the seeded base. */
    if (landed > want + 15.0 || landed < want - 30.0) {
        evo_boot_log("resume: first audio at %.3fs, resume point %.3fs - keeping base",
                     landed, want);
        return;
    }
    resume_base_offset_seconds = landed;
    evo_boot_log("resume: re-anchored base %.3fs -> %.3fs (keyframe run-up %.2fs)",
                 want, landed, want - landed);
}
volatile double audio_seek_discard_until = -1.0;

int detected_audio_rate = 48000;
volatile int audio_thread_running = 0;
pthread_t audio_thread;

volatile int audio_decode_thread_running = 0;
pthread_t audio_decode_thread;


/* Returns 1 when queued, 0 when dropped on the 100 ms full-queue fallback,
 * and -1 when interrupted by stop or seek hold. */
static int audio_queue_push(int16_t *buf) {
    int spins = 0;
    /* Wait for space instead of dropping — drops cause choppy audio on UHD */
    while (evo_audio_queue_state_count(&g_audio_q) >= AUDIO_QUEUE_BLOCKS &&
           __atomic_load_n(&audio_decode_thread_running, __ATOMIC_ACQUIRE) &&
           !evo_audio_park_hold_get(&audio_decode_hold) &&
           spins < 200) {
        usleep(500);
        spins++;
    }
    if (!__atomic_load_n(&audio_decode_thread_running, __ATOMIC_ACQUIRE) ||
        evo_audio_park_hold_get(&audio_decode_hold)) {
        return -1;
    }
    if (evo_audio_queue_state_count(&g_audio_q) >= AUDIO_QUEUE_BLOCKS) {
        evo_audio_queue_state_note_drop(&g_audio_q);
        return 0;
    }

    /* #106: the Surround Studio's measured per-speaker level + delay trims.
     * A no-op unless the port is 8-channel and a profile was applied. */
    evo_speaker_cal_process(buf, AUDIO_BLOCK_SAMPLES, evo_audio_channels);

    /* #402: night mode, dialogue boost, EQ - values from an `audio` plugin's
     * preset. Returns at once (bit-identical) while every value is neutral. */
    if (evo_audio_dsp_active()) {
        /* what the effects cost, logged every 1000 blocks (~43 s) */
        static unsigned dsp_blocks;
        static long long dsp_ns, dsp_max_ns;
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        evo_audio_dsp_process(buf, AUDIO_BLOCK_SAMPLES, evo_audio_channels, 48000);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        const long long ns = (t1.tv_sec - t0.tv_sec) * 1000000000LL + (t1.tv_nsec - t0.tv_nsec);
        dsp_ns += ns;
        if (ns > dsp_max_ns) dsp_max_ns = ns;
        if (++dsp_blocks % 1000u == 0) {
            evo_boot_log("audio dsp: %d ch, %d frames/block, avg %lld us, max %lld us per block",
                         evo_audio_channels, AUDIO_BLOCK_SAMPLES, dsp_ns / 1000 / 1000, dsp_max_ns / 1000);
            dsp_ns = dsp_max_ns = 0;
        }
    } else {
        evo_audio_dsp_process(buf, AUDIO_BLOCK_SAMPLES, evo_audio_channels, 48000);   /* picks up a new setting */
    }

    /* #166: volume boost, after the trims so a boosted loud passage clips here,
     * once, cleanly. Decoded PCM only: bitstream passthrough (evo_pt) never
     * reaches this queue. A no-op while the boost is Off. */
    if (evo_audio_gain_get_boost() > 0) {
        static unsigned gain_blocks;
        const size_t n_samples = (size_t)AUDIO_BLOCK_SAMPLES * evo_audio_channels;
        int peak_in = 0;
        if ((gain_blocks++ & 255u) == 0) {
            for (size_t i = 0; i < n_samples; ++i) {
                const int a = buf[i] < 0 ? -(int)buf[i] : (int)buf[i];
                if (a > peak_in) peak_in = a;
            }
        }
        evo_audio_gain_process(buf, n_samples);
        if (peak_in > 0 || (gain_blocks & 255u) == 1) {
            int peak_out = 0;
            for (size_t i = 0; i < n_samples; ++i) {
                const int a = buf[i] < 0 ? -(int)buf[i] : (int)buf[i];
                if (a > peak_out) peak_out = a;
            }
            evo_boot_log("audio gain: +%d%% block peak %d -> %d", evo_audio_gain_get_boost(), peak_in, peak_out);
        }
    }

    const int write_idx = evo_audio_queue_state_write_index(&g_audio_q);
    memcpy(audio_queue[write_idx], buf,
           (size_t)AUDIO_BLOCK_SAMPLES * evo_audio_channels * sizeof(int16_t));
    (void)evo_audio_queue_state_commit_push(&g_audio_q, AUDIO_QUEUE_BLOCKS);
    return 1;
}

void *audio_output_thread(void *arg) {
    static int16_t silence[AUDIO_BLOCK_SAMPLES * EVO_AUDIO_MAX_CH];
    /*
     * State for the "video is not advancing" escape on the throttle below.
     * Video's own audio-master wait has the mirror of this (stuck_iters in
     * decode_next_video_frame); without it here, the two waits can hold each
     * other forever.
     */
    double video_rel_at_wait = -1.0;
    int    video_stuck_iters = 0;
    while (__atomic_load_n(&audio_thread_running, __ATOMIC_ACQUIRE)) {
        /*
         * Hold output while a seek is still discarding video.
         *
         * The audio side is gated to the seek target, so it is ready to play
         * the instant the seek lands - but video still has to decode from the
         * keyframe to that target, which on a long-GOP 4K stream is nearly two
         * seconds. Letting audio run through that put it 0.9 s ahead by the
         * time the picture came back, which read as "video is late", tripped
         * the badly-late branch in decode_next_video_frame, and set it draining
         * queued packets every frame - so video could never catch up and
         * playback crawled at a few frames a second. Starting both at the
         * target together is the whole point of the gate; this is the other
         * half of it.
         */
        if (evo_audio_park_hold_get(&audio_decode_hold) ||
            (g_pp_pb.active && g_pp_pb.seek_discarding) || pb_scrub_hold || pb_prebuffer_hold) {
            /* The clocks restart at the seek target; so does the stall
             * detector, so a pre-seek reading cannot leak past the seek.
             * pb_scrub_hold parks output for the same reason it parks the two
             * decode threads: while the seek bar is being dragged the picture
             * is frozen, so audio running on would only build a lead it has to
             * give back the moment the scrub commits. A prebuffer hold
             * also keeps already decoded blocks queued for release. */
            video_rel_at_wait = -1.0;
            video_stuck_iters = 0;
            evo_audio_park_set_parked(&audio_output_parked, 1);
            usleep(2000);
            continue;
        }
        if (screen == 2 && !player_paused && audio_handle >= 1) {
            if (!evo_audio_park_try_enter(&audio_decode_hold, &audio_output_parked) ||
                !__atomic_load_n(&audio_thread_running, __ATOMIC_ACQUIRE)) {
                video_rel_at_wait = -1.0;
                video_stuck_iters = 0;
                evo_audio_park_set_parked(&audio_output_parked, 1);
                if (!__atomic_load_n(&audio_thread_running, __ATOMIC_ACQUIRE))
                    break;
                usleep(2000);
                continue;
            }
            /*
             * Compare like-for-like: audio_clock is from t=0 of this session,
             * video must be relative to first video PTS (not absolute PTS).
             * Absolute compare freezes easy 720p/YouTube when clocks diverge.
             */
            /*
             * No anchor yet means nothing has been presented since the last
             * open or seek, so there is no video position to hold audio back
             * against. Treating it as 0 disables the throttle below instead of
             * comparing the audio clock with a stale absolute PTS.
             */
            double video_rel = 0.0;
            if (g_pp_pb.active && g_pp_pb.display_pts_us > 0 && first_video_pts_seconds >= 0.0)
                video_rel = ((double)g_pp_pb.display_pts_us / 1000000.0) - first_video_pts_seconds;
            else if (first_video_pts_seconds >= 0.0)
                video_rel = video_clock_seconds - first_video_pts_seconds;
            if (video_rel < 0.0)
                video_rel = 0.0;

            if (video_stream_index >= 0 && first_video_pts_seconds < 0.0 &&
                video_decode_ready && !video_decode_done) {
                evo_audio_park_set_parked(&audio_output_parked, 1);
                usleep(2000);
                continue;
            }

            /*
             * Hold audio back when it gets more than half a second ahead of
             * the picture - but only while the picture is actually moving.
             *
             * This throttle waits on video, and video's audio-master wait in
             * decode_next_video_frame() waits on audio. On hardware, after a
             * seek into 4K HEVC + E-AC-3, that pair latched (2026-09-28):
             * audio parked here, its decoded-PCM ring stayed full, the audio
             * decode thread stopped popping, the audio packet queue capped
             * out, the demux thread parked on it, the video packet queue
             * drained, video stopped decoding - so video_rel froze and this
             * test stayed true forever. video_frames=0 for two minutes.
             *
             * demux_wait_for_room() in evo_demux.c cuts that cycle at the
             * demux end; this cuts it here too. ~250 ms with no video progress
             * and audio plays regardless, exactly as video presents regardless
             * after ~120 ms with no audio progress.
             *
             * Any movement counts, in either direction: a seek re-anchors
             * first_video_pts_seconds, so video_rel drops back to ~0 and a
             * forward-only test would never see it move again - leaving the
             * throttle switched off for the rest of the file.
             */
            if (video_rel < video_rel_at_wait - 0.0005 ||
                video_rel > video_rel_at_wait + 0.0005) {
                video_rel_at_wait = video_rel;
                video_stuck_iters = 0;
            }
            /*
             * The 45 ms lead assumes a frame is shorter than that (24 fps and up).
             * Below ~22 fps one frame lasts longer than 45 ms and the displayed
             * position only moves once per frame, so audio sat parked here for
             * most of every frame interval until the 250 ms escape fired: 8 fps
             * and 12 fps video played at 0.65x with cut-up audio (hardware,
             * 2026-10-23: 30 fps 1.00x, 24 fps 1.01x, 12 fps 0.68x, 8 fps 0.65x,
             * same AAC audio; introduced with the constant in d6f6077). Allow a
             * whole frame on top of the base lead for slow sources.
             */
            double lead_max = EVO_AV_AUDIO_LEAD_MAX_SEC;
            {
                const double fps = evo_pb_video_fps();
                if (fps > 1.0 && (1.0 / fps) > EVO_AV_AUDIO_LEAD_MAX_SEC)
                    lead_max = (1.0 / fps) + EVO_AV_AUDIO_LEAD_MAX_SEC;
            }
            if (video_rel >= EVO_AV_SYNC_SETTLE_SEC &&
                audio_clock_seconds + (double)evo_av_get_audio_delay_ms() / 1000.0 > video_rel + lead_max &&
                video_stuck_iters < 125) {
                video_stuck_iters++;
                evo_audio_park_set_parked(&audio_output_parked, 1);
                usleep(2000);
                continue;
            }
            if (evo_pt_is_active()) {
                static uint8_t pt_grain_buf[16384];
                static uint8_t pt_silence_buf[16384];
                int grain_bytes = (int)evo_pt_grain_bytes();
                if (grain_bytes > (int)sizeof(pt_grain_buf))
                    grain_bytes = sizeof(pt_grain_buf);

                if (evo_pt_pop_grain(pt_grain_buf, (size_t)grain_bytes) > 0) {
                    sceAudioOutOutput(audio_handle, pt_grain_buf);
                    audio_samples_played += evo_pt_grain_frames();
                    int sr = evo_pt_sample_rate();
                    if (sr <= 0) sr = 48000;
                    audio_clock_seconds = (double)audio_samples_played / (double)sr;
                    audio_clock_stamp();
                } else {
                    /* Soft underrun: silence burst */
                    memset(pt_silence_buf, 0, (size_t)grain_bytes);
                    sceAudioOutOutput(audio_handle, pt_silence_buf);
                }
            } else if (evo_audio_queue_state_count(&g_audio_q) > 0) {
                const int read_idx = evo_audio_queue_state_read_index(&g_audio_q);
                int16_t *cur_buf = audio_queue[read_idx];
                evo_controller_speaker_feed(cur_buf, AUDIO_BLOCK_SAMPLES, evo_audio_channels, audio_clock_seconds);
                if (evo_controller_speaker_is_phone_active()) {
                    if (evo_audio_channels >= 6) {
                        /* Duck center dialogue channel on main speakers so phone voice comes from controller */
                        for (int i = 0; i < AUDIO_BLOCK_SAMPLES; ++i) {
                            cur_buf[i * evo_audio_channels + 2] = (int16_t)(cur_buf[i * evo_audio_channels + 2] * 0.15f);
                        }
                    } else if (evo_audio_channels == 2) {
                        /* Stereo source: duck main speakers so controller speaker dialogue dominates */
                        for (int i = 0; i < AUDIO_BLOCK_SAMPLES * 2; ++i) {
                            cur_buf[i] = (int16_t)(cur_buf[i] * 0.20f);
                        }
                    }
                }
                sceAudioOutOutput(audio_handle, cur_buf);
                audio_samples_played += AUDIO_BLOCK_SAMPLES;
                audio_clock_seconds = audio_clock_for_samples(audio_samples_played);
                audio_clock_stamp();
                (void)evo_audio_queue_state_commit_pop(&g_audio_q, AUDIO_QUEUE_BLOCKS);
            } else {
                /*
                 * Soft underrun: silence without advancing media clock.
                 * Video wait loop must break if audio stays stuck (see decode).
                 */
                sceAudioOutOutput(audio_handle, silence);
            }
        } else {
            /* Reset throttle tracker while paused or inactive so resume starts clean */
            video_rel_at_wait = -1.0;
            video_stuck_iters = 0;
            evo_audio_park_set_parked(&audio_output_parked, 1);
            usleep(200);
        }
    }
    evo_audio_park_set_parked(&audio_output_parked, 1);
    return NULL;
}


static void mix_audio_frame_to_queue(
    AVFrame *frame
) {
    if (
        !frame ||
        frame->nb_samples <= 0
    ) {
        return;
    }

    if (
        !prospero_audio_resampler_configure(
            frame,
            evo_audio_channels,
            audio_ctx
        )
    ) {
        return;
    }

    int input_rate =
        frame->sample_rate > 0
            ? frame->sample_rate
            : prospero_audio_resampler_input_rate();

    int64_t delay =
        swr_get_delay(
            prospero_audio_resampler_ctx(),
            input_rate
        );

    int output_capacity =
        (int)av_rescale_rnd(
            delay + frame->nb_samples,
            PROSPERO_AUDIO_OUTPUT_RATE,
            input_rate,
            AV_ROUND_UP
        );

    if (output_capacity <= 0) {
        return;
    }

    /*
     * Grow-only scratch instead of av_samples_alloc/av_freep per packet. This
     * runs on every audio packet - about 43 a second for AAC - and the
     * capacity only ever changes when the stream layout does, so the malloc
     * and free were pure churn on the decode thread.
     */
    static uint8_t *output_buffer;
    static size_t   output_buffer_cap;

    size_t need = (size_t)output_capacity * (size_t)evo_audio_channels *
                  sizeof(int16_t);
    if (need > output_buffer_cap) {
        uint8_t *grown = (uint8_t *)av_realloc(output_buffer, need);
        if (!grown) {
            return;
        }
        output_buffer = grown;
        output_buffer_cap = need;
    }

    uint8_t *output_planes[1] = {
        output_buffer
    };

    /* Rate match by speed: (re)arm the compensation on this thread. */
    prospero_audio_resampler_apply_speed(s_speed_converted);
    s_speed_converted = 0;

    int converted =
        swr_convert(
            prospero_audio_resampler_ctx(),
            output_planes,
            output_capacity,
            (const uint8_t * const *)
                frame->extended_data,
            frame->nb_samples
        );

    if (converted > 0) {
        s_speed_converted = converted;
        const int16_t *samples = (const int16_t *)output_buffer;
        const int ch = evo_audio_channels;
        int index = 0;

        /*
         * Both buffers are interleaved with the same channel count, so this is
         * a straight copy - it just has to stop at each accumulator block
         * boundary to hand the block off. It used to run sample by sample and
         * channel by channel, re-reading the volatile thread flag on every
         * iteration, which also stopped the compiler vectorising it. Copy in
         * runs instead and check the flag once per run.
         */
        while (index < converted &&
               __atomic_load_n(&audio_decode_thread_running, __ATOMIC_ACQUIRE) &&
               !evo_audio_park_hold_get(&audio_decode_hold)) {
            int accum_pos = evo_audio_queue_state_accum_pos(&g_audio_q);
            int run = converted - index;
            int space = AUDIO_BLOCK_SAMPLES - accum_pos;
            if (space < 0)
                space = 0;
            if (run > space)
                run = space;

            if (run > 0) {
                memcpy(&audio_accum[(size_t)accum_pos * ch],
                       &samples[(size_t)index * ch],
                       (size_t)run * (size_t)ch * sizeof(int16_t));

                accum_pos += run;
                evo_audio_queue_state_set_accum_pos(&g_audio_q, accum_pos);
                audio_samples_decoded += run;
                index += run;
            }

            if (accum_pos >= AUDIO_BLOCK_SAMPLES) {
                while (
                    __atomic_load_n(&audio_decode_thread_running, __ATOMIC_ACQUIRE) &&
                    !evo_audio_park_hold_get(&audio_decode_hold) &&
                    evo_audio_queue_state_count(&g_audio_q) >=
                        AUDIO_QUEUE_BLOCKS - 2
                ) {
                    usleep(1000);
                }

                if (!__atomic_load_n(&audio_decode_thread_running, __ATOMIC_ACQUIRE) ||
                    evo_audio_park_hold_get(&audio_decode_hold)) {
                    break;
                }

                if (audio_queue_push(audio_accum) < 0) {
                    break;
                }
                evo_audio_queue_state_set_accum_pos(&g_audio_q, 0);
            }
        }
    }

}


/* The live native audio decoder, or NULL when this stream is on FFmpeg.
 * Owned by the playback controller; read only on the decode thread. */
evo_adec *g_adec = NULL;
/* One AAC frame is at most 2048 samples per channel; 64 KB covers stereo S16
 * with room to spare and matches the capacity the reference PoC uses. */
static int16_t g_adec_pcm[32 * 1024];

void *audio_decode_thread_func(void *arg) {
    AVFrame *af = av_frame_alloc();
    if (!af) {
        evo_audio_park_set_parked(&audio_decode_parked, 1);
        return NULL;
    }

    while (__atomic_load_n(&audio_decode_thread_running, __ATOMIC_ACQUIRE)) {
        /*
         * pb_prebuffer_hold parks audio alongside video at open. It has to be
         * both or neither: audio is the master clock, so letting it run while
         * video is held would advance the clock against frames that have not
         * been decoded yet, and every one of them would arrive late.
         * audio_decode_hold parks audio exclusively for an in-place seek.
         */
        if (evo_audio_park_hold_get(&audio_decode_hold) ||
            player_paused || pb_prebuffer_hold || pb_scrub_hold || screen != 2) {
            /* Parked - see the note on the video decode thread. */
            evo_audio_park_set_parked(&audio_decode_parked, 1);
            usleep(5000);
            continue;
        }

        if (!evo_audio_park_try_enter(&audio_decode_hold, &audio_decode_parked) ||
            !__atomic_load_n(&audio_decode_thread_running, __ATOMIC_ACQUIRE)) {
            evo_audio_park_set_parked(&audio_decode_parked, 1);
            if (!__atomic_load_n(&audio_decode_thread_running, __ATOMIC_ACQUIRE))
                break;
            usleep(5000);
            continue;
        }

        if (evo_audio_queue_state_count(&g_audio_q) > 10) {
            evo_audio_park_set_parked(&audio_decode_parked, 1);
            while (__atomic_load_n(&audio_decode_thread_running, __ATOMIC_ACQUIRE) &&
                   !evo_audio_park_hold_get(&audio_decode_hold) &&
                   evo_audio_queue_state_count(&g_audio_q) > 10) {
                usleep(1000);
            }
            continue;
        }

        AVPacket *pkt = packet_queue_pop(&audio_packet_queue);
        if (pkt && audio_seek_discard_until >= 0.0) {
            /*
             * Seek discard window. av_seek_frame lands on the keyframe at or
             * before the target, so everything up to the target is run-up the
             * viewer has already heard. The video side drops those frames in
             * pp_playback_push_frame; drop the matching audio here so both
             * clocks restart from the target together. Audio packets are
             * independently decodable and the decoder was just flushed, so the
             * first kept packet primes it exactly as a fresh open would.
             * A packet with no PTS clears the gate rather than being dropped.
             */
            double pkt_seconds = -1.0;
            if (pkt->pts != AV_NOPTS_VALUE && play_fmt && audio_stream_index >= 0)
                pkt_seconds = (double)pkt->pts *
                    av_q2d(play_fmt->streams[audio_stream_index]->time_base);

            /*
             * 25 ms of slack keeps the packet that straddles the target.
             * In MPEG-TS, PES packets carry PTS only every few packets; intermediate
             * packets have AV_NOPTS_VALUE. Discard them while the seek gate is active
             * rather than prematurely clearing the gate.
             * The cap is the safety net for a container whose audio PTS does
             * not share an origin with the seek target (a non-zero
             * start_time): rather than mute the track, give up on the gate
             * after a GOP's worth of packets and let everything through.
             */
            static double s_last_discard_target = -1.0;
            static int s_dropped = 0;
            if (audio_seek_discard_until != s_last_discard_target) {
                s_last_discard_target = audio_seek_discard_until;
                s_dropped = 0;
            }

            if (pkt_seconds >= 0.0) {
                if (pkt_seconds < audio_seek_discard_until - 0.025 &&
                    s_dropped < 2000) {
                    s_dropped++;
                    av_packet_free(&pkt);
                    continue;
                }
                s_dropped = 0;
                s_last_discard_target = -1.0;
                audio_seek_discard_until = -1.0;
            } else {
                if (s_dropped < 2000) {
                    s_dropped++;
                    av_packet_free(&pkt);
                    continue;
                }
                s_dropped = 0;
                s_last_discard_target = -1.0;
                audio_seek_discard_until = -1.0;
            }
        }
        if (!pkt) {
            /*
             * Do not terminate at EOF. The demux thread stays alive
             * so an in-place backward seek can refill this queue.
             */
            evo_audio_park_set_parked(&audio_decode_parked, 1);
            usleep(
                video_decode_done
                    ? 5000
                    : 1000
            );

            continue;
        }

        if (evo_pt_is_active()) {
            /* Throttle if the passthrough queue has accumulated enough grains (e.g. 64 grains ~ 340ms) */
            while (__atomic_load_n(&audio_decode_thread_running, __ATOMIC_ACQUIRE) &&
                   !evo_audio_park_hold_get(&audio_decode_hold) &&
                   evo_pt_queued_grains() > 64) {
                usleep(2000);
            }
            if (!__atomic_load_n(&audio_decode_thread_running, __ATOMIC_ACQUIRE) ||
                evo_audio_park_hold_get(&audio_decode_hold)) {
                av_packet_free(&pkt);
                continue;
            }
            if (pkt->pts != AV_NOPTS_VALUE && play_fmt && audio_stream_index >= 0) {
                audio_pts_seconds = (double)pkt->pts *
                    av_q2d(play_fmt->streams[audio_stream_index]->time_base);
                if (first_audio_pts_seconds < 0.0) {
                    first_audio_pts_seconds = audio_pts_seconds;
                    anchor_resume_base();
                }
            }
            int sr = (audio_ctx && audio_ctx->sample_rate > 0) ? audio_ctx->sample_rate : 48000;
            int ch = (audio_ctx && audio_ctx->ch_layout.nb_channels > 0) ? audio_ctx->ch_layout.nb_channels : 2;
            evo_pt_push_packet(pkt->data, (size_t)pkt->size, sr, ch);
            av_packet_free(&pkt);
            continue;
        }

        /*
         * Native decode (libSceAudiodec, AAC/MP3) produces interleaved S16 at
         * the stream rate. Wrap it in an AVFrame and hand it to the same
         * mix_audio_frame_to_queue() the FFmpeg path uses, so resampling to the
         * 48 kHz port, channel mapping and the accumulator are all unchanged.
         * g_adec is NULL for every other codec and after a native fatal, which
         * is what makes the fallback a one-line branch rather than a mode.
         */
        int handled_natively = 0;
        if (g_adec && evo_adec_active(g_adec) == EVO_ADEC_BACKEND_NATIVE) {
            int produced = evo_adec_decode(g_adec, pkt->data, pkt->size,
                                           g_adec_pcm, (int)sizeof(g_adec_pcm));
            if (produced < 0) {
                /* Latched fatal: drop to FFmpeg for the rest of the session. */
                evo_adec_close(g_adec);
                g_adec = NULL;
            } else {
                handled_natively = 1;
                int ch = evo_adec_channels(g_adec);
                int rate = evo_adec_rate(g_adec);
                if (produced > 0 && ch > 0 && rate > 0) {
                    av_frame_unref(af);
                    af->format = AV_SAMPLE_FMT_S16;
                    af->sample_rate = rate;
                    av_channel_layout_default(&af->ch_layout, ch);
                    af->nb_samples = produced / (int)sizeof(int16_t) / ch;
                    if (af->nb_samples > 0 &&
                        av_frame_get_buffer(af, 0) == 0) {
                        memcpy(af->data[0], g_adec_pcm, (size_t)produced);
                        if (pkt->pts != AV_NOPTS_VALUE && play_fmt && audio_stream_index >= 0) {
                            audio_pts_seconds = pkt->pts *
                                av_q2d(play_fmt->streams[audio_stream_index]->time_base);
                            if (first_audio_pts_seconds < 0.0) {
                                first_audio_pts_seconds = audio_pts_seconds;
                                anchor_resume_base();
                            }
                        }
                        if (!evo_audio_park_hold_get(&audio_decode_hold)) {
                            mix_audio_frame_to_queue(af);
                        }
                    }
                    av_frame_unref(af);
                }
            }
        }

        if (!handled_natively &&
            !evo_audio_park_hold_get(&audio_decode_hold) &&
            avcodec_send_packet(audio_ctx, pkt) == 0) {
            while (__atomic_load_n(&audio_decode_thread_running, __ATOMIC_ACQUIRE) &&
                   !evo_audio_park_hold_get(&audio_decode_hold) &&
                   avcodec_receive_frame(audio_ctx, af) == 0) {
                if (af->pts != AV_NOPTS_VALUE && play_fmt && audio_stream_index >= 0) {
                    audio_pts_seconds = af->pts * av_q2d(play_fmt->streams[audio_stream_index]->time_base);
                    if (first_audio_pts_seconds < 0.0) {
                        first_audio_pts_seconds = audio_pts_seconds;
                        anchor_resume_base();
                    }
                }

                mix_audio_frame_to_queue(af);
                av_frame_unref(af);
            }
        }

        av_packet_free(&pkt);
    }

    evo_audio_park_set_parked(&audio_decode_parked, 1);
    av_frame_free(&af);
    return NULL;
}


/* PROSPERO_AUDIO_TRACK_SWITCH_START */

#define PROSPERO_AUDIO_TRACK_LIMIT 32

int prospero_audio_requested_stream = -1;
char prospero_audio_active_label[128] = {0};


static int prospero_audio_collect_streams(
    AVFormatContext *format,
    int *indexes,
    int maximum
) {
    if (!format || !indexes || maximum <= 0) {
        return 0;
    }

    int count = 0;

    for (
        unsigned int index = 0;
        index < format->nb_streams &&
        count < maximum;
        index++
    ) {
        AVStream *stream =
            format->streams[index];

        if (
            !stream ||
            !stream->codecpar ||
            stream->codecpar->codec_type !=
                AVMEDIA_TYPE_AUDIO
        ) {
            continue;
        }

        if (
            !avcodec_find_decoder(
                stream->codecpar->codec_id
            )
        ) {
            continue;
        }

        indexes[count++] =
            (int)index;
    }

    return count;
}


void prospero_audio_build_label(
    AVFormatContext *format,
    int selected_stream,
    char *output,
    size_t output_size
) {
    if (!output || output_size == 0) {
        return;
    }

    snprintf(
        output,
        output_size,
        "UNKNOWN AUDIO"
    );

    if (
        !format ||
        selected_stream < 0 ||
        selected_stream >=
            (int)format->nb_streams
    ) {
        return;
    }

    int indexes[
        PROSPERO_AUDIO_TRACK_LIMIT
    ];

    int count =
        prospero_audio_collect_streams(
            format,
            indexes,
            PROSPERO_AUDIO_TRACK_LIMIT
        );

    int ordinal = 0;

    for (int index = 0; index < count; index++) {
        if (indexes[index] == selected_stream) {
            ordinal = index + 1;
            break;
        }
    }

    AVStream *stream =
        format->streams[selected_stream];

    AVCodecParameters *parameters =
        stream->codecpar;

    const AVDictionaryEntry *language =
        av_dict_get(
            stream->metadata,
            "language",
            NULL,
            0
        );

    const char *language_text =
        (
            language &&
            language->value &&
            language->value[0]
        )
            ? language->value
            : "und";

    const char *codec_name =
        avcodec_get_name(
            parameters->codec_id
        );

    int channels =
        parameters->ch_layout.nb_channels;

    snprintf(
        output,
        output_size,
        "%d/%d  %s  %s  %dCH%s",
        ordinal,
        count,
        language_text,
        codec_name
            ? codec_name
            : "unknown",
        channels,
        (evo_pt_is_active() && selected_stream == audio_stream_index) ? " [PASSTHROUGH]" : ""
    );
}


/*
 * prospero_audio_cycle_track() lived here. It cycled to the next audio stream
 * by calling start_video_playback() to re-open the file - a main.c entry point
 * that the C++ migration removed, so the function could not have worked.
 * Audio track selection is now evo::PlaybackController::switchAudioTrack() and
 * the AudioTrackPickerScreen: a picker rather than a cycle, because each step
 * costs a reopen.
 */
