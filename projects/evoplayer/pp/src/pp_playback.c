/* Presentation scheduling and frame lifetime. Decode writes one surface
 * while the UI reads another. Native storage stays pinned through AGC. */
#include "pp_p95.h"
#include "pp_playback.h"

#include "pp_stage_breadcrumb.h"
#include "evo_boot_log.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pp_time.h"
#include <unistd.h>

static uint64_t now_ms(void)
{
    return pp_now_us() / 1000ull;
}

static pthread_mutex_t *mtx(pp_playback *pb)
{
    return (pthread_mutex_t *)pb->lock;
}

void pp_playback_init(pp_playback *pb)
{
    pthread_mutex_t *m;
    if (!pb)
        return;
    memset(pb, 0, sizeof(*pb));
    pb->acquired = -1;
    m = (pthread_mutex_t *)malloc(sizeof(pthread_mutex_t));
    if (m) {
        if (pthread_mutex_init(m, NULL) == 0)
            pb->lock = m;
        else
            free(m);
    }
    /* Cover a 125 ms frame at 8 fps. Recheck the master in bounded slices. */
    pp_clock_init(&pb->clock, 120000, 150000);
    pb->aspect = PP_ASPECT_FIT;
    pb->out_w = 1920;
    pb->out_h = 1080;
    pb->next_pts_us = -1;
    pb->prev_pts_us = -1;
    pb->stats.output_w = 1920;
    pb->stats.output_h = 1080;
    pb->stats.aspect = (int)PP_ASPECT_FIT;
}

void pp_playback_shutdown(pp_playback *pb)
{
    if (!pb)
        return;
    pp_playback_on_file_close(pb);
    for (unsigned i = 0; i < 3; ++i)
        free(pb->surfaces[i].storage);
    if (pb->lock) {
        pthread_mutex_destroy(mtx(pb));
        free(pb->lock);
        pb->lock = NULL;
    }
    memset(pb, 0, sizeof(*pb));
}

int pp_playback_set_output(pp_playback *pb, uint32_t w, uint32_t h,
                           pp_aspect_mode aspect)
{
    if (!pb || w < 64 || h < 64)
        return -1;
    if (pb->lock)
        pthread_mutex_lock(mtx(pb));
    pb->out_w = w;
    pb->out_h = h;
    pb->aspect = aspect;
    pb->stats.output_w = (int)w;
    pb->stats.output_h = (int)h;
    pb->stats.aspect = (int)aspect;
    if (pb->lock)
        pthread_mutex_unlock(mtx(pb));
    return 0;
}

void pp_playback_on_file_open(pp_playback *pb)
{
    if (!pb)
        return;
    if (pb->lock)
        pthread_mutex_lock(mtx(pb));
    pp_clock_reset(&pb->clock);
    pb->stats.clock_resets++;
    pb->generation++;
    pb->late_drop_streak = 0;
    pb->staged_bytes = 0;
    pb->active = 1;
    pb->seek_discarding = 0;
    pb->display_pts_us = 0;
    pb->next_pts_us = -1;
    pb->prev_pts_us = -1;
    /* Don't show the previous file's last frame, or hold it through its seek. */
    pb->gl_ready = 0;
    pb->hold_valid = 0;
    pb->stats.frames_in = 0;
    pb->stats.frames_converted = 0;
    pb->stats.frames_published = 0;
    pb->stats.frames_late_dropped = 0;
    pb->stats.frames_discarded_seek = 0;
    pb->stats.convert_us_total = 0;
    pb->stats.convert_us_max = 0;
    pb->stats.convert_ring_count = 0;
    pb->stats.sample_luma = 0;
    if (pb->lock)
        pthread_mutex_unlock(mtx(pb));
}

static void release_surface(pp_surface *slot)
{
    if (slot->view.native_refs) {
        __atomic_sub_fetch(slot->view.native_refs, 1, __ATOMIC_RELEASE);
        slot->view.native_refs = NULL;
    }
}

void pp_playback_on_file_close(pp_playback *pb)
{
    if (!pb)
        return;
    if (pb->lock)
        pthread_mutex_lock(mtx(pb));
    for (unsigned i = 0; i < 3; ++i)
        release_surface(&pb->surfaces[i]);
    pb->acquired = -1;
    pb->active = 0;
    pb->seek_discarding = 0;
    pp_clock_reset(&pb->clock);
    pb->stats.clock_resets++;
    pb->gl_ready = 0;
    pb->hold_valid = 0;
    pb->generation++;
    if (pb->lock)
        pthread_mutex_unlock(mtx(pb));
}

