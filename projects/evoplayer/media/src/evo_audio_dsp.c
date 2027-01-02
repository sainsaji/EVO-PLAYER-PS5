/*
 * evo_audio_dsp - see evo_audio_dsp.h (#402).
 *
 * Only powf, sinf and cosf from libm: the app module resolves just the libc
 * functions EVO already imports, so no expf / tanhf / log10f here.
 */
#include "evo_audio_dsp.h"

#include <math.h>
#include <string.h>

#define MAX_CH 8
#define PI_F 3.14159265f

typedef struct { float b0, b1, b2, a1, a2; } biquad_t;
typedef struct { float z1, z2; } bq_state_t;

/* UI side: the wanted values and a generation the audio side compares. */
static evo_audio_dsp_params_t g_want;
static volatile unsigned g_want_gen;

/* Audio side. */
static unsigned g_have_gen = ~0u;
static int g_have_rate;
static int g_active;
static evo_audio_dsp_params_t g_p;
static biquad_t g_eq[3];               /* bass shelf, mid bell, treble shelf */
static int g_eq_on[3];
static biquad_t g_speech;              /* stereo dialogue: a band-pass on mid */
static bq_state_t g_eq_st[3][MAX_CH];
static bq_state_t g_sp_st;
static float g_env;                    /* compressor envelope, linear peak */
static float g_att, g_rel, g_thr, g_slope, g_makeup;
static float g_dlg_gain;

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static float db_to_gain(float db) { return powf(10.0f, db / 20.0f); }

/* RBJ audio EQ cookbook. */
static biquad_t shelf(int high, float f, float db, int rate)
{
    const float A = powf(10.0f, db / 40.0f);
    const float w = 2.0f * PI_F * f / (float)rate;
    const float cw = cosf(w), sw = sinf(w);
    const float alpha = sw / 2.0f * 1.41421356f;          /* S = 1 */
    const float sa = 2.0f * powf(A, 0.5f) * alpha;
    float b0, b1, b2, a0, a1, a2;
    if (!high) {
        b0 = A * ((A + 1) - (A - 1) * cw + sa);
        b1 = 2 * A * ((A - 1) - (A + 1) * cw);
        b2 = A * ((A + 1) - (A - 1) * cw - sa);
        a0 = (A + 1) + (A - 1) * cw + sa;
        a1 = -2 * ((A - 1) + (A + 1) * cw);
        a2 = (A + 1) + (A - 1) * cw - sa;
    } else {
        b0 = A * ((A + 1) + (A - 1) * cw + sa);
        b1 = -2 * A * ((A - 1) + (A + 1) * cw);
        b2 = A * ((A + 1) + (A - 1) * cw - sa);
        a0 = (A + 1) - (A - 1) * cw + sa;
        a1 = 2 * ((A - 1) - (A + 1) * cw);
        a2 = (A + 1) - (A - 1) * cw - sa;
    }
    biquad_t q = {b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0};
    return q;
}

static biquad_t bell(float f, float q, float db, int rate)
{
    const float A = powf(10.0f, db / 40.0f);
    const float w = 2.0f * PI_F * f / (float)rate;
    const float alpha = sinf(w) / (2.0f * q), cw = cosf(w);
    const float a0 = 1 + alpha / A;
    biquad_t r = {(1 + alpha * A) / a0, (-2 * cw) / a0, (1 - alpha * A) / a0, (-2 * cw) / a0, (1 - alpha / A) / a0};
    return r;
}

static biquad_t bandpass(float f, float q, int rate)
{
    const float w = 2.0f * PI_F * f / (float)rate;
    const float alpha = sinf(w) / (2.0f * q), cw = cosf(w);
    const float a0 = 1 + alpha;
    biquad_t r = {alpha / a0, 0.0f, -alpha / a0, (-2 * cw) / a0, (1 - alpha) / a0};
    return r;
}

static float run(const biquad_t *q, bq_state_t *s, float x)
{
    /* transposed direct form II */
    const float y = q->b0 * x + s->z1;
    s->z1 = q->b1 * x - q->a1 * y + s->z2;
    s->z2 = q->b2 * x - q->a2 * y;
    return y;
}

static int neutral(const evo_audio_dsp_params_t *p)
{
    return p->night <= 0 && p->dialogue_db <= 0.05f && fabsf(p->bass_db) < 0.05f && fabsf(p->mid_db) < 0.05f &&
           fabsf(p->treble_db) < 0.05f;
}

void evo_audio_dsp_set(const evo_audio_dsp_params_t *p)
{
    evo_audio_dsp_params_t v;
    memset(&v, 0, sizeof v);
    if (p) {
        v.night = p->night < 0 ? 0 : p->night > 100 ? 100 : p->night;
        v.dialogue_db = clampf(p->dialogue_db, 0.0f, 12.0f);
        v.bass_db = clampf(p->bass_db, -12.0f, 12.0f);
        v.mid_db = clampf(p->mid_db, -12.0f, 12.0f);
        v.treble_db = clampf(p->treble_db, -12.0f, 12.0f);
    }
    g_want = v;
    __atomic_add_fetch(&g_want_gen, 1u, __ATOMIC_RELEASE);
}

