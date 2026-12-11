/*
 * tests/test_av_speed.cpp - rate match by speed (evo_av_speed.h): which frame
 * rate on which refresh gets a playback speed, and that nothing else does.
 */

#include "evo_av_speed.h"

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

const double HZ_119 = 120000.0 / 1001.0;
const double HZ_59 = 60000.0 / 1001.0;

bool near(double a, double b) { return std::fabs(a - b) < 1e-9; }

void test_film_on_120()
{
    TEST_START("av_speed: 24.000 fps on 119.88 Hz plays 0.1% slower");
    const double s = evo_av_speed_for(24.0, HZ_119);
    TEST_ASSERT(near(s, 1000.0 / 1001.0), "24 fps should map to 1000/1001");
    /* and then each frame is exactly five refreshes */
    TEST_ASSERT(std::fabs(HZ_119 / (24.0 * s) - 5.0) < 1e-9, "not 5 refreshes a frame");
    TEST_PASS();
}

void test_exact_rates_untouched()
{
    TEST_START("av_speed: rates that already fit stay at 1.0");
    TEST_ASSERT(evo_av_speed_for(24000.0 / 1001.0, HZ_119) == 1.0, "23.976 on 119.88");
    TEST_ASSERT(evo_av_speed_for(23.976, HZ_119) == 1.0, "23.976 as reported");
    TEST_ASSERT(evo_av_speed_for(29.97, HZ_59) == 1.0, "29.97 on 59.94");
    TEST_ASSERT(evo_av_speed_for(59.94, HZ_119) == 1.0, "59.94 on 119.88");
    TEST_ASSERT(evo_av_speed_for(24.0, 24.0) == 1.0, "24 on 24 Hz");
    TEST_ASSERT(evo_av_speed_for(25.0, 50.0) == 1.0, "25 on 50 Hz");
    TEST_PASS();
}

void test_web_rates()
{
    TEST_START("av_speed: 30 and 60 fps on NTSC refresh");
    TEST_ASSERT(near(evo_av_speed_for(30.0, HZ_59), 1000.0 / 1001.0), "30 on 59.94");
    TEST_ASSERT(near(evo_av_speed_for(60.0, HZ_59), 1000.0 / 1001.0), "60 on 59.94");
    TEST_ASSERT(near(evo_av_speed_for(60.0, HZ_119), 1000.0 / 1001.0), "60 on 119.88");
    TEST_PASS();
}

void test_too_far_or_odd()
{
    TEST_START("av_speed: no change when the gap is big or the rate odd");
    TEST_ASSERT(evo_av_speed_for(25.0, HZ_59) == 1.0, "25 on 59.94 needs 4 %, not allowed");
    TEST_ASSERT(evo_av_speed_for(24.0, HZ_59) == 1.0, "24 on 59.94 is 3:2, not a speed case");
    TEST_ASSERT(evo_av_speed_for(23.5, HZ_119) == 1.0, "odd rate must be left alone");
    TEST_ASSERT(evo_av_speed_for(0.0, HZ_119) == 1.0, "unknown fps");
    TEST_ASSERT(evo_av_speed_for(24.0, 0.0) == 1.0, "unknown refresh");
    /* 23.98 as some containers round it is 23.976, not a 0.02 % speed */
    TEST_ASSERT(evo_av_speed_for(23.98, HZ_119) == 1.0, "rounded 23.976 must snap");
    TEST_PASS();
}

} // namespace

extern "C" void run_av_speed_tests(void)
{
    printf("\n[av_speed]\n");
    test_film_on_120();
    test_exact_rates_untouched();
    test_web_rates();
    test_too_far_or_odd();
}

__attribute__((constructor)) static void auto_run_av_speed_tests(void)
{
    run_av_speed_tests();
}