void pp_playback_pause(pp_playback *pb)
{
    if (!pb)
        return;
    if (pb->lock)
        pthread_mutex_lock(mtx(pb));
    pp_clock_pause(&pb->clock);
    ++pb->generation;
    pb->hold_valid = pb->gl_ready;
    if (pb->lock)
        pthread_mutex_unlock(mtx(pb));
}

void pp_playback_resume(pp_playback *pb)
{
    if (!pb)
        return;
    if (pb->lock)
        pthread_mutex_lock(mtx(pb));
    pp_clock_resume(&pb->clock);
    if (pb->lock)
        pthread_mutex_unlock(mtx(pb));
}

static void note_convert(pp_playback *pb, uint64_t us)
{
    uint32_t i;
    pb->stats.convert_us_total += us;
    if (us > pb->stats.convert_us_max)
        pb->stats.convert_us_max = us;
    /* Rolling ring of last 256 publish times for p95. */
    if (pb->stats.convert_ring_count < 256u) {
        i = pb->stats.convert_ring_count;
        pb->stats.convert_ring[i] = us;
        pb->stats.convert_ring_count++;
    } else {
        i = (uint32_t)(pb->stats.frames_converted % 256u);
        pb->stats.convert_ring[i] = us;
    }
}

/*
 * Late frames in a row before the presentation clock is assumed wrong and
 * re-based. Comfortably more than a genuine catch-up needs (a few frames),
 * comfortably less than a second at any frame rate.
 */
#define PP_LATE_DROP_RESYNC 20

/* Copy visible samples only. A negative stride starts at the displayed
 * top row. A decoder need not own any bytes after its last visible row. */
static void copy_rows(uint8_t *dst, int pitch, const uint8_t *src, int stride,
                      int bytes, unsigned rows, unsigned padded_rows, int bpp)
{
    if (!stride)
        stride = bytes;
    if (stride == pitch && pitch == bytes) {
        memcpy(dst, src, (size_t)pitch * rows);
    } else {
        for (unsigned i = 0; i < rows; ++i) {
            uint8_t *row = dst + (size_t)i * pitch;
            memcpy(row, src + (ptrdiff_t)i * stride, bytes);
            if (pitch > bytes)
                memcpy(row + bytes, row + bytes - bpp, bpp);
        }
    }
    for (unsigned i = rows; i < padded_rows; ++i)
        memcpy(dst + (size_t)i * pitch, dst + (size_t)(rows - 1) * pitch, pitch);
}

