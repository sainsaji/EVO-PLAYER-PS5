/*
 * tests/test_deint.cpp - evo_deint (#188) on a synthetic woven frame: a moving
 * vertical edge must lose its comb, while still detail (a one-line horizontal
 * line, a vertical gradient) keeps every line as it was.
 */

#include "evo_deint.h"

#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <vector>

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

constexpr int W = 96, H = 48, S = 104;   /* stride wider than the picture */

/* Left of the edge is dark, right is bright. The top field (even rows) has the
 * edge at x = 20, the bottom field (odd rows) 1/50 s later at x = 30. */
std::vector<uint8_t> woven_edge()
{
    std::vector<uint8_t> p(S * H, 0xEE);   /* padding the deinterlacer must not touch */
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            p[y * S + x] = x < ((y & 1) ? 30 : 20) ? 40 : 200;
    return p;
}

/* Sum over a row segment of how far each odd row is from its neighbours' mean:
 * large where it combs. */
int comb(const std::vector<uint8_t> &p, int x0, int x1)
{
    int sum = 0;
    for (int y = 1; y + 1 < H; y += 2)
        for (int x = x0; x < x1; ++x)
            sum += std::abs(p[y * S + x] - (p[(y - 1) * S + x] + p[(y + 1) * S + x]) / 2);
    return sum;
}

void test_moving_edge()
{
    TEST_START("deint: a moving edge loses its comb");
    auto p = woven_edge();
    const int before = comb(p, 20, 30);
    const uint32_t n = evo_deint_plane(p.data(), S, W, H, 1);
    const int after = comb(p, 20, 30);
    TEST_ASSERT(before > 0 && n > 0, "the comb was found");
    TEST_ASSERT(after == 0, "no comb left between the two edge positions");
    for (int y = 0; y < H; y += 2)
        for (int x = 0; x < W; ++x)
            TEST_ASSERT(p[y * S + x] == (x < 20 ? 40 : 200), "the top field is never written");
    for (int y = 0; y < H; ++y)
        for (int x = W; x < S; ++x)
            TEST_ASSERT(p[y * S + x] == 0xEE, "no write past the width");
    TEST_PASS();
}

void test_still_detail()
{
    TEST_START("deint: still detail keeps every line");
    std::vector<uint8_t> p(S * H, 0);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            p[y * S + x] = x < 48 ? static_cast<uint8_t>(40 + y * 3)   /* vertical gradient */
                                  : 100;
    for (int x = 56; x < 90; ++x) p[21 * S + x] = 230;                 /* a one-line line */
    const auto orig = p;
    const uint32_t n = evo_deint_plane(p.data(), S, W, H, 1);
    TEST_ASSERT(n == 0, "nothing rebuilt");
    TEST_ASSERT(p == orig, "frame unchanged");
    TEST_PASS();
}

void test_nv12_chroma()
{
    TEST_START("deint: NV12 chroma keeps U and V apart");
    /* U = 60 / V = 180 left of the edge, U = 180 / V = 60 right of it; the
     * edge moves between fields. Every rebuilt sample must stay a U or V value
     * of its own component. */
    const int cw = W, ch = H / 2;
    std::vector<uint8_t> p(S * ch, 0);
    for (int y = 0; y < ch; ++y)
        for (int x = 0; x < cw; x += 2) {
            const bool left = x < ((y & 1) ? 40 : 20);
            p[y * S + x] = left ? 60 : 180;
            p[y * S + x + 1] = left ? 180 : 60;
        }
    evo_deint_plane(p.data(), S, cw, ch, 2);
    for (int y = 1; y < ch; y += 2)
        for (int x = 0; x < cw; x += 2) {
            const int u = p[y * S + x], v = p[y * S + x + 1];
            TEST_ASSERT(u + v == 240, "U and V of one pixel stay paired");
        }
    TEST_PASS();
}

void test_bad_args()
{
    TEST_START("deint: refuses bad arguments");
    uint8_t px[4] = {1, 2, 3, 4};
    TEST_ASSERT(evo_deint_plane(nullptr, 4, 4, 4, 1) == 0, "null");
    TEST_ASSERT(evo_deint_plane(px, 2, 2, 2, 1) == 0, "too few rows");
    TEST_ASSERT(evo_deint_plane(px, 4, 4, 1, 3) == 0, "bad step");
    TEST_PASS();
}

} // namespace

extern "C" void run_deint_tests(void)
{
    printf("\n[deint]\n");
    test_moving_edge();
    test_still_detail();
    test_nv12_chroma();
    test_bad_args();
}

__attribute__((constructor)) static void auto_run_deint_tests(void)
{
    run_deint_tests();
}
