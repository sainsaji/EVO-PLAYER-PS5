/*
 * evo_audio_out.h — media audio output path: decode → resample → AudioOut.
 *
 * Owns the AudioOut port handle, the block ring feeding it, the audio session
 * clock, the audio decode thread, and the audio-track switch. Verbatim move of
 * the audio-out / mix / AUDIO_TRACK_SWITCH regions from main.c — Track A step
 * A3 of docs/architecture/architecture.md.
 *
 * TRANSITIONAL: this module still reads a dozen playback-core globals from
 * main.c (screen, player_paused, video_clock_seconds, the subtitle/resume
 * state used by the track switch, ...) as plain externs, and main.c's
 * start_video_playback / stop_video_playback / seek still poke the audio-out
 * state exported below directly. Step A8 replaces both directions with the
 * evo_pb_*() façade (plan §4).
 */
#ifndef EVO_AUDIO_OUT_H
#define EVO_AUDIO_OUT_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#include "evo_audio_queue.h"

#ifdef __cplusplus
extern "C" {
#endif

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>

#include "evo_pcm_block.h"

/* The legacy decode-side wait still references this during migration. */
#define EVO_AV_SYNC_SETTLE_SEC 0.75
int64_t evo_audio_position_us(void);

/* ---------------------------------------------------------------------------
 * Audio-out session state. Owned by evo_audio_out.c; still written directly by
 * main.c's start_video_playback / stop_video_playback / seek path until A8.
 * ------------------------------------------------------------------------ */
extern int                audio_handle;
extern volatile long long audio_samples_played;
extern volatile long long audio_samples_decoded;
extern volatile double    audio_clock_seconds;
extern volatile double    audio_pts_seconds;
extern double             first_audio_pts_seconds;
extern int                detected_audio_rate;

/* PCM block queue accessors and reset helper. Use evo_audio_queue_reset()
 * only when both audio threads are parked or stopped/joined. */
/* Open the main port for 2 or 8 channels. Returns the handle, < 1 on error. */
int      evo_audio_port_open(int channels);
int      evo_audio_queue_count(void);
uint64_t evo_audio_queue_drops(void);
void     evo_audio_queue_reset(void);
void     evo_audio_queue_reset_drops(void);

/* Seek park handshake shared with evo_demux.c (access via evo_audio_park_*
 * helpers in evo_audio_queue.h). */
extern volatile int       audio_decode_hold;
extern volatile int       audio_decode_parked;
extern volatile int       audio_output_parked;
void                      evo_audio_park_reset(void);

/*
 * Seek discard gate, in stream seconds, or -1.0 when no seek is settling.
 *
 * The video path throws away every decoded frame before the seek target
 * (pp_playback_push_frame) because the demuxer has to restart from the
 * keyframe at or before it. Without the same gate here the audio replays that
 * whole run-up, so the moment the picture resumes at the target the audio
 * clock is a GOP behind the video clock and the audio-master pacer in
 * decode_next_video_frame stalls the picture until audio covers the gap.
 * Set by the demux thread's seek; cleared by the first packet that reaches it.
 */
extern volatile double    audio_seek_discard_until;

/* Native audio decoder for the open stream, or NULL when it is on FFmpeg. */
struct evo_adec;
extern struct evo_adec   *g_adec;
extern volatile int       audio_thread_running;
extern pthread_t          audio_thread;
extern volatile int       audio_decode_thread_running;
extern pthread_t          audio_decode_thread;

/* Audio-track switch: the pending stream request and the label of the live
 * track. start_video_playback reads both while selecting streams. */
extern int  prospero_audio_requested_stream;
extern char prospero_audio_active_label[128];

/* Threads (spawned by main.c via pthread_create). */
void *audio_output_thread(void *arg);
void *audio_decode_thread_func(void *arg);

/* Build the "1/3  eng  eac3  6CH"-style label for a given audio stream. */
void prospero_audio_build_label(AVFormatContext *format, int selected_stream,
                                char *output, size_t output_size);

/* Audio track selection lives in evo::PlaybackController::switchAudioTrack()
 * and the AudioTrackPickerScreen; the old cycle entry point is gone. */

#ifdef __cplusplus
}
#endif

#endif /* EVO_AUDIO_OUT_H */