static int stage_surface(pp_surface *slot, const pp_frame *src)
{
    const int planar = src->format == PP_FRAME_YUV420P || src->format == PP_FRAME_YUV420P10;
    const int ten = src->format == PP_FRAME_YUV420P10 || src->format == PP_FRAME_NV12_10;
    const int bpp = ten ? 2 : 1;
    if (!planar && src->format != PP_FRAME_NV12 && src->format != PP_FRAME_NV12_10)
        return -4;
    if (!src->width || !src->height || src->width > 8192 || src->height > 8192 ||
        src->coded_height > 8192 || src->dovi_size > 65536 || (src->dovi_size && !src->dovi))
        return -4;

    const unsigned w = (src->width + 1u) & ~1u;
    const unsigned h = ((src->coded_height > src->height ? src->coded_height : src->height) + 1u) & ~1u;
    const int yp = (int)w * bpp;
    const int cp = planar ? yp / 2 : yp;
    for (int i = 0; i < (planar ? 3 : 2); ++i) {
        int bytes = i ? cp : (int)src->width * bpp;
        int stride = src->strides[i];
        if (!src->planes[i] || (stride && stride > -bytes && stride < bytes))
            return -4;
    }
    const size_t ysize = (size_t)yp * h;
    const size_t pixels = ysize + ysize / 2;
    const int direct = src->native_refs && !planar && h == src->coded_height &&
                       src->strides[0] >= yp && src->strides[1] >= cp &&
                       !(((uintptr_t)src->planes[0] | (uintptr_t)src->planes[1] |
                          (unsigned)src->strides[0] | (unsigned)src->strides[1]) & 255u);
    const size_t meta = direct ? 0 : (pixels + 15u) & ~(size_t)15;
    const size_t need = meta + src->dovi_size;
    if (need > slot->capacity) {
        uint8_t *buf = realloc(slot->storage, need);
        if (!buf)
            return -5;
        slot->storage = buf;
        slot->capacity = need;
    }
    if (src->dovi_size)
        memcpy(slot->storage + meta, src->dovi, src->dovi_size);
    slot->view = (pp_video_frame){
        .coded_w = w, .coded_h = h, .disp_w = src->width, .disp_h = src->height,
        .ready = 1, .ten_bit = ten, .pts_us = src->pts_us,
        .color_trc = src->color_trc, .color_space = src->color_space,
        .chroma_loc = src->chroma_loc,
        .sample_aspect = src->sample_aspect,
        .dovi = src->dovi_size ? slot->storage + meta : NULL
    };
    if (direct) {
        slot->view.y = src->planes[0];
        slot->view.uv = src->planes[1];
        slot->view.y_pitch = src->strides[0];
        slot->view.uv_pitch = src->strides[1];
        slot->view.native_refs = src->native_refs;
        __atomic_add_fetch(src->native_refs, 1, __ATOMIC_RELAXED);
        return 0;
    }
    uint8_t *y = slot->storage, *uv = y + ysize;
    copy_rows(y, yp, src->planes[0], src->strides[0], (int)src->width * bpp, src->height, h, bpp);
    for (int i = 1; i <= (planar ? 2 : 1); ++i)
        copy_rows(uv + (i - 1) * (ysize / 4), cp, src->planes[i], src->strides[i],
                  cp, (src->height + 1) / 2, h / 2, bpp);
    slot->view.y = y;
    slot->view.y_pitch = yp;
    if (planar) {
        slot->view.u = uv;
        slot->view.v = uv + ysize / 4;
        slot->view.u_pitch = slot->view.v_pitch = cp;
    } else {
        slot->view.uv = uv;
        slot->view.uv_pitch = cp;
    }
    return (int)pixels;
}

int pp_playback_push_frame(pp_playback *pb, const pp_frame *src)
{
    if (!pb || !src || !pb->lock)
        return -1;

    pthread_mutex_lock(mtx(pb));
    if (!pb->active) {
        pthread_mutex_unlock(mtx(pb));
        return -1;
    }
    pb->stats.frames_in++;
    const int seeking = pb->seek_discarding;
    if (seeking && src->pts_us < pb->seek_target_us) {
        pb->stats.frames_discarded_seek++;
        pthread_mutex_unlock(mtx(pb));
        return 1;
    }
    if (!seeking && pp_clock_is_paused(&pb->clock)) {
        pthread_mutex_unlock(mtx(pb));
        return 1;
    }
    const uint64_t generation = pb->generation;
    int index = 0;
    while (index == pb->latest || index == pb->acquired)
        ++index;
    pb->next_pts_us = src->pts_us;
    pp_clock clock = pb->clock;
    pthread_mutex_unlock(mtx(pb));

    /* Never sleep or copy while holding the presentation mutex. A pause,
     * seek or source change invalidates both the decision and the copy. */
    int late = !seeking && clock.started &&
               pp_clock_wait_or_drop(&clock, src->pts_us) == PP_CLOCK_DROP;
    if (late) {
        pthread_mutex_lock(mtx(pb));
        if (generation != pb->generation) {
            pthread_mutex_unlock(mtx(pb));
            return 1;
        }
        pb->clock.stats = clock.stats;
        if (clock.master_valid || ++pb->late_drop_streak < PP_LATE_DROP_RESYNC) {
            pb->stats.frames_late_dropped++;
            pthread_mutex_unlock(mtx(pb));
            return 1;
        }
        pthread_mutex_unlock(mtx(pb));
    }

    const uint64_t t0 = pp_now_us();
    pp_surface *slot = &pb->surfaces[index];
    int copied = stage_surface(slot, src);
    if (copied < 0)
        return copied;

    pthread_mutex_lock(mtx(pb));
    if (generation != pb->generation || !pb->active) {
        release_surface(slot);
        pthread_mutex_unlock(mtx(pb));
        return 1;
    }
    pb->clock.stats = clock.stats;
    if (seeking || late) {
        pp_clock_reset(&pb->clock);
        pb->stats.clock_resets++;
    }
    if (!pb->clock.started)
        pp_clock_start(&pb->clock, src->pts_us);
    if (seeking) {
        pb->seek_discarding = 0;
        if (pb->seek_begin_ms)
            pb->stats.seek_to_first_frame_ms = now_ms() - pb->seek_begin_ms;
        pb->seek_begin_ms = 0;
    }
    pb->late_drop_streak = 0;
    if (pb->latest != pb->acquired)
        release_surface(&pb->surfaces[pb->latest]);
    pb->latest = index;
    slot->view.serial = ++pb->serial;
    pb->staged_bytes += (uint64_t)copied;
    pb->gl_ready = 1;
    pb->hold_valid = 0;          /* live frames again */
    pb->prev_pts_us = pb->display_pts_us;
    pb->display_pts_us = src->pts_us;
    pb->stats.frames_converted++;
    pb->stats.frames_published++;
    if (pb->stats.sample_luma == 0)
        pb->stats.sample_luma = src->planes[0][0];
    note_convert(pb, pp_now_us() - t0);
    int first = pb->stats.frames_converted == 1;
    pthread_mutex_unlock(mtx(pb));
    if (first)
        pp_stage_bc_checkpoint("010_FIRST_FRAME_DECODED", "owned surface");
    return 0;
}

