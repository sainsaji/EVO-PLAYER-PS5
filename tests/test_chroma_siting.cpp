/*
 * tests/test_chroma_siting.cpp - the chroma siting the YUV->RGB pass uses
 * (evo_chroma_siting.h): every AVChromaLocation maps to the right offset, an
 * untagged stream is left-sited unless its codec was always centre-sited, and
 * the UV shift moves the chroma lookup onto the real sample. The last test
 * replays the lookup a shader does: bilinear chroma at the shifted coordinate
 * must give back each chroma sample exactly at its own luma position.
 */

#include "evo_chroma_siting.h"

#include <cmath>
#include <cstdio>

extern "C" {
    extern int g_tests_run;
    extern int g_tests_passed;
    extern int g_tests_failed;
}

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

namespace {

bool near(float a, float b) { return std::fabs(a - b) < 1e-6f; }

void test_every_location()
{
    TEST_START("chroma_siting: AVChromaLocation -> offsets");
    struct { int loc; float h, v; } rows[] = {
        { AVCHROMA_LOC_LEFT,       -0.5f,  0.0f },
        { AVCHROMA_LOC_CENTER,      0.0f,  0.0f },
        { AVCHROMA_LOC_TOPLEFT,    -0.5f, -0.5f },
        { AVCHROMA_LOC_TOP,         0.0f, -0.5f },
        { AVCHROMA_LOC_BOTTOMLEFT, -0.5f,  0.5f },
        { AVCHROMA_LOC_BOTTOM,      0.0f,  0.5f },
    };
    for (const auto& r : rows) {
        float h = 9.0f, v = 9.0f;
        evo_chroma_siting_offsets(r.loc, 0, &h, &v);
        TEST_ASSERT(near(h, r.h) && near(v, r.v), "wrong offset");
        /* A tagged stream ignores the codec default. */
        evo_chroma_siting_offsets(r.loc, 1, &h, &v);
        TEST_ASSERT(near(h, r.h) && near(v, r.v), "tag overridden by default");
    }
    TEST_PASS();
}

void test_untagged_default()
{
    TEST_START("chroma_siting: untagged is left, or centre for MPEG-1/JPEG");
    float h = 9.0f, v = 9.0f;
    evo_chroma_siting_offsets(AVCHROMA_LOC_UNSPECIFIED, 0, &h, &v);
    TEST_ASSERT(near(h, -0.5f) && near(v, 0.0f), "untagged should be left");
    evo_chroma_siting_offsets(AVCHROMA_LOC_UNSPECIFIED, 1, &h, &v);
    TEST_ASSERT(near(h, 0.0f) && near(v, 0.0f), "centre default not honoured");
    TEST_PASS();
}

void test_centre_is_old_lookup()
{
    TEST_START("chroma_siting: centre siting shifts nothing");
    float s[2] = { 9.0f, 9.0f };
    evo_chroma_uv_shift(0.0f, 0.0f, 3840, 2160, s);
    TEST_ASSERT(s[0] == 0.0f && s[1] == 0.0f, "centre must be the pre-siting lookup");
    evo_chroma_uv_shift(-0.5f, 0.0f, 0, 0, s);
    TEST_ASSERT(s[0] == 0.0f && s[1] == 0.0f, "no size must not divide by zero");
    TEST_PASS();
}

/* Bilinear sample of a 1-D "chroma plane" at normalized coordinate t, the way
 * a texture unit does with clamp-to-edge: texel j's centre is (j+0.5)/n. */
float bilinear(const float* c, int n, float t)
{
    float x = t * (float)n - 0.5f;
    int j0 = (int)std::floor(x);
    float f = x - (float)j0;
    int a = j0 < 0 ? 0 : (j0 >= n ? n - 1 : j0);
    int b = j0 + 1 < 0 ? 0 : (j0 + 1 >= n ? n - 1 : j0 + 1);
    return c[a] * (1.0f - f) + c[b] * f;
}

void test_shift_lands_on_the_sample()
{
    TEST_START("chroma_siting: shifted lookup hits each real sample");
    /* Luma width 16 -> chroma width 8, distinct values. */
    const int W = 16, n = W / 2;
    float c[n];
    for (int j = 0; j < n; j++) c[j] = (float)(j * j + 1);
    const float sitings[] = { -0.5f, 0.0f, 0.5f };   /* left, centre, (bottom-style) */
    for (float h : sitings) {
        float s[2];
        evo_chroma_uv_shift(h, h, W, W, s);
        /* Chroma sample j sits at luma position 2j+1+h (pixel-edge units). */
        for (int j = 1; j < n - 1; j++) {
            float x = 2.0f * (float)j + 1.0f + h;
            float t = x / (float)W + s[0];
            TEST_ASSERT(std::fabs(bilinear(c, n, t) - c[j]) < 1e-4f, "lookup misses sample (h)");
            float tv = x / (float)W + s[1];
            TEST_ASSERT(std::fabs(bilinear(c, n, tv) - c[j]) < 1e-4f, "lookup misses sample (v)");
        }
    }
    /* Left siting is a quarter of a chroma texel. */
    float s[2];
    evo_chroma_uv_shift(-0.5f, 0.0f, 3840, 2160, s);
    TEST_ASSERT(std::fabs(s[0] * 1920.0f - 0.25f) < 1e-6f && s[1] == 0.0f, "left is not +1/4 texel");
    TEST_PASS();
}

} // namespace

extern "C" void run_chroma_siting_tests(void)
{
    printf("\n[chroma_siting]\n");
    test_every_location();
    test_untagged_default();
    test_centre_is_old_lookup();
    test_shift_lands_on_the_sample();
}

__attribute__((constructor)) static void auto_run_chroma_siting_tests(void)
{
    run_chroma_siting_tests();
}
