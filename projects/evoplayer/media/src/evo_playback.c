/*
 * evo_playback.c — the playback session: video decode/pace/present loop, the
 * media clock, the video thread. Track A step A7 of
 * docs/architecture/architecture.md §5.
 */
#include "evo_playback.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <libavformat/avformat.h>
#include <libavutil/frame.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>

#include "pp_playback.h"
#include "pp_frame.h"
#include "pp_stage_breadcrumb.h"

#include "evo_vdec.h"
#include "evo_packet_queue.h"
#include "evo_demux.h"
#include "evo_audio_out.h"

#ifndef SCREEN_PLAYER
#define SCREEN_PLAYER 2
#endif

#define WIDTH  1920
#define HEIGHT 1080

/* ---------------------------------------------------------------------------
 * TRANSITIONAL: state still owned by main.c. Replaced by evo_pb_*() at A8.
 * ------------------------------------------------------------------------ */
extern int                 player_paused;
extern int                 screen;
extern double              media_duration_sec;
extern int                 playback_profile;
/* Start-of-stream pre-buffer hold - see the note in Bridge.cpp. */
extern volatile int        pb_prebuffer_hold;
extern volatile int        pb_scrub_hold;
extern AVFormatContext    *play_fmt;

extern evo_vdec           *g_vdec;   /* the live video decoder (A6, owned by main.c) */
extern pp_playback         g_pp_pb;
extern int                 g_first_frame_bc_done;

extern int       dbg_video_frames;
extern int       dbg_video_thread_alive;
extern long long dbg_last_pts;
extern int       perf_decode_frames;

long long      now_ms(void);
void           toast(const char *title, const char *msg);
pp_aspect_mode prospero_view_mode_to_aspect(void);

/* ---------------------------------------------------------------------------
 * Playback session state (exported via evo_playback.h).
 * ------------------------------------------------------------------------ */
double first_video_pts_seconds = -1.0;
double video_clock_seconds = 0.0;
double video_fps = 60.0;
int    video_decode_ready = 0;
int    video_decode_done = 0;

/* Sustained decoder failure. The decode loop keeps feeding packets to a
 * decoder that returns fatal on every receive; the state corrupts (POC errors)
 * and it eventually faults. Instead: count the streak, and once it is clearly
 * not recoverable, raise this flag so main.c ends playback with a toast rather
 * than crashing. Reset per open in start_video_playback.
 *
 * NOTE: this fires for the hardware (sceVideodec2) backend too, so the toast
 * must not say "software". A stream whose SPS/PPS the HW decoder rejects after
 * a seek is the common trigger (#57). */
int    g_pb_decode_fatal = 0;
static int s_vdec_fatal_streak = 0;
#define EVO_VDEC_FATAL_STREAK_LIMIT 16
int evo_pb_decode_fatal(void) { return g_pb_decode_fatal; }

/* Clear the fatal state AND the streak counter. start_video_playback() calls
 * this on every (re)open — clearing only g_pb_decode_fatal leaves the streak
 * latched at the limit, so the first transient fatal after a reopen (e.g. the
 * FFmpeg-fallback reopen for #57) would re-trip it immediately. */
void evo_pb_reset_decode_fatal(void)
{
    g_pb_decode_fatal   = 0;
    s_vdec_fatal_streak = 0;
}

#ifdef EVO_APP_MODULE
extern void pp_stage_bc(const char *stage_id, const char *detail);
#endif

static void note_vdec_result(int fatal)
{
    if (!fatal) {
        s_vdec_fatal_streak = 0;
        return;
    }
    if (++s_vdec_fatal_streak < EVO_VDEC_FATAL_STREAK_LIMIT || g_pb_decode_fatal)
        return;
    g_pb_decode_fatal = 1;
    video_decode_done = 1;   /* stop the demux/decode loop */
#ifdef EVO_APP_MODULE
    pp_stage_bc("P8_VDEC_FATAL", "decode failed repeatedly - ending playback");
#endif
}

volatile int video_thread_running = 0;
pthread_t    video_thread;

