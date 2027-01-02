/*
 * tests/test_cov_pp.c - the presentation clock (pp_clock.c) and the frame
 * hand-off (pp_playback.c), with no decoder and no GPU: frames are plain byte
 * buffers, and an injected clock source sets "now" so pacing decisions are
 * exact instead of timing-dependent.
 */

#include "pp_clock.h"
#include "pp_p95.h"
#include "pp_playback.h"
#include "evo_sdr_matrix.h"
#include "evo_frame_slots.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

static int64_t g_now = 0;               /* the clock source's answer */
static int64_t src_now(void *u) { (void)u; return g_now; }

/* Answers `first` once, then `later` (a clock that jumps while a frame waits). */
static int64_t g_first, g_later;
static int g_calls;
static int64_t src_jump(void *u) { (void)u; return g_calls++ == 0 ? g_first : g_later; }

static void pp_clock_tests(void)
{
    pp_clock c;
    pp_clock_stats st;
    TEST_START("pp clock: source, lag, drops, early waits");
    pp_clock_init(&c, 0, 0);
    TEST_ASSERT(c.max_late_us == 80000 && c.max_early_us == 250000 && c.stats.min_lag_us == INT64_MAX, "defaults");
    pp_clock_init(NULL, 1, 1);
    pp_clock_init(&c, 80000, 3000);
    TEST_ASSERT(pp_clock_media_us(&c) == 0 && pp_clock_media_us(NULL) == 0, "not started");

    struct timespec before, after;
    clock_gettime(CLOCK_MONOTONIC, &before);
    pp_clock_start(&c, 0);
    clock_gettime(CLOCK_MONOTONIC, &after);
    TEST_ASSERT(c.host_start_us >= (uint64_t)before.tv_sec * 1000000 + before.tv_nsec / 1000 &&
                c.host_start_us <= (uint64_t)after.tv_sec * 1000000 + after.tv_nsec / 1000,
                "fallback clock uses monotonic time");
    pp_clock_set_clock_source(&c, src_now, NULL);
    pp_clock_start(&c, 1000);
    g_now = 5000000;
    TEST_ASSERT(pp_clock_media_us(&c) == 5000000, "source is the master");
    g_now = -1;
    int64_t m = pp_clock_media_us(&c);
    TEST_ASSERT(m >= 1000 && m < 1000 + 1000000, "no source answer: host time from the start pts");

    g_now = 1000000;
    TEST_ASSERT(pp_clock_wait_or_drop(&c, 800000) == PP_CLOCK_DROP, "200 ms late: drop");
    TEST_ASSERT(c.stats.late_drops == 1 && c.stats.last_lag_us == 200000, "late noted");
    TEST_ASSERT(pp_clock_wait_or_drop(&c, 950000) == PP_CLOCK_PRESENT && c.stats.on_time_presents == 1, "50 ms late: show");
    TEST_ASSERT(pp_clock_wait_or_drop(&c, 1000300) == PP_CLOCK_PRESENT && c.stats.early_sleeps == 0, "0.3 ms early: no wait");
    TEST_ASSERT(pp_clock_wait_or_drop(&c, 1002000) == PP_CLOCK_PRESENT && c.stats.early_sleeps == 1 &&
                c.stats.wait_us_total == 2000, "2 ms early: waits it out");
    TEST_ASSERT(pp_clock_wait_or_drop(&c, 9000000) == PP_CLOCK_PRESENT && c.stats.wait_us_total == 5000, "far early: wait capped at max_early");
    pp_clock_get_stats(&c, &st);
    TEST_ASSERT(st.lag_samples == 5 && st.max_lag_us == 200000 && st.min_lag_us == -8000000 &&
                st.sum_lag_us == 200000 + 50000 - 300 - 2000 - 8000000, "lag stats");

    /* The master jumps ahead while the frame waits: dropped on the re-check. */
    pp_clock_set_clock_source(&c, src_jump, NULL);
    g_calls = 0; g_first = 1000000; g_later = 2000000;
    TEST_ASSERT(pp_clock_wait_or_drop(&c, 1002000) == PP_CLOCK_DROP && c.stats.late_drops == 2, "late after the wait");

    pp_clock_set_clock_source(&c, src_now, NULL);
    pp_clock_pause(&c);
    TEST_ASSERT(pp_clock_is_paused(&c) && pp_clock_wait_or_drop(&c, 1000000) == PP_CLOCK_DROP, "paused: never shown");
    TEST_ASSERT(pp_clock_wait_or_drop(NULL, 0) == PP_CLOCK_PRESENT && !pp_clock_is_paused(NULL), "null clock");
    pp_clock_get_stats(&c, NULL);
    pp_clock_get_stats(NULL, &st);

    /* Not started: the first frame starts it. */
    pp_clock_init(&c, 80000, 3000);
    pp_clock_set_clock_source(&c, src_now, NULL);
    g_now = 7000;
    TEST_ASSERT(pp_clock_wait_or_drop(&c, 7000) == PP_CLOCK_PRESENT && c.started && c.media_start_pts_us == 7000, "auto start");
    TEST_PASS();
}

