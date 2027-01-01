/*
 * tests/test_agc_upscale_key.c - typed upscaler reuse key and predicate
 * (media/include/evo_agc_upscale_key.h, used by evo_agc_runtime.c).
 */

#include "evo_agc_upscale_key.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

typedef struct {
    int      mode;
    int      net;
    int      ten_bit;
    uint32_t src_w;
    uint32_t src_h;
    int      x0, y0, x1, y1;
    float    uv[4];
    int      pipe_id;
    int      is_hdr;
    int      color_trc;
    int      deep_black;
    int      hdr_peak_nits;
    int      hdr_map_mode;
    int      restore;
    int      has_dovi;
} key_inputs_t;

static key_inputs_t base_inputs(void)
{
    key_inputs_t in;
    memset(&in, 0, sizeof(in));
    in.mode = EVO_AGC_UPSCALE_AI;
    in.net = 1; /* AI Large */
    in.ten_bit = 0;
    in.src_w = 1920u;
    in.src_h = 1080u;
    in.x0 = 0;
    in.y0 = 0;
    in.x1 = 3840;
    in.y1 = 2160;
    in.uv[0] = 0.0f;
    in.uv[1] = 0.0f;
    in.uv[2] = 1.0f;
    in.uv[3] = 1.0f;
    in.pipe_id = EVO_AGC_PIPE_VIDEO_NV12_709;
    in.is_hdr = 0;
    in.color_trc = 1;
    in.deep_black = EVO_AGC_DEEP_BLACK_OFF;
    in.hdr_peak_nits = 0;
    in.hdr_map_mode = 0;
    in.restore = 0;
    in.has_dovi = 0;
    return in;
}

static void build_from(evo_agc_up_net_key_t *out, const key_inputs_t *in)
{
    evo_agc_up_build_key(out, in->mode, in->net, in->ten_bit,
                         in->src_w, in->src_h,
                         in->x0, in->y0, in->x1, in->y1,
                         in->uv, in->pipe_id, in->is_hdr, in->color_trc,
                         in->deep_black, in->hdr_peak_nits, in->hdr_map_mode,
                         in->restore, in->has_dovi);
}

static void test_identical_inputs_reuse(void)
{
    TEST_START("agc upscale key: identical inputs reuse");
    key_inputs_t in = base_inputs();
    evo_agc_up_net_key_t a, b;

    /* Different uninitialised stack patterns must not affect memcmp(). */
    memset(&a, 0xAA, sizeof(a));
    memset(&b, 0x55, sizeof(b));
    build_from(&a, &in);
    build_from(&b, &in);

    TEST_ASSERT(evo_agc_up_key_reusable(&a), "AI Large key is reusable");
    TEST_ASSERT(evo_agc_up_can_reuse(1, 42000, &a, 42000, &b), "identical AI Large reuses");
    TEST_ASSERT(!evo_agc_up_can_reuse(0, 42000, &a, 42000, &b), "net_valid=0 blocks reuse");
    TEST_ASSERT(!evo_agc_up_can_reuse(1, 42000, &a, 42001, &b), "different pts blocks reuse");
    TEST_ASSERT(!evo_agc_up_can_reuse(1, INT64_MIN, &a, INT64_MIN, &b), "INT64_MIN never reuses");

    /* Sharp leaves net == 0 and must remain reusable. */
    in.mode = EVO_AGC_UPSCALE_SHARP;
    in.net = 0;
    build_from(&a, &in);
    build_from(&b, &in);
    TEST_ASSERT(evo_agc_up_can_reuse(1, 42000, &a, 42000, &b), "Sharp (net 0) reuses");

    /* Boolean fields normalise non-zero values to 1. */
    in = base_inputs();
    in.ten_bit = 1;
    in.is_hdr = 1;
    in.restore = 1;
    build_from(&a, &in);
    in.ten_bit = 2;
    in.is_hdr = 3;
    in.restore = 4;
    build_from(&b, &in);
    TEST_ASSERT(evo_agc_up_can_reuse(1, 42000, &a, 42000, &b), "normalised bools match");

    /* NULL guards. */
    TEST_ASSERT(!evo_agc_up_key_reusable(NULL), "NULL key not reusable");
    TEST_ASSERT(!evo_agc_up_can_reuse(1, 42000, NULL, 42000, &b), "NULL cached key rejected");
    TEST_ASSERT(!evo_agc_up_can_reuse(1, 42000, &a, 42000, NULL), "NULL live key rejected");
    evo_agc_up_build_key(&a, in.mode, in.net, 0, 640u, 360u, 0, 0, 1280, 720, NULL,
                         EVO_AGC_PIPE_VIDEO_NV12, 0, 1, 0, 0, 0, 0, 0);
    TEST_ASSERT(a.uv_bits[0] == 0u && a.uv_bits[1] == 0u &&
                a.uv_bits[2] == 0u && a.uv_bits[3] == 0u, "NULL uv zeroes uv_bits");
    TEST_PASS();
}

