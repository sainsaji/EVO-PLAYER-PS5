/*
 * evo_audio_out.c — media audio output path: decode → resample → AudioOut.
 *
 * The decoder owns the unpublished slot until commit. AudioOut owns the
 * read slot until acceptance. A seek resets both only after the park handshake.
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
#include "pp_time.h"
#include "evo_boot_log.h"
#include <time.h>
#include "evo_controller_speaker.h"

#ifndef SCREEN_PLAYER
#define SCREEN_PLAYER 2
#endif

int sceAudioOutOutput(int handle, const void *ptr);
int sceAudioOutOpen(int user, int type, int index, unsigned len, unsigned freq, unsigned format);
int sceAudioOutClose(int handle);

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
extern volatile int      demux_audio_gap;         /* evo_demux.c */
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
/* Port parameter: 32-bit float when the console accepts it, otherwise S16.
 * Float keeps the full precision of 24-bit and lossy sources. */
enum { PORT_S16_STEREO = 1, PORT_S16_8CH = 2, PORT_FLOAT_STEREO = 4, PORT_FLOAT_8CH = 5 };
static int port_is_float;

int evo_audio_port_open(int channels)
{
    int handle = sceAudioOutOpen(0xff, 0, 0, AUDIO_BLOCK_SAMPLES, 48000,
                                 channels == 8 ? PORT_FLOAT_8CH : PORT_FLOAT_STEREO);
    port_is_float = handle >= 1;
    if (!port_is_float)
        handle = sceAudioOutOpen(0xff, 0, 0, AUDIO_BLOCK_SAMPLES, 48000,
                                 channels == 8 ? PORT_S16_8CH : PORT_S16_STEREO);
    evo_boot_log("AudioOut: %dch %s handle=%d", channels, port_is_float ? "float32" : "s16", handle);
    return handle;
}

static evo_pcm_block audio_queue[AUDIO_QUEUE_BLOCKS];
static unsigned drain_generation;
/* Set by the decode thread when the track has nothing more to give while the
 * video goes on: it ended first, or has a hole. Cleared by the next packet. */
static _Atomic int audio_dry;
enum port_state { PORT_READY, PORT_REOPEN, PORT_OFFLINE };
static _Atomic int port_state;
static unsigned consecutive_errors;
static unsigned reopen_attempted;
static unsigned output_failures;
static unsigned pcm_underruns;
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

/* One writer (AudioOut or the parked reset path). Readers sample a
 * complete interval without blocking the port thread. */
static struct {
    unsigned sequence;
    int64_t start, end;
    uint64_t accepted;
    unsigned frames;
} position;

static void publish_position(int64_t start, int64_t end, unsigned frames)
{
    __atomic_add_fetch(&position.sequence, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&position.start, start, __ATOMIC_SEQ_CST);
    __atomic_store_n(&position.end, end, __ATOMIC_SEQ_CST);
    __atomic_store_n(&position.frames, frames, __ATOMIC_SEQ_CST);
    __atomic_store_n(&position.accepted, pp_now_us(), __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&position.sequence, 1, __ATOMIC_SEQ_CST);
}

int64_t evo_audio_position_us(void)
{
    if (port_state == PORT_OFFLINE)
        return -1;
    for (int attempt = 0; attempt < 4; ++attempt) {
        unsigned seq = __atomic_load_n(&position.sequence, __ATOMIC_SEQ_CST);
        if (seq & 1)
            continue;
        int64_t start = __atomic_load_n(&position.start, __ATOMIC_SEQ_CST);
        int64_t end = __atomic_load_n(&position.end, __ATOMIC_SEQ_CST);
        unsigned frames = __atomic_load_n(&position.frames, __ATOMIC_SEQ_CST);
        uint64_t accepted = __atomic_load_n(&position.accepted, __ATOMIC_SEQ_CST);
        if (seq == __atomic_load_n(&position.sequence, __ATOMIC_SEQ_CST))
            return evo_pcm_position(start, end, accepted, pp_now_us(), frames);
    }
    return -1;
}

static void reset_sample_clock(void);