static void pp_clock_pause_tests(void)
{
    pp_clock c;
    TEST_START("pp clock: pause, resume, re-anchor, reset");
    pp_clock_init(&c, 50000, 60000);
    pp_clock_pause(&c);                              /* not started: no-op */
    TEST_ASSERT(!c.paused && c.stats.pause_count == 0, "pause before start");
    pp_clock_start(&c, 0);
    usleep(5000);
    pp_clock_pause(&c);
    pp_clock_pause(&c);
    const int64_t at = pp_clock_media_us(&c);
    TEST_ASSERT(c.paused && c.stats.pause_count == 1 && at >= 5000, "paused once");
    usleep(30000);
    TEST_ASSERT(pp_clock_media_us(&c) == at, "frozen while paused");
    pp_clock_resume(&c);
    pp_clock_resume(&c);
    const int64_t after = pp_clock_media_us(&c);
    TEST_ASSERT(c.stats.resume_count == 1 && after >= at && after - at < 20000, "the pause is not counted");

    pp_clock_reanchor(&c, 5000000);
    int64_t m = pp_clock_media_us(&c);
    TEST_ASSERT(m >= 5000000 && m < 5100000 && c.stats.reset_count == 1, "re-anchored");
    pp_clock_reanchor(NULL, 1);

    pp_clock_set_clock_source(&c, src_now, NULL);
    g_now = 100;
    pp_clock_wait_or_drop(&c, 100);
    pp_clock_reset(&c);
    TEST_ASSERT(!c.started && c.max_late_us == 50000 && c.max_early_us == 60000 && c.clock_source == src_now, "limits and source kept");
    TEST_ASSERT(c.stats.reset_count == 2 && c.stats.lag_samples == 0 && c.stats.min_lag_us == INT64_MAX &&
                c.stats.pause_count == 1, "lag stats cleared, counters kept");
    pp_clock_reset(NULL);
    pp_clock_set_clock_source(NULL, src_now, NULL);
    TEST_PASS();
}

/* ---- pp_playback ---- */

enum { W = 64, H = 36, CH = 48 };
static uint8_t s_y[W * CH], s_uv[W * CH / 2], s_u[W * CH / 2], s_v[W * CH / 2];
static uint8_t s_y16[W * 2 * CH];

static pp_frame nv12(int64_t pts)
{
    pp_frame f;
    memset(&f, 0, sizeof f);
    f.format = PP_FRAME_NV12;
    f.width = W - 1;                     /* odd width: texture rounds up */
    f.height = H;
    f.coded_height = CH;
    f.planes[0] = s_y;
    f.planes[1] = s_uv;
    f.strides[0] = W;
    f.strides[1] = W;
    f.pts_us = pts;
    f.color_trc = 16;
    f.color_space = AVCOL_SPC_BT709;
    return f;
}