/*
 * 1 while the decode thread is idling (paused / off-screen / not ready) and is
 * therefore NOT inside pp_playback_push_frame. Kept as a debug/diagnostic
 * signal; the VO reconfigure it used to guard (#32) went with the CPU present
 * path in GL-4.
 */
volatile int video_decode_parked = 1;
/* 1 once video_decode_thread_func has returned. stopPlayback() joins that thread
 * on the UI thread, so it waits on this (with a limit) instead of blocking in
 * pthread_join if a native decoder call never returns (#39). */
volatile int video_thread_exited = 1;
/* Set by a seek (evo_demux.c) for as long as it needs the decoder to itself:
 * the decode thread parks and stays out of evo_vdec_* until it clears. */
volatile int video_decode_hold = 0;

AVPacket *video_video_pending_pkt = NULL;
int video_frame_loaded = 0;

/*
 * swscale brings anything the pipeline does not take natively - 4:2:2,
 * 4:4:4, 10-bit 4:4:4, GBRP, paletted - down to planar 4:2:0 at the source's
 * bit depth, which pp_frame does take.
 *
 * The presentation queue copies software output before returning.
 * The decoder needs only one scratch image.
 */
static uint8_t *video_sw420_buf;
static size_t video_sw420_slot_bytes;
static int      video_sw420_w = 0, video_sw420_h = 0, video_sw420_fmt = -1;
static int      video_sw420_full_range = 0;
static struct SwsContext *video_sw420_sws = NULL;

static int present_pp_frame(const pp_frame *pf);
static int convert_frame_to_pp420(AVFrame *frame, pp_frame *out);

double prospero_media_clock_seconds(void)
{
    double audio_rel = audio_clock_seconds;
    double video_rel = 0.0;

    if (first_video_pts_seconds >= 0.0)
        video_rel = video_clock_seconds - first_video_pts_seconds;
    else if (video_clock_seconds > 0.0)
        video_rel = video_clock_seconds;
    if (video_rel < 0.0)
        video_rel = 0.0;

    /*
     * Prefer audio when a playable track is open and the out clock has
     * started. Otherwise drive UI/resume from video so silent E-AC3
     * files still move the progress bar.
     */
    if (audio_stream_index >= 0 && audio_handle >= 1 && audio_rel >= 0.05)
        return audio_rel;
    return video_rel;
}

static volatile int s_audio_delay_ms = 0;

void evo_av_set_audio_delay_ms(int delay_ms)
{
    if (delay_ms < -500) delay_ms = -500;
    else if (delay_ms > 500) delay_ms = 500;
    s_audio_delay_ms = delay_ms;
}

int evo_av_get_audio_delay_ms(void)
{
    return s_audio_delay_ms;
}

int64_t evo_audio_master_media_us(void *user)
{
    (void)user;
    if (audio_stream_index < 0 || audio_handle < 1 || audio_clock_seconds < 0.05)
        return -1;
    if (first_video_pts_seconds < 0.0)
        return -1;
    int64_t us = (int64_t)(first_video_pts_seconds * 1000000.0) +
                 (int64_t)(audio_clock_seconds * 1000000.0) +
                 ((int64_t)s_audio_delay_ms * 1000);
    return (us < 0) ? 0 : us;
}


/*
 * present_pp_frame — job 4 of the old decode_next_video_frame (§5): hand a
 * decoded pp_frame to the product playback pipeline. The VO-ready gate and the
 * first-frame breadcrumb are kept verbatim from convert_frame_to_rgb().
 * Returns 1 when the frame was pushed, 0 when dropped (VO not ready).
 */