void evo_audio_dsp_get(evo_audio_dsp_params_t *out)
{
    if (out) *out = g_want;
}

int evo_audio_dsp_active(void)
{
    return !neutral(&g_want);
}

void evo_audio_dsp_reset(void)
{
    memset(g_eq_st, 0, sizeof g_eq_st);
    memset(&g_sp_st, 0, sizeof g_sp_st);
    g_env = 0.0f;
}

static void configure(int rate)
{
    g_active = !neutral(&g_p);
    if (!g_active) return;
    g_eq[0] = shelf(0, 120.0f, g_p.bass_db, rate);
    g_eq[1] = bell(1000.0f, 1.0f, g_p.mid_db, rate);
    g_eq[2] = shelf(1, 8000.0f, g_p.treble_db, rate);
    g_eq_on[0] = fabsf(g_p.bass_db) >= 0.05f;
    g_eq_on[1] = fabsf(g_p.mid_db) >= 0.05f;
    g_eq_on[2] = fabsf(g_p.treble_db) >= 0.05f;
    g_speech = bandpass(1500.0f, 0.7f, rate);
    g_dlg_gain = db_to_gain(g_p.dialogue_db);
    /* Night mode: a peak compressor. Strength s maps to threshold -10..-30 dBFS
     * and ratio 1.5..6, with half the reduction made up again. Attack 5 ms,
     * release 250 ms, as one-pole coefficients (e^-1/(t*fs) = powf(e, ...)). */
    const float s = (float)g_p.night / 100.0f;
    const float thr_db = -10.0f - 20.0f * s;
    const float ratio = 1.5f + 4.5f * s;
    g_thr = db_to_gain(thr_db);
    g_slope = 1.0f / ratio - 1.0f;                       /* gain = (env/thr)^slope above thr */
    g_makeup = g_p.night > 0 ? db_to_gain(-thr_db * (1.0f - 1.0f / ratio) * 0.5f) : 1.0f;
    g_att = powf(2.7182818f, -1.0f / (0.005f * (float)rate));
    g_rel = powf(2.7182818f, -1.0f / (0.250f * (float)rate));
}

/* Keeps peaks under full scale without a hard edge: linear below 0.8, then
 * a smooth knee towards 1.0. */
static float soft_limit(float x)
{
    const float a = fabsf(x);
    if (a <= 0.8f) return x;
    const float over = a - 0.8f;
    const float y = 0.8f + 0.2f * over / (over + 0.2f);
    return x < 0 ? -y : y;
}

void evo_audio_dsp_process(int16_t *buf, int frames, int channels, int rate)
{
    const unsigned gen = __atomic_load_n(&g_want_gen, __ATOMIC_ACQUIRE);
    if (gen != g_have_gen || rate != g_have_rate) {
        g_have_gen = gen;
        g_have_rate = rate;
        g_p = g_want;
        configure(rate > 0 ? rate : 48000);
    }
    if (!g_active || !buf || frames <= 0 || channels <= 0) return;
    if (channels > MAX_CH) channels = MAX_CH;
    const int centre = channels >= 6 ? 2 : -1;
    float x[MAX_CH];
    for (int f = 0; f < frames; ++f) {
        int16_t *fr = buf + (size_t)f * (size_t)channels;
        for (int c = 0; c < channels; ++c) x[c] = (float)fr[c] / 32768.0f;

        /* dialogue */
        if (g_p.dialogue_db > 0.05f) {
            if (centre >= 0) {
                x[centre] *= g_dlg_gain;
            } else if (channels >= 2) {
                const float mid = 0.5f * (x[0] + x[1]);
                const float add = (g_dlg_gain - 1.0f) * run(&g_speech, &g_sp_st, mid);
                x[0] += add;
                x[1] += add;
            }
        }
        /* EQ */
        for (int b = 0; b < 3; ++b) {
            if (!g_eq_on[b]) continue;
            for (int c = 0; c < channels; ++c) x[c] = run(&g_eq[b], &g_eq_st[b][c], x[c]);
        }
        /* night mode: one envelope for all channels, so the image does not move */
        if (g_p.night > 0) {
            float peak = 0.0f;
            for (int c = 0; c < channels; ++c) {
                const float a = fabsf(x[c]);
                if (a > peak) peak = a;
            }
            const float k = peak > g_env ? g_att : g_rel;
            g_env = k * g_env + (1.0f - k) * peak;
            float gain = g_makeup;
            if (g_env > g_thr) gain *= powf(g_env / g_thr, g_slope);
            for (int c = 0; c < channels; ++c) x[c] *= gain;
        }
        for (int c = 0; c < channels; ++c) {
            float v = soft_limit(x[c]) * 32768.0f;
            v = v > 32767.0f ? 32767.0f : v < -32768.0f ? -32768.0f : v;
            fr[c] = (int16_t)(v < 0 ? v - 0.5f : v + 0.5f);
        }
    }
}