static void pp_publish_tests(void)
{
    pp_playback pb;
    pp_video_frame vf;
    float ph = 9.0f;
    TEST_START("pp playback: publish, pace, late drops, frame read");
    pp_playback_init(&pb);
    TEST_ASSERT(pb.out_w == 1920 && pb.aspect == PP_ASPECT_FIT && pb.next_pts_us == -1, "defaults");
    TEST_ASSERT(pp_playback_set_output(&pb, 32, 32, PP_ASPECT_FILL) == -1, "too small");
    TEST_ASSERT(pp_playback_set_output(&pb, 3840, 2160, PP_ASPECT_STRETCH) == 0 && pb.stats.output_w == 3840 &&
                pb.stats.aspect == PP_ASPECT_STRETCH, "output set");

    memset(s_y, 0, sizeof s_y);
    s_y[0] = 77;
    pp_frame f = nv12(0);
    TEST_ASSERT(pp_playback_push_frame(&pb, &f) == -1 && pp_playback_push_frame(NULL, &f) == -1, "no file open");
    TEST_ASSERT(!pp_playback_get_video_frame(&pb, &vf) && !vf.ready && !pp_playback_has_display(&pb), "nothing yet");

    pp_playback_on_file_open(&pb);
    pp_playback_set_clock_source(&pb, src_now, NULL);
    g_now = 0;
    TEST_ASSERT(pp_playback_push_frame(&pb, &f) == 0 && pp_playback_has_display(&pb), "first frame starts the clock");
    TEST_ASSERT(evo_sdr_use_709(AVCOL_SPC_BT709, 480), "SD tagged 709");
    TEST_ASSERT(!evo_sdr_use_709(AVCOL_SPC_SMPTE170M, 1080) &&
                !evo_sdr_use_709(AVCOL_SPC_BT470BG, 720), "HD tagged 601");
    TEST_ASSERT(!evo_sdr_use_709(AVCOL_SPC_UNSPECIFIED, 576) &&
                evo_sdr_use_709(AVCOL_SPC_UNSPECIFIED, 720), "untagged fallback");
    TEST_ASSERT(pb.stats.sample_luma == 77 && pb.stats.frames_published == 1, "first luma byte sampled");
    TEST_ASSERT(pp_playback_get_video_frame(&pb, &vf) && vf.ready && !vf.held && vf.y != s_y && vf.uv != s_uv && vf.y[0] == 77, "owned planes");
    TEST_ASSERT(vf.coded_w == W && vf.coded_h == CH && vf.disp_w == W - 1 && vf.disp_h == H && vf.y_pitch == W &&
                vf.color_trc == 16 && vf.color_space == AVCOL_SPC_BT709 && !vf.ten_bit, "sizes");

    const int64_t first_serial = vf.serial;
    for (int i = 0; i < 12; ++i) {
        s_y[0] = (uint8_t)i;
        TEST_ASSERT(pp_playback_push_frame(&pb, &f) == 0 && vf.y[0] == 77, "reader survives decoder wrap");
    }
    TEST_ASSERT(pp_playback_get_video_frame(&pb, &vf) && vf.serial != first_serial &&
                vf.y[0] == 11 && vf.pts_us == 0, "new publication at repeated zero");
    f.strides[0] = W - 2;
    TEST_ASSERT(pp_playback_push_frame(&pb, &f) == -4, "short pitch");
    f.strides[0] = -W;
    f.planes[0] = s_y + (H - 1) * W;
    TEST_ASSERT(pp_playback_push_frame(&pb, &f) == 0 && pp_playback_get_video_frame(&pb, &vf) &&
                vf.y[(H - 1) * W] == 11, "bottom-up luma");
    g_now = 40000;
    f = nv12(40000);
    TEST_ASSERT(pp_playback_push_frame(&pb, &f) == 0 && pb.display_pts_us == 40000 && pb.prev_pts_us == 0, "on time");
    g_now = 60000;
    TEST_ASSERT(pp_playback_get_interp_phase(&pb, &ph) == 1 && ph > 0.49f && ph < 0.51f, "half way to the next frame");
    g_now = 500000;
    TEST_ASSERT(pp_playback_get_interp_phase(&pb, &ph) == 1 && ph == 1.0f, "phase capped at 1");
    TEST_ASSERT(!pp_playback_get_interp_phase(&pb, NULL) && !pp_playback_get_interp_phase(NULL, &ph) && ph == 0.0f, "args");

    /* Audio master: late frames are dropped until video catches up, never resynced. */
    g_now = 2000000;
    for (int i = 0; i < 25; i++) {
        f = nv12(100000 + i);
        TEST_ASSERT(pp_playback_push_frame(&pb, &f) == 1, "late under audio master");
    }
    TEST_ASSERT(pb.stats.frames_late_dropped == 25 && pb.late_drop_streak == 0, "no resync with a master");

    /* No master: a long run of late frames means the clock is wrong; re-based. */
    pp_playback_set_clock_source(&pb, NULL, NULL);
    const uint64_t resets = pb.stats.clock_resets;
    int published = -1;
    for (int i = 0; i < 20 && published < 0; i++) {
        f = nv12(-10000000);
        if (pp_playback_push_frame(&pb, &f) == 0) published = i;
    }
    TEST_ASSERT(published == 19 && pb.stats.clock_resets == resets + 1, "re-based on the 20th late frame");

    f = nv12(pb.display_pts_us);
    f.planes[0] = NULL;
    TEST_ASSERT(pp_playback_push_frame(&pb, &f) == -4, "no luma plane");
    f = nv12(pb.display_pts_us);
    f.format = PP_FRAME_RGBA;
    TEST_ASSERT(pp_playback_push_frame(&pb, &f) == -4, "RGBA not supported here");

    /* 10-bit planar with default strides. */
    pp_playback_set_clock_source(&pb, src_now, NULL);
    pp_playback_on_file_open(&pb);
    TEST_ASSERT(!pp_playback_has_display(&pb) && pb.stats.frames_in == 0, "a new file starts clean");
    memset(&f, 0, sizeof f);
    f.format = PP_FRAME_YUV420P10;
    f.width = W;
    f.height = H + 1;                    /* odd height: rounded up */
    f.planes[0] = s_y16;
    f.planes[1] = s_u;
    f.planes[2] = s_v;
    g_now = 0;
    TEST_ASSERT(pp_playback_push_frame(&pb, &f) == 0 && pp_playback_get_video_frame(&pb, &vf), "10-bit planar");
    TEST_ASSERT(vf.ten_bit && !vf.uv && vf.u && vf.u != s_u && vf.v && vf.v != s_v && vf.y_pitch == W * 2 && vf.u_pitch == W &&
                vf.v_pitch == W && vf.coded_h == H + 2 && vf.disp_h == H + 1, "planar pitches");

    pp_playback_on_file_close(&pb);
    TEST_ASSERT(!pp_playback_has_display(&pb) && !pp_playback_get_video_frame(&pb, &vf), "closed");
    TEST_ASSERT(!pp_playback_get_video_frame(&pb, NULL) && !pp_playback_get_video_frame(NULL, &vf), "args");
    pp_playback_shutdown(&pb);
    pp_playback_shutdown(NULL);
    pp_playback_on_file_open(NULL);
    pp_playback_on_file_close(NULL);
    TEST_PASS();
}

