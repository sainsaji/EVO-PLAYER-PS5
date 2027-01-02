/*
 * pp_playback — product session façade over the presentation clock.
 *
 * Session-owned presentation surfaces shared with one renderer.
 * No FFmpeg types in this header.
 */
#ifndef PP_PLAYBACK_H
#define PP_PLAYBACK_H

#include "pp_clock.h"
#include "pp_frame.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct pp_playback_stats {
    uint64_t frames_in;
    uint64_t frames_converted;   /* == frames handed to the GL uploader */
    uint64_t frames_published;
    uint64_t frames_late_dropped;
    uint64_t frames_discarded_seek;
    uint64_t convert_us_total;
    uint64_t convert_us_max;
    uint32_t convert_ring_count;
    uint64_t convert_ring[256];
    uint64_t seek_requests;
    uint64_t seek_successes;
    uint64_t seek_failures;
    uint64_t clock_resets;
    uint64_t seek_to_first_frame_ms;
    uint8_t  sample_luma;        /* first published Y byte - "is there a picture" probe */
    int output_w;
    int output_h;
    int aspect;
} pp_playback_stats;

typedef struct pp_video_frame {
    const uint8_t *y, *uv, *u, *v;
    int      y_pitch, uv_pitch, u_pitch, v_pitch;   /* bytes (2x samples when ten_bit) */
    uint32_t coded_w, coded_h;   /* padded luma plane = R8/R16 texture size */
    uint32_t disp_w, disp_h;     /* valid (cropped) region              */
    int64_t pts_us;
    unsigned *native_refs;
    int64_t serial;             /* unique publication, even at repeated PTS */
    int      ready;
    int      held;               /* 1 = the frozen mid-seek snapshot    */
    int      ten_bit;            /* GL-5 (#81): planar 16-bit (yuv420p10le), sample as GL_R16 */
    int      color_trc;
    int      color_space;
    int      chroma_loc;
    float    sample_aspect;
    const void *dovi;            /* evo_dovi_params for Dolby Vision P5, else NULL */
} pp_video_frame;

typedef struct pp_surface {
    uint8_t *storage;
    size_t capacity;
    pp_video_frame view;
} pp_surface;

typedef struct pp_playback {
    pp_clock clock;
    pp_aspect_mode aspect;

    uint32_t out_w;             /* panel size; reporting only since GL-4 */
    uint32_t out_h;
    int64_t display_pts_us;
    int64_t next_pts_us;        /* #105 incoming frame PTS for interpolation */
    int64_t prev_pts_us;        /* #105 previous frame PTS for interpolation */

    int active;
    int seek_discarding;
    int64_t seek_target_us;
    uint64_t seek_begin_ms;

    /*
     * Consecutive frames rejected as late by the presentation clock. If the
     * clock's wall-time base ever runs on while frames are not being pushed -
     * a modal overlay covering playback, a long stall - it comes back
     * believing every frame is late and drops all of them, permanently. This
     * counter lets that resolve itself. See pp_playback_push_frame().
     */
    int late_drop_streak;

    /* One decoder writes outside the lock. The latest publication and
     * the renderer's last acquisition may both still be in use. */
    pp_surface surfaces[3];
    int latest, acquired;
    int gl_ready, hold_valid;
    int64_t serial;
    uint64_t generation;
    uint64_t staged_bytes;

    void *lock;
    pp_playback_stats stats;
} pp_playback;

void pp_playback_init(pp_playback *pb);
void pp_playback_shutdown(pp_playback *pb);

/**
 * Record the panel size + aspect mode. Since GL-4 nothing is scaled on the CPU
 * (the quad's vertex transform does FIT/FILL/STRETCH), so this only feeds the
 * stats line.
 */
int pp_playback_set_output(pp_playback *pb, uint32_t w, uint32_t h,
                           pp_aspect_mode aspect);

void pp_playback_on_file_open(pp_playback *pb);
void pp_playback_on_file_close(pp_playback *pb);

void pp_playback_pause(pp_playback *pb);
void pp_playback_resume(pp_playback *pb);

/**
 * Pace the frame on the presentation clock and publish its planes.
 * Returns 0 published, 1 late-drop/paused/seek-discard, <0 error.
 */
int pp_playback_push_frame(pp_playback *pb, const pp_frame *src);

/** 1 once a frame has been published for the current file. */
int pp_playback_has_display(const pp_playback *pb);

/**
 * Fill *f with the ready frame's planes under the display lock (a pointer/int
 * copy, no pixels). Valid until the single renderer acquires again or shuts down.
 * Returns 1 if ready, 0 otherwise.
 */
int pp_playback_get_video_frame(pp_playback *pb, pp_video_frame *f);

/**
 * #105 Presentation clock interpolation phase.
 * Returns 1 if valid phase was computed (phase in [0.0, 1.0]), 0 otherwise (*phase = 0.0f).
 */
int pp_playback_get_interp_phase(pp_playback *pb, float *phase);

void pp_playback_set_clock_source(pp_playback *pb, pp_clock_source_fn fn, void *user);

void pp_playback_notify_seek_begin(pp_playback *pb, int64_t target_pts_us);
void pp_playback_notify_seek_end(pp_playback *pb, int success,
                                 uint64_t discarded, uint64_t elapsed_ms);

void pp_playback_get_stats(const pp_playback *pb, pp_playback_stats *out);
uint64_t pp_playback_convert_p95_us(const pp_playback *pb);
void pp_playback_log_stats(const pp_playback *pb);   /* -> /mnt/usb0/evo.log */

#ifdef __cplusplus
}
#endif

#endif /* PP_PLAYBACK_H */