static int present_pp_frame(const pp_frame *pf)
{
    if (!g_first_frame_bc_done) {
        pp_playback_set_clock_source(&g_pp_pb, evo_audio_master_media_us, NULL);
        char d[80];
        snprintf(d, sizeof(d), "fmt=%d %ux%u", (int)pf->format, pf->width, pf->height);
        pp_stage_bc_checkpoint("009_FIRST_FRAME_ENTER", d);
        g_first_frame_bc_done = 1;
    }
    g_pp_pb.aspect = prospero_view_mode_to_aspect();
    g_pp_pb.stats.aspect = (int)g_pp_pb.aspect;
    (void)pp_playback_push_frame(&g_pp_pb, (pp_frame *)pf);
    video_frame_loaded = pp_playback_has_display(&g_pp_pb);
    return 1;
}

/*
 * Software conversion to limited-range planar 4:2:0 for the renderer.
 *
 * evo_vdec_receive() returns 2 for exotic formats and full-range SDR:
 * the frame decoded fine but cannot be sent directly to the renderer.
 * That used to fall through to convert_frame_via_sws(), which writes RGBA into
 * video_frame_pixels - a buffer nothing has read since the CPU presentation
 * path was removed in GL-4/GL-6. So those files decoded at full speed, the
 * clock ran, the position advanced, and the screen stayed black. A 10-bit
 * 4:4:4 H.264 file (profile 244, yuv444p10le) is the case that found it.
 *
 * 10-bit sources stay 10-bit (PP_FRAME_YUV420P10); only chroma resolution is
 * lost, which beats showing nothing.
 */
static struct SwsContext *make_sw420_scaler(const AVFrame *frame,
                                           enum AVPixelFormat dst_fmt,
                                           int full_range)
{
    const int w = frame->width, h = frame->height;
    if (!full_range)
        return sws_getContext(w, h, frame->format, w, h, dst_fmt,
                              SWS_BILINEAR, NULL, NULL, NULL);

    /* Set the range before init so swscale cannot select its unscaled
     * copy shortcut for equal input and output formats. */
    struct SwsContext *sws = sws_alloc_context();
    if (!sws) return NULL;
    if (av_opt_set_int(sws, "srcw", w, 0) < 0 ||
        av_opt_set_int(sws, "srch", h, 0) < 0 ||
        av_opt_set_int(sws, "dstw", w, 0) < 0 ||
        av_opt_set_int(sws, "dsth", h, 0) < 0 ||
        av_opt_set_int(sws, "src_format", frame->format, 0) < 0 ||
        av_opt_set_int(sws, "dst_format", dst_fmt, 0) < 0 ||
        av_opt_set_int(sws, "src_range", 1, 0) < 0 ||
        av_opt_set_int(sws, "sws_flags", SWS_BILINEAR, 0) < 0 ||
        sws_init_context(sws, NULL, NULL) < 0) {
        sws_freeContext(sws);
        return NULL;
    }
    return sws;
}