static void pp_hold_tests(void)
{
    pp_playback pb;
    pp_video_frame vf;
    float ph;
    static const uint8_t rpu[24] = { 1, 2, 3, 4, 5 };
    TEST_START("pp playback: pause and seek hold a copy of the frame");
    pp_playback_init(&pb);
    pp_playback_on_file_open(&pb);
    pp_playback_set_clock_source(&pb, src_now, NULL);

    /* Before any frame there is nothing to hold. */
    pp_playback_pause(&pb);
    TEST_ASSERT(!pb.hold_valid, "nothing to hold");
    pp_playback_resume(&pb);

    for (size_t i = 0; i < sizeof s_y; ++i) s_y[i] = (uint8_t)i;
    for (size_t i = 0; i < sizeof s_uv; ++i) s_uv[i] = (uint8_t)(255 - i);
    pp_frame f = nv12(1000000);
    f.dovi = rpu;
    f.dovi_size = sizeof rpu;
    g_now = 1000000;
    TEST_ASSERT(pp_playback_push_frame(&pb, &f) == 0, "published");

    pp_playback_pause(&pb);
    TEST_ASSERT(pp_playback_get_video_frame(&pb, &vf) && vf.held && vf.y != s_y && vf.uv && vf.uv != s_uv, "held copy");
    TEST_ASSERT(vf.color_space == AVCOL_SPC_BT709, "held frame keeps the matrix");
    for (unsigned row = 0; row < H; ++row)
        TEST_ASSERT(!memcmp(vf.y + row * W, s_y + row * W, W - 1), "visible samples");
    TEST_ASSERT(!memcmp(vf.uv, s_uv, (size_t)W * H / 2), "same chroma");
    TEST_ASSERT(vf.dovi && vf.dovi != rpu && !memcmp(vf.dovi, rpu, sizeof rpu), "RPU copied too");
    TEST_ASSERT(!pp_playback_get_interp_phase(&pb, &ph), "no interpolation while paused");
    memset(s_y, 0xEE, sizeof s_y);          /* the decoder reuses its slot */
    TEST_ASSERT(pp_playback_get_video_frame(&pb, &vf) && vf.y[1] == 1, "the held frame does not change");
    f = nv12(1040000);
    TEST_ASSERT(pp_playback_push_frame(&pb, &f) == 1 && pb.stats.frames_published == 1, "paused: not published");
    pp_playback_resume(&pb);

    /* Seek: armed once, frames before the target dropped, first one after it starts the clock. */
    pp_playback_notify_seek_begin(&pb, 5000000);
    pp_playback_notify_seek_begin(&pb, 5000000);
    TEST_ASSERT(pb.stats.seek_requests == 1 && pb.seek_discarding && pb.hold_valid, "armed once");
    f = nv12(4000000);
    TEST_ASSERT(pp_playback_push_frame(&pb, &f) == 1 && pb.stats.frames_discarded_seek == 1, "before the target");
    TEST_ASSERT(pp_playback_get_video_frame(&pb, &vf) && vf.held, "still the held frame");
    g_now = 5000000;
    f = nv12(5000000);
    TEST_ASSERT(pp_playback_push_frame(&pb, &f) == 0 && !pb.seek_discarding && !pb.hold_valid, "first frame after the seek");
    TEST_ASSERT(pb.clock.started && pb.clock.media_start_pts_us == 5000000, "clock from the new position");
    TEST_ASSERT(pp_playback_get_video_frame(&pb, &vf) && !vf.held && vf.y != s_y, "live again");
    pp_playback_notify_seek_end(&pb, 1, 3, 10);
    TEST_ASSERT(pb.stats.seek_successes == 1, "success counted");

    /* A failed seek lets go of the held frame. */
    pp_playback_notify_seek_begin(&pb, 9000000);
    TEST_ASSERT(pb.hold_valid, "held");
    pp_playback_notify_seek_end(&pb, 0, 0, 0);
    TEST_ASSERT(pb.stats.seek_failures == 1 && !pb.seek_discarding && !pb.hold_valid, "released");
    pp_playback_notify_seek_begin(NULL, 1);
    pp_playback_notify_seek_end(NULL, 1, 0, 0);
    pp_playback_pause(NULL);
    pp_playback_resume(NULL);
    pp_playback_set_clock_source(NULL, src_now, NULL);
    pp_playback_shutdown(&pb);
    TEST_PASS();
}