void evo_audio_queue_reset(void)
{
    evo_audio_queue_state_reset(&g_audio_q);
    ++drain_generation;
    audio_dry = 0;
    consecutive_errors = 0;
    if (!__atomic_load_n(&audio_thread_running, __ATOMIC_ACQUIRE)) {
        port_state = PORT_READY;
        reopen_attempted = 0;
    }
    reset_sample_clock();
    publish_position(0, 0, 0);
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

static void reset_sample_clock(void)
{
    s_speed_converted = 0;
    s_speed_base_n = 0;
    s_speed_base_clock = 0.0;
    s_speed_cur = 1.0;
}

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


/* Decoder thread only. A release to PORT_REOPEN follows the last
 * rejected submission. AudioOut does not touch the handle or the queue
 * until we publish READY. Preserve the head block across a same-format
 * reopen. A second failure ends audio for this session. */
static int port_available(void)
{
    if (port_state == PORT_REOPEN) {
        if (!reopen_attempted && !evo_pt_is_active() && sceAudioOutClose(audio_handle) >= 0) {
            reopen_attempted = 1;
            audio_handle = evo_audio_port_open(evo_audio_channels);
            if (audio_handle >= 1) {
                consecutive_errors = 0;
                port_state = PORT_READY;
                return 1;
            }
        }
        port_state = PORT_OFFLINE;
        evo_audio_queue_state_reset(&g_audio_q);
        evo_boot_log("AudioOut unavailable after repeated rejections");
        toast("AUDIO OUTPUT ERROR", "Audio output stopped");
    }
    return port_state != PORT_OFFLINE;
}

/* The producer may wait only while it can be cancelled by a seek or stop.
 * Leave one slot for the incomplete block. Three queued blocks = 128 ms. */
static int pcm_writable(void)
{
    while (__atomic_load_n(&audio_decode_thread_running, __ATOMIC_ACQUIRE) &&
           !evo_audio_park_hold_get(&audio_decode_hold)) {
        if (!port_available())
            return 0;
        if (evo_audio_queue_state_count(&g_audio_q) < AUDIO_QUEUE_BLOCKS - 1)
            return 1;
        usleep(1000);
    }
    return 0;
}

static void queue_samples(const float *samples, int frames)
{
    while (frames > 0 && pcm_writable()) {
        evo_pcm_block *block = &audio_queue[evo_audio_queue_state_write_index(&g_audio_q)];
        unsigned n = evo_pcm_append(block, evo_audio_queue_state_accum_pos(&g_audio_q),
                                    samples, frames, evo_audio_channels);
        if (!n)
            return;
        samples += n * evo_audio_channels;
        frames -= (int)n;
        audio_samples_decoded += n;
        if (block->frames == AUDIO_BLOCK_SAMPLES) {
            evo_audio_queue_state_set_accum_pos(&g_audio_q, 0);
            evo_audio_queue_state_commit_push(&g_audio_q, AUDIO_QUEUE_BLOCKS);
        } else {
            evo_audio_queue_state_set_accum_pos(&g_audio_q, block->frames);
        }
    }
}

static int submit_audio(const void *data)
{
    int result = sceAudioOutOutput(audio_handle, data);
    if (result < 0) {
        ++output_failures;
        if (++consecutive_errors >= 3)
            port_state = PORT_REOPEN;
        /* A rejected call may return immediately. Bound retry frequency. */
        usleep(5000);
    } else {
        consecutive_errors = 0;
    }
    return result;
}

/* One whole block. The limit applies to a copy: a rejected block is sent
 * again from the queue. */
static int submit_pcm(const float *data, int channels)
{
    static union { float f[AUDIO_BLOCK_SAMPLES * EVO_AUDIO_MAX_CH];
                   int16_t s[AUDIO_BLOCK_SAMPLES * EVO_AUDIO_MAX_CH]; } out;
    const unsigned n = AUDIO_BLOCK_SAMPLES * (unsigned)channels;
    if (!port_is_float)
        evo_pcm_to_s16(out.s, data, n);
    else
        for (unsigned i = 0; i < n; ++i)
            out.f[i] = evo_pcm_limit(data[i]);
    return submit_audio(&out);
}

static const float emergency_pcm[AUDIO_BLOCK_SAMPLES * EVO_AUDIO_MAX_CH];

void *audio_output_thread(void *arg) {
    static float ducked[AUDIO_BLOCK_SAMPLES * EVO_AUDIO_MAX_CH];
    output_failures = pcm_underruns = 0;
#ifdef EVO_DIAG_ZERO_PCM
    unsigned zero_left = 480000;
    uint64_t nonzero_before = 0, nonzero_after = 0;
#endif
    while (__atomic_load_n(&audio_thread_running, __ATOMIC_ACQUIRE)) {
        /* Keep the queue intact until video reaches the seek target. */
        if (port_state != PORT_READY || evo_audio_park_hold_get(&audio_decode_hold) ||
            (g_pp_pb.active && g_pp_pb.seek_discarding) || pb_scrub_hold || pb_prebuffer_hold) {
            evo_audio_park_set_parked(&audio_output_parked, 1);
            usleep(2000);
            continue;
        }
        if (screen == 2 && !player_paused && audio_handle >= 1) {
            if (!evo_audio_park_try_enter(&audio_decode_hold, &audio_output_parked) ||
                !__atomic_load_n(&audio_thread_running, __ATOMIC_ACQUIRE)) {
                evo_audio_park_set_parked(&audio_output_parked, 1);
                if (!__atomic_load_n(&audio_thread_running, __ATOMIC_ACQUIRE))
                    break;
                usleep(2000);
                continue;
            }
            if (video_stream_index >= 0 && first_video_pts_seconds < 0.0 &&
                video_decode_ready && !video_decode_done) {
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
                    if (submit_audio(pt_grain_buf) < 0)
                        continue;
                    audio_samples_played += evo_pt_grain_frames();
                    int sr = evo_pt_sample_rate();
                    if (sr <= 0) sr = 48000;
                    audio_clock_seconds = (double)audio_samples_played / (double)sr;
                    int64_t end = (int64_t)(audio_clock_seconds * 1000000.0);
                    publish_position(end, end, 0);
                } else {
                    /* Soft underrun: silence burst */
                    memset(pt_silence_buf, 0, (size_t)grain_bytes);
                    submit_audio(pt_silence_buf);
                }
            } else if (evo_audio_queue_state_count(&g_audio_q) > 0) {
                const int read_idx = evo_audio_queue_state_read_index(&g_audio_q);
                const evo_pcm_block *block = &audio_queue[read_idx];
                const float *data = block->data;
                int ch = evo_audio_channels;
                if (evo_controller_speaker_is_phone_active()) {
                    memcpy(ducked, data, AUDIO_BLOCK_SAMPLES * ch * sizeof(*data));
                    if (ch >= 6) {
                        for (int i = 0; i < AUDIO_BLOCK_SAMPLES; ++i)
                            ducked[i * ch + 2] = data[i * ch + 2] * 0.15f;
                    } else if (ch == 2) {
                        for (int i = 0; i < AUDIO_BLOCK_SAMPLES * 2; ++i)
                            ducked[i] = data[i] * 0.20f;
                    }
                    data = ducked;
                }
#ifdef EVO_DIAG_ZERO_PCM
                if (zero_left) {
                    unsigned n = zero_left < block->frames ? zero_left : block->frames;
                    if (data != ducked)
                        memcpy(ducked, data, AUDIO_BLOCK_SAMPLES * ch * sizeof(*data));
                    memset(ducked, 0, n * ch * sizeof(*data));
                    data = ducked;
                }
#endif
                unsigned accepted = evo_pcm_accepted(block, submit_pcm(data, ch));
                if (!accepted)
                    continue;
#ifdef EVO_DIAG_ZERO_PCM
                unsigned checked = zero_left < accepted ? zero_left : accepted;
                for (unsigned i = 0; i < checked * ch; ++i) {
                    nonzero_before += block->data[i] != 0;
                    nonzero_after += data[i] != 0;
                }
                zero_left -= checked;
                evo_controller_speaker_feed(data, accepted, ch, audio_clock_seconds);
#else
                evo_controller_speaker_feed(block->data, accepted, ch, audio_clock_seconds);
#endif
                int64_t start = (int64_t)(audio_clock_seconds * 1000000.0 + 0.5);
                audio_samples_played += accepted;
                audio_clock_seconds = audio_clock_for_samples(audio_samples_played);
                publish_position(start, (int64_t)(audio_clock_seconds * 1000000.0 + 0.5), accepted);
                evo_audio_queue_state_commit_pop(&g_audio_q, AUDIO_QUEUE_BLOCKS);
            } else {
                if (submit_audio(emergency_pcm) < 0)
                    continue;
                ++pcm_underruns;
                /*
                 * The clock waits when audio is late. It must not wait for audio
                 * that will never come: the picture would stop with it. Count
                 * the silence instead, up to the picture that is waiting, so the
                 * clock stands still again after the last one.
                 */
                if (audio_dry && video_stream_index >= 0 && first_video_pts_seconds >= 0.0 &&
                    audio_clock_seconds < video_clock_seconds - first_video_pts_seconds +
                                              (double)AUDIO_BLOCK_SAMPLES / 48000.0) {
                    int64_t start = (int64_t)(audio_clock_seconds * 1000000.0 + 0.5);
                    audio_samples_played += AUDIO_BLOCK_SAMPLES;
                    audio_clock_seconds = audio_clock_for_samples(audio_samples_played);
                    publish_position(start, (int64_t)(audio_clock_seconds * 1000000.0 + 0.5),
                                     AUDIO_BLOCK_SAMPLES);
                }
            }
        } else {
            evo_audio_park_set_parked(&audio_output_parked, 1);
            usleep(2000);
        }
    }
    evo_audio_park_set_parked(&audio_output_parked, 1);
#ifdef EVO_DIAG_ZERO_PCM
    evo_boot_log("PCM diagnostic frames=%u input_nonzero=%llu output_nonzero=%llu",
                 480000 - zero_left, (unsigned long long)nonzero_before,
                 (unsigned long long)nonzero_after);
#endif
    evo_boot_log("AudioOut: rejected=%u empty PCM submissions=%u", output_failures, pcm_underruns);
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

    if (input_rate <= 0 || !frame->extended_data || !frame->extended_data[0])
        return;
    prospero_audio_resampler_apply_speed(s_speed_converted);
    s_speed_converted = 0;

    int64_t delay =
        swr_get_delay(
            prospero_audio_resampler_ctx(),
            input_rate
        );

    const AVChannelLayout port = evo_audio_channels == 8
        ? (AVChannelLayout)AV_CHANNEL_LAYOUT_7POINT1 : (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;
    if (frame->format == AV_SAMPLE_FMT_S16 && input_rate == PROSPERO_AUDIO_OUTPUT_RATE &&
        delay == 0 && prospero_audio_resampler_get_speed() == 1.0 &&
        av_channel_layout_compare(&frame->ch_layout, &port) == 0) {
        const int16_t *src = (const int16_t *)frame->extended_data[0];
        float chunk[256 * EVO_AUDIO_MAX_CH];
        for (int done = 0; done < frame->nb_samples;) {
            int n = frame->nb_samples - done < 256 ? frame->nb_samples - done : 256;
            evo_pcm_from_s16(chunk, src + done * evo_audio_channels, n * evo_audio_channels);
            queue_samples(chunk, n);
            done += n;
        }
        return;
    }

    /* Ask after compensation. The nominal rate ratio misses samples when
     * speed matching stretches the stream. */
    int output_capacity = swr_get_out_samples(prospero_audio_resampler_ctx(), frame->nb_samples);
    if (output_capacity <= 0 || output_capacity > PROSPERO_AUDIO_OUTPUT_RATE * 30)
        return;

    /*
     * Grow-only scratch instead of av_samples_alloc/av_freep per packet. This
     * runs on every audio packet - about 43 a second for AAC - and the
     * capacity only ever changes when the stream layout does, so the malloc
     * and free were pure churn on the decode thread.
     */
    static uint8_t *output_buffer;
    static size_t   output_buffer_cap;

    size_t need = (size_t)output_capacity * (size_t)evo_audio_channels *
                  sizeof(float);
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
        queue_samples((const float *)output_buffer, converted);
    }
}