static int convert_frame_to_pp420(AVFrame *frame, pp_frame *out)
{
    if (!frame || !out || frame->width <= 0 || frame->height <= 0 ||
        frame->width > 8192 || frame->height > 8192)
        return 0;

    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get((enum AVPixelFormat)frame->format);
    const int depth = desc ? desc->comp[0].depth : 8;
    const int ten = depth > 8;
    const int bpp = ten ? 2 : 1;
    const enum AVPixelFormat dst_fmt = ten ? AV_PIX_FMT_YUV420P10LE : AV_PIX_FMT_YUV420P;

    const int w = frame->width, h = frame->height;
    const int cw = (w + 1) / 2, ch = (h + 1) / 2;
    /* 64-byte rows: swscale's SIMD paths want the alignment, and the texture
     * descriptors take any pitch. */
    const int yp = ((w * bpp) + 63) & ~63;
    const int cp = ((cw * bpp) + 63) & ~63;
    const size_t need = (size_t)yp * (size_t)h + 2u * (size_t)cp * (size_t)ch;

    if (need > video_sw420_slot_bytes) {
        uint8_t *grown = realloc(video_sw420_buf, need);
        if (!grown)
            return 0;
        video_sw420_buf = grown;
        video_sw420_slot_bytes = need;
    }

    const int full_range = frame->color_range == AVCOL_RANGE_JPEG && desc &&
                           (desc->flags & AV_PIX_FMT_FLAG_RGB) == 0 &&
                           out->color_trc != AVCOL_TRC_SMPTE2084 &&
                           out->color_trc != AVCOL_TRC_ARIB_STD_B67;
    if (!video_sw420_sws || video_sw420_w != w || video_sw420_h != h ||
        video_sw420_fmt != frame->format || video_sw420_full_range != full_range) {
        sws_freeContext(video_sw420_sws);
        video_sw420_sws = make_sw420_scaler(frame, dst_fmt, full_range);
        if (!video_sw420_sws)
            return 0;
        video_sw420_w = w;
        video_sw420_h = h;
        video_sw420_fmt = frame->format;
        video_sw420_full_range = full_range;
        {
            const char *sn = av_get_pix_fmt_name((enum AVPixelFormat)frame->format);
            const char *dn = av_get_pix_fmt_name(dst_fmt);
            char d[96];
            snprintf(d, sizeof d, "%s -> %s%s", sn ? sn : "?", dn ? dn : "?",
                     full_range || frame->format == AV_PIX_FMT_YUVJ420P ? " (full to limited range)" : "");
            pp_stage_bc("SWSCALE_420", d);
        }
    }

    uint8_t *base = video_sw420_buf;
    uint8_t *dst_data[4] = { base,
                             base + (size_t)yp * (size_t)h,
                             base + (size_t)yp * (size_t)h + (size_t)cp * (size_t)ch,
                             NULL };
    int dst_linesize[4] = { yp, cp, cp, 0 };

    if (sws_scale(video_sw420_sws, (const uint8_t * const *)frame->data,
                  frame->linesize, 0, h, dst_data, dst_linesize) <= 0)
        return 0;

    /* pp_map_avframe already filled width/height/pts_us/color_trc before it
     * gave up on the format. */
    out->format = ten ? PP_FRAME_YUV420P10 : PP_FRAME_YUV420P;
    out->planes[0] = dst_data[0];
    out->planes[1] = dst_data[1];
    out->planes[2] = dst_data[2];
    out->strides[0] = yp;
    out->strides[1] = cp;
    out->strides[2] = cp;
    return 1;
}

void evo_playback_release_sw_scaler(void)
{
    free(video_sw420_buf);
    video_sw420_buf = NULL;
    video_sw420_slot_bytes = 0;
    if (video_sw420_sws) {
        sws_freeContext(video_sw420_sws);
        video_sw420_sws = NULL;
    }
    video_sw420_w = video_sw420_h = 0;
    video_sw420_fmt = -1;
}