static void pp_stats_tests(void)
{
    pp_playback pb;
    pp_playback_stats st;
    TEST_START("pp playback: publish-time p95 and its ring");
    uint64_t costs[256];
    for (unsigned i = 0; i < 256; ++i)
        costs[i] = 256 - i;
    TEST_ASSERT(pp_p95_us(costs, 300) == 244 && costs[0] == 256, "clamped count, ring unchanged");
    TEST_ASSERT(pp_p95_us(costs, 20) == 256 && pp_p95_us(costs, 1) == 256, "small rings");
    costs[0] = costs[1] = UINT64_MAX;
    TEST_ASSERT(pp_p95_us(costs, 2) == UINT64_MAX, "ties at full precision");
    pp_playback_init(&pb);
    TEST_ASSERT(pp_playback_convert_p95_us(&pb) == 0 && pp_playback_convert_p95_us(NULL) == 0, "empty");
    for (uint32_t i = 0; i < 100; ++i) pb.stats.convert_ring[i] = 100 - i;   /* 100..1, unsorted */
    pb.stats.convert_ring_count = 100;
    TEST_ASSERT(pp_playback_convert_p95_us(&pb) == 96, "p95 of 1..100");
    pb.stats.convert_ring_count = 0;

    pp_playback_on_file_open(&pb);
    pp_playback_set_clock_source(&pb, src_now, NULL);
    for (int i = 0; i < 260; ++i) {
        pp_frame f = nv12((int64_t)i * 1000);
        g_now = (int64_t)i * 1000;
        if (pp_playback_push_frame(&pb, &f) != 0) break;
    }
    pp_playback_get_stats(&pb, &st);
    TEST_ASSERT(st.frames_published == 260 && st.convert_ring_count == 256, "ring holds the last 256");
    TEST_ASSERT(pp_playback_convert_p95_us(&pb) <= st.convert_us_max, "p95 within the max");
    pp_playback_get_stats(&pb, NULL);
    pp_playback_get_stats(NULL, &st);
    pp_playback_shutdown(&pb);
    TEST_PASS();
}