int pp_playback_has_display(const pp_playback *pb)
{
    if (!pb || !pb->lock)
        return 0;
    pthread_mutex_lock((pthread_mutex_t *)pb->lock);
    int ready = pb->gl_ready;
    pthread_mutex_unlock((pthread_mutex_t *)pb->lock);
    return ready;
}

int pp_playback_get_video_frame(pp_playback *pb, pp_video_frame *f)
{
    int got = 0;
    if (f)
        memset(f, 0, sizeof(*f));
    if (!pb || !f)
        return 0;
    if (pb->lock)
        pthread_mutex_lock(mtx(pb));
    if (pb->gl_ready) {
        if (pb->acquired >= 0 && pb->acquired != pb->latest)
            release_surface(&pb->surfaces[pb->acquired]);
        pb->acquired = pb->latest;
        *f = pb->surfaces[pb->acquired].view;
        f->held = pb->hold_valid;
        got = 1;
    }
    if (pb->lock)
        pthread_mutex_unlock(mtx(pb));
    return got;
}

int pp_playback_get_interp_phase(pp_playback *pb, float *phase)
{
    if (phase)
        *phase = 0.0f;
    if (!pb || !phase)
        return 0;

    int64_t pts_a, pts_b, prev_pts;
    int ready;
    if (pb->lock)
        pthread_mutex_lock(mtx(pb));
    pts_a = pb->display_pts_us;
    pts_b = pb->next_pts_us;
    prev_pts = pb->prev_pts_us;
    pp_clock clock = pb->clock;
    ready = pb->active && clock.started && !clock.paused && !pb->seek_discarding &&
            pb->gl_ready && !pb->hold_valid;
    if (pb->lock)
        pthread_mutex_unlock(mtx(pb));

    if (!ready)
        return 0;

    int64_t dur_us = 0;
    if (pts_b > pts_a) {
        if (__builtin_sub_overflow(pts_b, pts_a, &dur_us))
            return 0;
    } else if (pts_a > prev_pts && prev_pts >= 0) {
        dur_us = pts_a - prev_pts;
    }

    if (dur_us < 8000 || dur_us > 120000)
        return 0;

    int64_t now_media = pp_clock_media_us(&clock);
    int64_t elapsed;
    if (__builtin_sub_overflow(now_media, pts_a, &elapsed))
        return 0;
    if (elapsed < 0)
        elapsed = 0;

    float t = (float)elapsed / (float)dur_us;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;

    *phase = t;
    return 1;
}

void pp_playback_set_clock_source(pp_playback *pb, pp_clock_source_fn fn, void *user)
{
    if (!pb)
        return;
    if (pb->lock)
        pthread_mutex_lock(mtx(pb));
    pp_clock_set_clock_source(&pb->clock, fn, user);
    if (pb->lock)
        pthread_mutex_unlock(mtx(pb));
}