int decode_next_video_frame(void)
{
    if (!video_decode_ready || player_paused) return 0;

    /* Decode dependencies in order. Only presentation may drop a late picture. */
    for (int attempts = 0; attempts < 48; attempts++) {
        /* A seek (or pause) set player_paused and is waiting for this thread
         * to park before it flushes the decoder - get out between calls
         * rather than after up to 47 more of them. */
        if (player_paused || video_decode_hold)
            return 1;
        pp_frame pf;
        int recv_ret = evo_vdec_receive(g_vdec, &pf);   /* job 1 — pure decode */
        /* "No picture yet" says nothing about the decoder's health: it must not
         * clear a streak of refused packets. */
        if (recv_ret != 0)
            note_vdec_result(recv_ret < 0);
        if (g_pb_decode_fatal)
            return 0;
        if (recv_ret >= 1) {
            double video_rel = 0.0;
            /* Preserve a valid zero. Only synthesize absent timestamps. */
            if (pf.pts_us == INT64_MIN) {
                int64_t step = video_fps >= 1.0 && video_fps <= 1000.0
                    ? (int64_t)(1000000.0 / video_fps + 0.5) : 0;
                if (g_pp_pb.seek_discarding)
                    pf.pts_us = g_pp_pb.seek_target_us;
                else if (g_pp_pb.gl_ready && g_pp_pb.display_pts_us <= INT64_MAX - step)
                    pf.pts_us = g_pp_pb.display_pts_us + step;
                else
                    pf.pts_us = 0;
            }

            dbg_video_frames++;
            dbg_last_pts = pf.pts_us;   /* now microseconds (was raw stream PTS) */
            perf_decode_frames++;

            /*
             * #32: in the seek-discard window every frame between the keyframe
             * and the seek target is dropped by pp_playback_push_frame(). Pacing
             * them to the frame rate (the branches below) makes a seek across a
             * long 4K GOP take ~GOP-length wall time - the slow GTA-trailer
             * seek. Decode + discard as fast as the decoder returns instead;
             * sceVideodec2Decode is synchronous so this can't outrun it.
             */
            int seek_discarding = g_pp_pb.active && g_pp_pb.seek_discarding &&
                                  pf.pts_us < g_pp_pb.seek_target_us;

            /*
             * job 2 — media clock from the frame PTS (already microseconds).
             *
             * Frames inside the discard window are decoded only to reach the
             * target; none of them is shown. Latching first_video_pts_seconds
             * on one of them anchors the relative video clock at the keyframe
             * while the audio clock restarts at the target, so the instant the
             * picture resumes video_rel reads a whole run-up ahead of
             * audio_rel and the audio-master wait below freezes the picture
             * until audio covers the difference - the post-seek hitch. Anchor
             * on the first frame that is actually presented instead. The seek
             * path zeroes video_clock_seconds, so the UI position falls back
             * to the seek target while the window is open.
             */
            if (pf.pts_us != INT64_MIN && !seek_discarding) {
                video_clock_seconds = (double)pf.pts_us / 1000000.0;
                if (first_video_pts_seconds < 0.0)
                    first_video_pts_seconds = video_clock_seconds;
            }

            video_rel = 0.0;
            if (first_video_pts_seconds >= 0.0)
                video_rel = video_clock_seconds - first_video_pts_seconds;
            if (video_rel < 0.0)
                video_rel = 0.0;
            /* pp_playback owns pacing. A late picture must never evict
             * compressed dependencies from the demux queue. */
            /* Only published planes can advance the player's ready state. */
            if (g_pp_pb.active && recv_ret == 1) {
                present_pp_frame(&pf);
            } else if (g_pp_pb.active && recv_ret == 2) {
                AVFrame *af = (AVFrame *)evo_vdec_ffmpeg_avframe(g_vdec);
                static int warned;
                if (convert_frame_to_pp420(af, &pf)) {
                    present_pp_frame(&pf);
                } else if (!warned) {
                    toast("CONVERT", "Video frame conversion failed");
                    warned = 1;
                }
            }

            /*
             * One line per seek, the moment the discard window closes: what
             * the settle cost and how far apart the two clocks are when the
             * picture comes back. A healthy seek reads vrel ~= arel; a large
             * arel - vrel gap is audio replaying the run-up to the target.
             */
            {
                static int s_was_discarding = 0;
                int now_discarding = g_pp_pb.active && g_pp_pb.seek_discarding;
                if (s_was_discarding && !now_discarding) {
                    pp_playback_stats st;
                    char d[128];
                    pp_playback_get_stats(&g_pp_pb, &st);
                    snprintf(d, sizeof d,
                             "ms=%llu disc=%llu pts=%.3f vrel=%.3f arel=%.3f aq=%d adrop=%llu",
                             (unsigned long long)st.seek_to_first_frame_ms,
                             (unsigned long long)st.frames_discarded_seek,
                             (double)pf.pts_us / 1000000.0,
                             video_rel, (double)audio_clock_seconds,
                             evo_audio_queue_count(),
                             (unsigned long long)evo_audio_queue_drops());
                    pp_stage_bc("SEEK_SETTLE", d);
                }
                s_was_discarding = now_discarding;
            }
            /* evo_vdec_receive() unrefs its scratch frame on the next call. */
            return 1;
        }

        static int s_eof_drained = 0;
        if (!video_video_pending_pkt) {
            video_video_pending_pkt = packet_queue_pop(&video_packet_queue);
        }
        if (video_video_pending_pkt)
            s_eof_drained = 0;

        if (!video_video_pending_pkt) {
            /*
             * End of stream: flush the decoder once so buffered pictures still
             * come out (the native backend holds a small PTS-reorder window;
             * FFmpeg buffers frame-threaded latency). Send a NULL AU, loop back
             * so evo_vdec_receive() drains the tail, then stop. Any packet
             * re-arms it: a short file, or a replay near the end, can be read
             * to EOF before this thread ever finds the queue empty.
             */
            if (!video_decode_done) {
                s_eof_drained = 0;
                usleep(100);
                return 1;
            }
            if (!s_eof_drained) {
                s_eof_drained = 1;
                evo_vdec_send(g_vdec, NULL, 0, INT64_MIN);
                continue;
            }
            return 0;
        }

        int64_t send_pts_us = INT64_MIN, send_dts_us = INT64_MIN;
        if (play_fmt && video_stream_index >= 0) {
            const AVRational tb = play_fmt->streams[video_stream_index]->time_base;
            if (video_video_pending_pkt->pts != AV_NOPTS_VALUE)
                send_pts_us = av_rescale_q(video_video_pending_pkt->pts, tb,
                                           (AVRational){ 1, 1000000 });
            /* #255: AVI gives MPEG-4 Part 2 packets a dts and no pts. */
            if (video_video_pending_pkt->dts != AV_NOPTS_VALUE)
                send_dts_us = av_rescale_q(video_video_pending_pkt->dts, tb,
                                           (AVRational){ 1, 1000000 });
        }

        int send_ret = evo_vdec_send_ts(g_vdec, video_video_pending_pkt->data,
                                        video_video_pending_pkt->size,
                                        send_pts_us, send_dts_us);

        if (send_ret == 0) {
            av_packet_free(&video_video_pending_pkt);
            continue;
        }

        if (send_ret > 0) {   /* EAGAIN: keep the packet pending, drain first */
            usleep(50);
            continue;
        }

        /* send_ret < 0 — fatal for this packet. */
        note_vdec_result(1);
        if (g_pb_decode_fatal)
            return 0;
        av_packet_free(&video_video_pending_pkt);
    }

    return 1;
}