static void pp_native_tests(void)
{
    TEST_START("pp native: retain reader and GPU until independent retirement");
    static _Alignas(256) uint8_t buffers[3][256 * CH * 3 / 2];
    unsigned refs[3] = {0};
    pp_playback pb;
    pp_video_frame view;
    pp_playback_init(&pb);
    pp_playback_on_file_open(&pb);
    pp_playback_set_clock_source(&pb, src_now, NULL);
    g_now = 0;
    for (int i = 0; i < 3; ++i) {
        pp_frame f = nv12(0);
        f.planes[0] = buffers[i];
        f.planes[1] = buffers[i] + 256 * CH;
        f.strides[0] = f.strides[1] = 256;
        f.native_refs = &refs[i];
        TEST_ASSERT(pp_playback_push_frame(&pb, &f) == 0 && refs[i] == 1, "retained");
        if (!i) {
            TEST_ASSERT(pp_playback_get_video_frame(&pb, &view) && view.y == buffers[0], "direct");
            __atomic_add_fetch(view.native_refs, 1, __ATOMIC_RELAXED);
        }
    }
    TEST_ASSERT(refs[0] == 2 && !refs[1] && refs[2] == 1 && !pb.staged_bytes, "only active leases");
    TEST_ASSERT(pp_playback_get_video_frame(&pb, &view) && refs[0] == 1, "GPU still owns the old image");
    __atomic_sub_fetch(&refs[0], 1, __ATOMIC_RELEASE);
    pp_playback_notify_seek_begin(&pb, 1000);
    pp_playback_notify_seek_begin(&pb, 2000);
    pp_frame early = nv12(1500);
    TEST_ASSERT(pp_playback_push_frame(&pb, &early) == 1 && refs[2] == 1, "latest seek wins");
    pp_playback_shutdown(&pb);
    TEST_ASSERT(!refs[0] && !refs[1] && !refs[2], "no leaked leases");
    TEST_PASS();
}

/* A decoder that returns each picture `latency` submissions late, behind a
 * four-picture reorder window and a renderer that keeps the shown picture and
 * the one before it. Every surface carries the number of the picture last
 * written to it, so an early reuse shows up as a wrong number.
 * 1 = all pictures intact, 0 = ran out of surfaces, -1 = one was overwritten. */