static void test_single_field_changes_invalidate(void)
{
    TEST_START("agc upscale key: single field changes miss");
    const key_inputs_t base = base_inputs();
    evo_agc_up_net_key_t cached, live;
    build_from(&cached, &base);

    for (int f = 0; f < 20; ++f) {
        key_inputs_t mod = base;
        switch (f) {
        case 0:  mod.mode = EVO_AGC_UPSCALE_SHARP; break;
        case 1:  mod.net = 2; break;
        case 2:  mod.ten_bit = 1; break;
        case 3:  mod.src_w = 1280u; break;
        case 4:  mod.src_h = 720u; break;
        case 5:  mod.x0 = 1; break;
        case 6:  mod.y0 = 1; break;
        case 7:  mod.x1 = 3839; break;
        case 8:  mod.y1 = 2159; break;
        case 9:  mod.uv[0] = 0.01f; break;
        case 10: mod.uv[1] = 0.01f; break;
        case 11: mod.uv[2] = 0.99f; break;
        case 12: mod.uv[3] = 0.99f; break;
        case 13: mod.pipe_id = EVO_AGC_PIPE_VIDEO_NV12; break;
        case 14: mod.is_hdr = 1; break;
        case 15: mod.color_trc = 6; break;
        case 16: mod.deep_black = EVO_AGC_DEEP_BLACK_LOW; break;
        case 17: mod.hdr_peak_nits = 1000; break;
        case 18: mod.hdr_map_mode = 1; break;
        case 19: mod.restore = 1; break;
        default: break;
        }
        build_from(&live, &mod);
        TEST_ASSERT(!evo_agc_up_can_reuse(1, 42000, &cached, 42000, &live),
                    "changing one field must prevent reuse");
    }

    /* Two uv rects that collided under the old float sum (both = 13.0f). */
    key_inputs_t uv_a = base;
    key_inputs_t uv_b = base;
    uv_a.uv[0] = 0.0f; uv_a.uv[1] = 0.0f; uv_a.uv[2] = 0.0f; uv_a.uv[3] = 1.0f;
    uv_b.uv[0] = 1.0f; uv_b.uv[1] = 4.0f; uv_b.uv[2] = 0.0f; uv_b.uv[3] = 0.0f;
    build_from(&cached, &uv_a);
    build_from(&live, &uv_b);
    TEST_ASSERT(!evo_agc_up_can_reuse(1, 42000, &cached, 42000, &live),
                "uv float-sum collision must not reuse");

    /* Exact byte compare distinguishes +0.0f from -0.0f. */
    uv_a = base;
    uv_b = base;
    uv_a.uv[0] = 0.0f;
    uv_b.uv[0] = -0.0f;
    build_from(&cached, &uv_a);
    build_from(&live, &uv_b);
    TEST_ASSERT(!evo_agc_up_can_reuse(1, 42000, &cached, 42000, &live),
                "+0.0f vs -0.0f uv must not reuse");
    TEST_PASS();
}

static void test_dovi_and_net0_never_reuse(void)
{
    TEST_START("agc upscale key: dovi, net 0 and off never reuse");
    key_inputs_t in = base_inputs();
    evo_agc_up_net_key_t a, b;

    /* Dolby Vision parameter block present: never reuse even if identical. */
    in.has_dovi = 1;
    build_from(&a, &in);
    build_from(&b, &in);
    TEST_ASSERT(!evo_agc_up_key_reusable(&a), "dovi key is not reusable");
    TEST_ASSERT(!evo_agc_up_can_reuse(1, 42000, &a, 42000, &b), "dovi never reuses");

    /* Non-dovi cached vs dovi live also misses. */
    in.has_dovi = 0;
    build_from(&a, &in);
    TEST_ASSERT(!evo_agc_up_can_reuse(1, 42000, &a, 42000, &b), "non-dovi to dovi misses");

    /* AI Standard (net 0, #293): never reuse even if identical. */
    in = base_inputs();
    in.mode = EVO_AGC_UPSCALE_AI;
    in.net = 0;
    build_from(&a, &in);
    build_from(&b, &in);
    TEST_ASSERT(!evo_agc_up_key_reusable(&a), "AI Standard (net 0) not reusable");
    TEST_ASSERT(!evo_agc_up_can_reuse(1, 42000, &a, 42000, &b), "AI Standard (net 0) never reuses");

    /* Off mode never reuses. */
    in = base_inputs();
    in.mode = EVO_AGC_UPSCALE_OFF;
    build_from(&a, &in);
    build_from(&b, &in);
    TEST_ASSERT(!evo_agc_up_key_reusable(&a), "Off mode not reusable");
    TEST_ASSERT(!evo_agc_up_can_reuse(1, 42000, &a, 42000, &b), "Off mode never reuses");
    TEST_PASS();
}

void test_agc_upscale_key(void)
{
    printf("\n[agc_upscale_key]\n");
    test_identical_inputs_reuse();
    test_single_field_changes_invalidate();
    test_dovi_and_net0_never_reuse();
}