static void receive_audio(AVFrame *af)
{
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

/* Retain input on EAGAIN. A null packet drains delayed frames at EOF. */
static void decode_packet(AVPacket *pkt, AVFrame *af)
{
    while (!evo_audio_park_hold_get(&audio_decode_hold) &&
           __atomic_load_n(&audio_decode_thread_running, __ATOMIC_ACQUIRE)) {
        int sent = avcodec_send_packet(audio_ctx, pkt);
        if (sent < 0 && sent != AVERROR(EAGAIN))
            return;
        int progress = 0;
        while (!evo_audio_park_hold_get(&audio_decode_hold) &&
               __atomic_load_n(&audio_decode_thread_running, __ATOMIC_ACQUIRE) &&
               avcodec_receive_frame(audio_ctx, af) == 0) {
            receive_audio(af);
            progress = 1;
        }
        if (sent == 0 || !progress)
            return;
    }
}

static void drain_pcm(void)
{
    SwrContext *swr = prospero_audio_resampler_ctx();
    static float tail[AUDIO_BLOCK_SAMPLES * EVO_AUDIO_MAX_CH];
    uint8_t *planes[] = { (uint8_t *)tail };
    while (swr && pcm_writable()) {
        int n = swr_convert(swr, planes, AUDIO_BLOCK_SAMPLES, NULL, 0);
        if (n <= 0)
            break;
        queue_samples(tail, n);
    }
    if (evo_audio_queue_state_accum_pos(&g_audio_q) && pcm_writable()) {
        evo_pcm_block *block = &audio_queue[evo_audio_queue_state_write_index(&g_audio_q)];
        evo_pcm_pad(block, evo_audio_channels);
        evo_audio_queue_state_set_accum_pos(&g_audio_q, 0);
        evo_audio_queue_state_commit_push(&g_audio_q, AUDIO_QUEUE_BLOCKS);
    }
}

/* The live native audio decoder, or NULL when this stream is on FFmpeg.
 * Owned by the playback controller; read only on the decode thread. */
evo_adec *g_adec = NULL;
/* One AAC frame is at most 2048 samples per channel; 64 KB covers stereo S16
 * with room to spare and matches the capacity the reference PoC uses. */
static int16_t g_adec_pcm[32 * 1024];

void *audio_decode_thread_func(void *arg) {
    unsigned drained = drain_generation - 1;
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

        if (!port_available()) {
            /* Keep interleaved video moving after a terminal port error. */
            AVPacket *discard = packet_queue_pop(&audio_packet_queue);
            if (discard)
                av_packet_free(&discard);
            else
                usleep(5000);
            continue;
        }
        if (!pcm_writable())
            continue;

        AVPacket *pkt = packet_queue_pop(&audio_packet_queue);
        if (pkt)
            audio_dry = 0;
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
            if (video_decode_done && drained != drain_generation && !evo_pt_is_active() &&
                packet_queue_count(&audio_packet_queue) == 0 &&
                !evo_audio_park_hold_get(&audio_decode_hold)) {
                if (!g_adec && audio_ctx)
                    decode_packet(NULL, af);
                drain_pcm();
                drained = drain_generation;
            }
            if (demux_audio_gap || (video_decode_done && drained == drain_generation))
                audio_dry = 1;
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
                    /* The native scratch lives through this synchronous conversion. */
                    if (af->nb_samples > 0 && !evo_audio_park_hold_get(&audio_decode_hold)) {
                        af->data[0] = (uint8_t *)g_adec_pcm;
                        af->extended_data = af->data;
                        af->linesize[0] = produced;
                        af->pts = pkt->pts;
                        receive_audio(af);
                    }
                }
            }
        }

        if (!handled_natively && audio_ctx)
            decode_packet(pkt, af);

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