static int slots_replay(unsigned depth, unsigned latency, unsigned lost_every)
{
    evo_frame_slots s;
    unsigned content[EVO_FRAME_SLOTS] = {0};
    int pending[8], window[5], shown = -1, before = -1;
    unsigned id_pending[8], id_window[5], id_shown = 0, id_before = 0;
    unsigned np = 0, nw = 0;
    memset(&s, 0, sizeof s);
    for (unsigned pic = 1; pic <= 5000; ++pic) {
        unsigned mask = 0;
        for (unsigned i = 0; i < nw; ++i)
            mask |= 1u << window[i];
        const int idx = evo_frame_slots_take(&s, mask, depth);
        if (idx < 0)
            return 0;
        content[idx] = pic;
        for (unsigned i = 0; i < np; ++i)
            if (content[pending[i]] != id_pending[i])
                return -1;
        for (unsigned i = 0; i < nw; ++i)
            if (content[window[i]] != id_window[i])
                return -1;
        if ((shown >= 0 && content[shown] != id_shown) || (before >= 0 && content[before] != id_before))
            return -1;
        if (lost_every && pic % lost_every == 0)
            continue;                       /* the decoder never returns it */
        pending[np] = idx;
        id_pending[np++] = pic;
        if (np <= latency)
            continue;
        evo_frame_slots_returned(&s, pending[0]);
        window[nw] = pending[0];
        id_window[nw++] = id_pending[0];
        memmove(pending, pending + 1, --np * sizeof pending[0]);
        memmove(id_pending, id_pending + 1, np * sizeof id_pending[0]);
        if (nw <= 4)
            continue;
        if (before >= 0)
            __atomic_sub_fetch(&s.refs[before], 1, __ATOMIC_RELEASE);
        before = shown;
        id_before = id_shown;
        shown = window[0];
        id_shown = id_window[0];
        __atomic_add_fetch(&s.refs[shown], 1, __ATOMIC_RELAXED);
        memmove(window, window + 1, --nw * sizeof window[0]);
        memmove(id_window, id_window + 1, nw * sizeof id_window[0]);
    }
    return 1;
}

static void frame_slot_tests(void)
{
    TEST_START("decoder surfaces: none reused while in flight, queued or shown");
    TEST_ASSERT(slots_replay(4, 0, 0) == 1 && slots_replay(1, 0, 0) == 1, "returned in the same call");
    TEST_ASSERT(slots_replay(4, 1, 0) == 1, "one surface kept");
    for (unsigned latency = 2; latency < 4; ++latency)
        TEST_ASSERT(slots_replay(4, latency, 0) == 0, "refuse rather than overwrite");
    TEST_ASSERT(slots_replay(4, 0, 7) == 1, "a lost picture does not leak its surface");

    evo_frame_slots s;
    memset(&s, 0, sizeof s);
    for (int i = 0; i < EVO_FRAME_SLOTS; ++i)
        s.refs[i] = 1;
    TEST_ASSERT(evo_frame_slots_take(&s, 0, 4) == -1 && evo_frame_slots_leased(&s), "refuse when all are leased");
    s.refs[6] = 0;
    TEST_ASSERT(evo_frame_slots_take(&s, 0, 4) == 6 && evo_frame_slots_take(&s, 0, 4) == -1, "pending is not free");
    evo_frame_slots_reset(&s);
    TEST_ASSERT(evo_frame_slots_take(&s, 1u << 6, 4) == -1 && evo_frame_slots_take(&s, 0, 4) == 6, "a reset ends it");
    memset(s.refs, 0, sizeof s.refs);
    TEST_ASSERT(!evo_frame_slots_leased(&s), "released");
    TEST_PASS();
}

void test_cov_pp(void)
{
    frame_slot_tests();
    pp_native_tests();
    pp_clock_tests();
    pp_clock_pause_tests();
    pp_publish_tests();
    pp_hold_tests();
    pp_stats_tests();
}