void *video_decode_thread_func(void *arg) {

    while (video_thread_running) {
        if (
            player_paused ||
            video_decode_hold ||
            pb_prebuffer_hold ||
            pb_scrub_hold ||
            screen != SCREEN_PLAYER ||
            !video_decode_ready
        ) {
            video_decode_parked = 1;
            /* Parked: paused, off the player screen, or not ready. 1 ms was
             * 1000 pointless wakeups a second; 5 ms is still well inside a
             * frame, so nothing notices on resume. */
            usleep(5000);
            continue;
        }

        video_decode_parked = 0;
        dbg_video_thread_alive++;

        /* Audio-master wait is inside decode_next_video_frame. */
        decode_next_video_frame();
        usleep(playback_profile >= 2 ? 100 : 200);
    }

    video_thread_exited = 1;
    return NULL;
}


/* ---- §4 façade ---- */
int evo_pb_is_active(void)          { return video_decode_ready; }
int evo_pb_is_paused(void)          { return player_paused; }
int evo_pb_is_eof(void)            { return video_decode_done; }
double evo_pb_position_s(void)      { return prospero_media_clock_seconds(); }
double evo_pb_duration_s(void)      { return media_duration_sec; }
double evo_pb_audio_clock_s(void)   { return (double)audio_clock_seconds; }
double evo_pb_video_clock_s(void)   { return video_clock_seconds; }
double evo_pb_video_fps(void)       { return video_fps; }
int evo_pb_active_backend(void)     { return (int)evo_vdec_active(g_vdec); }

void evo_pb_queue_depth(int *vpkts, int *apkts, int *ablocks)
{
    if (vpkts)  *vpkts  = packet_queue_count(&video_packet_queue);
    if (apkts)  *apkts  = packet_queue_count(&audio_packet_queue);
    if (ablocks) *ablocks = evo_audio_queue_count();
}
