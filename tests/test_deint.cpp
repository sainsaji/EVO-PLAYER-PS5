/*
 * tests/test_deint.cpp - evo_deint (#188): field-rate deinterlacing of woven
 * pictures, and the pass-through of film carried in an interlaced stream.
 */
#include "evo_deint.h"

#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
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

constexpr int W = 128, H = 64, S = 136;   /* stride wider than the picture */

struct Picture {
    std::vector<uint8_t> mem = std::vector<uint8_t>(S * H * 3 / 2, 0xEE);
    pp_frame f{};
    Picture(int64_t pts, int interlaced) {
        f.format = PP_FRAME_NV12;
        f.width = W;
        f.height = H;
        f.pts_us = pts;
        f.interlaced = interlaced;
        f.planes[0] = mem.data();
        f.planes[1] = mem.data() + S * H;
        f.strides[0] = f.strides[1] = S;
    }
    /* Draw a vertical edge at `x`, on one field (0 or 1) or both (-1). */
    void edge(int x, int field) {
        for (int y = 0; y < H; ++y)
            if (field < 0 || (y & 1) == field)
                for (int i = 0; i < W; ++i)
                    mem[y * S + i] = i < x ? 40 : 200;
        for (int y = 0; y < H / 2; ++y)
            for (int i = 0; i < W; i += 2) {
                mem[S * H + y * S + i] = 90;        /* U */
                mem[S * H + y * S + i + 1] = 170;   /* V */
            }
    }
};

/* 1 when every row of the output has its edge at `x`, give or take one. */
bool clean_edge(const pp_frame &f, int x)
{
    for (int y = 0; y < H; ++y) {
        const uint8_t *row = f.planes[0] + y * f.strides[0];
        if (row[x - 2] > 60 || row[x + 1] < 180)
            return false;
    }
    return true;
}

void test_motion()
{
    TEST_START("deint: a moving edge becomes one clean picture per field");
    for (int order = 1; order <= 2; ++order) {
        evo_deint *d = evo_deint_create();
        const int first = order == 1 ? 0 : 1;
        int made = 0;
        bool good = true;
        pp_frame out{};
        for (int n = 0; n <= 6; ++n) {
            if (n < 6) {
                Picture p(n * 40000, order);
                p.edge(20 + 8 * n, first);
                p.edge(24 + 8 * n, !first);
                good &= evo_deint_push(d, &p.f) == 0;
            }
            while (evo_deint_pull(d, &out, n == 6)) {
                /* The very last field has no later picture to check against. */
                good &= out.pts_us == made * 20000 && !out.interlaced;
                if (made > 0 && made < 11)
                    good &= clean_edge(out, 20 + 4 * made);
                good &= out.planes[1][0] == 90 && out.planes[1][1] == 170;
                ++made;
            }
        }
        evo_deint_destroy(d);
        TEST_ASSERT(made == 12, "two pictures per frame, tail included");
        TEST_ASSERT(good, "edge, timestamps and chroma");
    }
    TEST_PASS();
}

void test_film()
{
    TEST_START("deint: film in an interlaced stream passes once, unchanged");
    evo_deint *d = evo_deint_create();
    int made = 0;
    bool same = true;
    pp_frame out{};
    std::vector<Picture> in;
    for (int n = 0; n < 5; ++n) {
        in.emplace_back(n * 40000, n == 2 ? 0 : 1);
        in.back().f.planes[0] = in.back().mem.data();
        in.back().edge(20 + 8 * n, -1);
        for (int i = 0; i < W; ++i)
            in.back().mem[30 * S + i] = 255;      /* a one-line detail */
    }
    for (int n = 0; n <= 5; ++n) {
        if (n < 5) {
            in[n].f.planes[0] = in[n].mem.data();
            in[n].f.planes[1] = in[n].mem.data() + S * H;
            evo_deint_push(d, &in[n].f);
        }
        while (made < 5 && evo_deint_pull(d, &out, n == 5)) {
            for (int y = 0; y < H; ++y)
                same &= !std::memcmp(out.planes[0] + y * out.strides[0], &in[made].mem[y * S], W);
            same &= out.pts_us == made * 40000;
            ++made;
        }
    }
    same &= !evo_deint_pull(d, &out, 1);
    evo_deint_destroy(d);
    TEST_ASSERT(made == 5 && same, "count, pixels and timestamps");
    TEST_PASS();
}

void test_still_detail()
{
    TEST_START("deint: still areas keep every line beside motion");
    std::vector<uint8_t> a(S * H, 50), out(S * H, 0);
    for (int i = 0; i < W; ++i)
        a[31 * S + i] = 220;
    evo_deint_plane(out.data(), S, a.data(), a.data(), a.data(), S, W, H, 0, 0, 0, 0);
    bool same = true;
    for (int y = 0; y < H; ++y)
        same &= !std::memcmp(&out[y * S], &a[y * S], W);
    TEST_ASSERT(same && out[W] == 0, "pixels, padding untouched");
    TEST_PASS();
}

void test_limits()
{
    TEST_START("deint: seek, size change and refused formats");
    evo_deint *d = evo_deint_create();
    pp_frame out{};
    Picture p(0, 1);
    p.edge(20, 0);
    p.edge(60, 1);
    TEST_ASSERT(!evo_deint_active(d) && !evo_deint_pull(d, &out, 1), "starts empty");
    TEST_ASSERT(!evo_deint_push(d, &p.f) && evo_deint_active(d), "active");
    TEST_ASSERT(!evo_deint_pull(d, &out, 0), "waits for the next picture");
    evo_deint_reset(d);
    TEST_ASSERT(!evo_deint_active(d) && !evo_deint_pull(d, &out, 1), "seek forgets");
    TEST_ASSERT(!evo_deint_push(d, &p.f), "again");
    p.f.width = W / 2;
    TEST_ASSERT(!evo_deint_push(d, &p.f) && !evo_deint_pull(d, &out, 0), "new size starts over");
    TEST_ASSERT(evo_deint_pull(d, &out, 1) && out.width == W / 2, "and plays");
    p.f.format = PP_FRAME_RGBA;
    TEST_ASSERT(evo_deint_push(d, &p.f) == -1, "RGB refused");
    evo_deint_destroy(d);
    evo_deint_destroy(nullptr);
    TEST_ASSERT(evo_deint_push(nullptr, &p.f) == -1 && !evo_deint_pull(nullptr, &out, 0), "null");
    TEST_PASS();
}

} // namespace

extern "C" void run_deint_tests(void)
{
    printf("\n[deint]\n");
    test_motion();
    test_film();
    test_still_detail();
    test_limits();
}
__attribute__((constructor)) static void auto_run_deint_tests(void)
{
    run_deint_tests();
}
