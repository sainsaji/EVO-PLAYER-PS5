/*
 * tests/test_audio_dither.c - float PCM to S16 with TPDF dither.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "evo_audio_dither.h"

extern int g_tests_run, g_tests_passed, g_tests_failed;

static void check(const char *name, int ok)
{
    g_tests_run++;
    if (ok)
        g_tests_passed++;
    else
        g_tests_failed++;
    printf("  RUN  %-50s%s\n", name, ok ? "PASS" : "FAIL");
}

#define FRAMES 48000
static float   s_in[FRAMES * 2];
static int16_t s_out[FRAMES * 2];

/* Level of `hz` in the left channel, in LSB. */
static double tone(double hz)
{
    double re = 0, im = 0;
    for (int i = 0; i < FRAMES; i++) {
        const double w = 2.0 * 3.14159265358979 * hz * i / 48000.0;
        re += s_out[i * 2] * cos(w);
        im += s_out[i * 2] * sin(w);
    }
    return 2.0 * sqrt(re * re + im * im) / FRAMES;
}

void test_audio_dither(void)
{
    evo_audio_dither d;

    /* A tone below half a step is lost by rounding. Left tone, right empty. */
    memset(&d, 0, sizeof(d));
    for (int i = 0; i < FRAMES; i++) {
        s_in[i * 2] = (float)(0.4 / 32768.0 * sin(2.0 * 3.14159265358979 * 1000.0 * i / 48000.0));
        s_in[i * 2 + 1] = 0.0f;
    }
    evo_audio_dither_s16(&d, s_in, s_out, FRAMES, 2);
    check("dither: a tone below half a step survives", fabs(tone(1000.0) - 0.4) < 0.03);
    check("dither: no third harmonic", tone(3000.0) < 0.02);
    int quiet = 1;
    for (int i = 0; i < FRAMES; i++)
        quiet &= s_out[i * 2 + 1] == 0;
    check("dither: an empty channel stays silent", quiet);

    /* The noise does not build up: same level after ten minutes. */
    memset(&d, 0, sizeof(d));
    for (int i = 0; i < FRAMES * 2; i++)
        s_in[i] = 1e-9f;
    double first = 0, last = 0;
    for (int s = 0; s < 600; s++) {
        evo_audio_dither_s16(&d, s_in, s_out, FRAMES, 2);
        last = 0;
        for (int i = 0; i < FRAMES * 2; i++)
            last += (double)s_out[i] * s_out[i];
        last = sqrt(last / (FRAMES * 2));
        if (s == 0)
            first = last;
    }
    check("dither: the noise floor is under one step", first > 0.3 && first < 1.0);
    check("dither: the noise does not grow", fabs(last - first) < 0.05);

    const float edge[4] = { 1.5f, -1.5f, 1.0f, -1.0f };
    int16_t e[4];
    memset(&d, 0, sizeof(d));
    evo_audio_dither_s16(&d, edge, e, 1, 4);
    check("dither: loud samples clamp", e[0] == 32767 && e[1] == -32768 && e[2] >= 32766 && e[3] <= -32767);
}