void pp_playback_notify_seek_begin(pp_playback *pb, int64_t target_pts_us)
{
    if (!pb)
        return;
    /* Both the UI and demux announce a seek. Arm each target once. */
    if (pb->lock)
        pthread_mutex_lock(mtx(pb));
    if (pb->seek_discarding && pb->seek_target_us == target_pts_us) {
        if (pb->lock)
            pthread_mutex_unlock(mtx(pb));
        return;
    }
    pb->stats.seek_requests++;
    pb->seek_discarding = 1;
    pb->seek_target_us = target_pts_us;
    pb->seek_begin_ms = now_ms();
    pb->next_pts_us = -1;
    pb->prev_pts_us = -1;
    pp_clock_pause(&pb->clock);
    pb->generation++;
    pb->hold_valid = pb->gl_ready;
    if (pb->lock)
        pthread_mutex_unlock(mtx(pb));
}

void pp_playback_notify_seek_end(pp_playback *pb, int success,
                                 uint64_t discarded, uint64_t elapsed_ms)
{
    if (!pb)
        return;
    (void)discarded;
    (void)elapsed_ms;
    if (pb->lock)
        pthread_mutex_lock(mtx(pb));
    if (success) {
        pb->stats.seek_successes++;
    } else {
        ++pb->generation;
        pp_clock_resume(&pb->clock);
        pb->stats.seek_failures++;
        pb->seek_discarding = 0;
        pb->hold_valid = 0;
    }
    if (pb->lock)
        pthread_mutex_unlock(mtx(pb));
}

void pp_playback_get_stats(const pp_playback *pb, pp_playback_stats *out)
{
    if (!pb || !out)
        return;
    if (pb->lock)
        pthread_mutex_lock((pthread_mutex_t *)pb->lock);
    *out = pb->stats;
    if (pb->lock)
        pthread_mutex_unlock((pthread_mutex_t *)pb->lock);
}

uint64_t pp_playback_convert_p95_us(const pp_playback *pb)
{
    return pb ? pp_p95_us(pb->stats.convert_ring, pb->stats.convert_ring_count) : 0;
}

void pp_playback_log_stats(const pp_playback *pb)
{
    pp_clock_stats cs;
    uint64_t avg = 0;
    if (!pb)
        return;
    pp_clock_get_stats(&pb->clock, &cs);
    if (pb->stats.frames_converted)
        avg = pb->stats.convert_us_total / pb->stats.frames_converted;
    evo_boot_log("stats staged_bytes=%llu", (unsigned long long)pb->staged_bytes);
    evo_boot_log("stats output=%ux%u aspect=%d", pb->out_w, pb->out_h, (int)pb->aspect);
    evo_boot_log("stats frames_in=%llu converted=%llu published=%llu late_drop=%llu seek_disc=%llu",
            (unsigned long long)pb->stats.frames_in,
            (unsigned long long)pb->stats.frames_converted,
            (unsigned long long)pb->stats.frames_published,
            (unsigned long long)pb->stats.frames_late_dropped,
            (unsigned long long)pb->stats.frames_discarded_seek);
    evo_boot_log("stats publish_us_avg=%llu p95=%llu max=%llu",
            (unsigned long long)avg,
            (unsigned long long)pp_playback_convert_p95_us(pb),
            (unsigned long long)pb->stats.convert_us_max);
    evo_boot_log("stats seek_req=%llu ok=%llu fail=%llu clock_resets=%llu seek_to_first_ms=%llu",
            (unsigned long long)pb->stats.seek_requests,
            (unsigned long long)pb->stats.seek_successes,
            (unsigned long long)pb->stats.seek_failures,
            (unsigned long long)pb->stats.clock_resets,
            (unsigned long long)pb->stats.seek_to_first_frame_ms);
    evo_boot_log("stats clock_late_drops=%llu early_sleeps=%llu pause=%llu resume=%llu sample_luma=%u",
            (unsigned long long)cs.late_drops,
            (unsigned long long)cs.early_sleeps,
            (unsigned long long)cs.pause_count,
            (unsigned long long)cs.resume_count,
            (unsigned)pb->stats.sample_luma);
}
