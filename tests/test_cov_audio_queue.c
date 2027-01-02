/*
 * tests/test_cov_audio_queue.c — unit and pthread stress tests for the PCM
 * block queue atomics, drop counter, reset helper, and seek park/hold protocol
 * in projects/evoplayer/media/include/evo_audio_queue.h.
 *
 * Pure host test: no FFmpeg headers and no SCE calls.
 */
#include "evo_audio_queue.h"
#include "evo_pcm_block.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;

#define TEST_START(name) do { \
    g_tests_run++; \
    printf("  RUN  %-50s", name); \
    fflush(stdout); \
} while (0)

#define TEST_PASS() do { \
    g_tests_passed++; \
    printf(" [ PASS ]\n"); \
} while (0)

#define TEST_FAIL(reason) do { \
    g_tests_failed++; \
    printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); \
} while (0)

#define TEST_ASSERT(cond, reason) do { \
    if (!(cond)) { \
        TEST_FAIL(reason); \
        return; \
    } \
} while (0)

static void test_aq_basic_fifo_and_drops(void)
{
    TEST_START("AudioQueue: FIFO, wraparound, drops, reset");

    enum { CAP = 4 };
    uint32_t ring[CAP];
    memset(ring, 0, sizeof(ring));
    evo_audio_queue_state q = { 0, 0, 0, 0, 0u };

    TEST_ASSERT(evo_audio_queue_state_count(&q) == 0, "initial count != 0");
    TEST_ASSERT(evo_audio_queue_state_drops(&q) == 0u, "initial drops != 0");

    for (uint32_t i = 1; i <= CAP; ++i) {
        int w = evo_audio_queue_state_write_index(&q);
        ring[w] = i * 10u;
        int c = evo_audio_queue_state_commit_push(&q, CAP);
        TEST_ASSERT(c == (int)i, "push returned unexpected count");
    }
    TEST_ASSERT(evo_audio_queue_state_count(&q) == CAP, "count != CAP");

    evo_audio_queue_state_note_drop(&q);
    TEST_ASSERT(evo_audio_queue_state_drops(&q) == 1u, "drop counter did not increment");

    for (uint32_t i = 1; i <= CAP; ++i) {
        int r = evo_audio_queue_state_read_index(&q);
        TEST_ASSERT(ring[r] == i * 10u, "FIFO order mismatch");
        int c = evo_audio_queue_state_commit_pop(&q, CAP);
        TEST_ASSERT(c == CAP - (int)i, "pop returned unexpected count");
    }

    /* Exercise wraparound across 20 blocks on a 4-slot ring. */
    for (uint32_t i = 1; i <= 20; ++i) {
        int w = evo_audio_queue_state_write_index(&q);
        ring[w] = 1000u + i;
        TEST_ASSERT(evo_audio_queue_state_commit_push(&q, CAP) == 1, "wrap push count");

        int r = evo_audio_queue_state_read_index(&q);
        TEST_ASSERT(ring[r] == 1000u + i, "wrap payload mismatch");
        TEST_ASSERT(evo_audio_queue_state_commit_pop(&q, CAP) == 0, "wrap pop count");
    }

    /* Reset zeroes indices, count, and accum_pos, but keeps drops intact. */
    evo_audio_queue_state_set_accum_pos(&q, 123);
    TEST_ASSERT(evo_audio_queue_state_commit_push(&q, CAP) == 1, "pre-reset push");
    evo_audio_queue_state_reset(&q);
    TEST_ASSERT(evo_audio_queue_state_count(&q) == 0, "reset count");
    TEST_ASSERT(evo_audio_queue_state_read_index(&q) == 0, "reset read");
    TEST_ASSERT(evo_audio_queue_state_write_index(&q) == 0, "reset write");
    TEST_ASSERT(evo_audio_queue_state_accum_pos(&q) == 0, "reset accum_pos");
    TEST_ASSERT(evo_audio_queue_state_drops(&q) == 1u, "reset cleared drops");

    evo_audio_queue_state_reset_drops(&q);
    TEST_ASSERT(evo_audio_queue_state_drops(&q) == 0u, "reset_drops failed");

    TEST_PASS();
}

typedef struct aq_timeout_ctx {
    volatile int hold;
    volatile int parked;
    volatile int entered;
    volatile int finished;
} aq_timeout_ctx;

static void *aq_wedged_worker(void *arg)
{
    aq_timeout_ctx *c = (aq_timeout_ctx *)arg;
    if (evo_audio_park_try_enter(&c->hold, &c->parked)) {
        __atomic_store_n(&c->entered, 1, __ATOMIC_RELEASE);
        /* Simulate a blocking sceAudioOutOutput or decoder call ignoring hold. */
        usleep(120 * 1000);
        __atomic_store_n(&c->finished, 1, __ATOMIC_RELEASE);
        evo_audio_park_set_parked(&c->parked, 1);
    }
    return NULL;
}

static void test_aq_park_timeout_skips_reset(void)
{
    TEST_START("AudioQueue: park timeout skips reset, clears hold");

    evo_audio_queue_state q = { 0, 0, 0, 0, 0u };
    (void)evo_audio_queue_state_commit_push(&q, 4);
    TEST_ASSERT(evo_audio_queue_state_count(&q) == 1, "seed push failed");

    aq_timeout_ctx ctx = { 0, 1, 0, 0 };

    /* Hold already set -> try_enter refuses and stays parked. */
    evo_audio_park_hold_set(&ctx.hold, 1);
    TEST_ASSERT(evo_audio_park_try_enter(&ctx.hold, &ctx.parked) == 0, "entered under hold");
    TEST_ASSERT(evo_audio_park_is_parked(&ctx.parked) == 1, "did not stay parked");
    evo_audio_park_hold_set(&ctx.hold, 0);

    pthread_t th;
    TEST_ASSERT(pthread_create(&th, NULL, aq_wedged_worker, &ctx) == 0, "pthread_create failed");

    int spin = 0;
    while (!__atomic_load_n(&ctx.entered, __ATOMIC_ACQUIRE) && spin < 500) {
        usleep(1000);
        spin++;
    }
    TEST_ASSERT(__atomic_load_n(&ctx.entered, __ATOMIC_ACQUIRE) == 1, "worker never entered");

    evo_audio_park_hold_set(&ctx.hold, 1);
    int waited_ms = 0;
    int parked = 0;
    while (waited_ms < 15) {
        if (evo_audio_park_is_parked(&ctx.parked)) {
            parked = 1;
            break;
        }
        usleep(1000);
        waited_ms++;
    }

    /* On timeout: skip unsafe reset and always clear hold. */
    if (parked) {
        evo_audio_queue_state_reset(&q);
    }
    evo_audio_park_hold_set(&ctx.hold, 0);

    TEST_ASSERT(parked == 0, "expected timeout while worker wedged");
    TEST_ASSERT(evo_audio_queue_state_count(&q) == 1, "queue reset despite timeout");
    TEST_ASSERT(evo_audio_park_hold_get(&ctx.hold) == 0, "hold not cleared on timeout");

    pthread_join(th, NULL);
    TEST_ASSERT(__atomic_load_n(&ctx.finished, __ATOMIC_ACQUIRE) == 1, "worker did not finish");
    TEST_ASSERT(evo_audio_park_is_parked(&ctx.parked) == 1, "worker did not re-park on exit");

    /* Once parked, reset succeeds cleanly. */
    evo_audio_queue_state_reset(&q);
    TEST_ASSERT(evo_audio_queue_state_count(&q) == 0, "post-join reset failed");

    TEST_PASS();
}

enum {
    AQ_TEST_CAP   = 8,
    AQ_TEST_SEEKS = 80
};

enum {
    AQ_ERR_DECODE_ACTIVE   = 1u << 0,
    AQ_ERR_OUTPUT_ACTIVE   = 1u << 1,
    AQ_ERR_PARK_TIMEOUT    = 1u << 2,
    AQ_ERR_RESET_DIRTY     = 1u << 3,
    AQ_ERR_RESAMPLER_RACE  = 1u << 4,
    AQ_ERR_STALE_EPOCH     = 1u << 5,
    AQ_ERR_SEQ_ORDER       = 1u << 6,
    AQ_ERR_COUNT_BOUNDS    = 1u << 7,
    AQ_ERR_ACCUM_DIRTY     = 1u << 8
};

typedef struct aq_stress_ctx {
    evo_audio_queue_state q;
    uint64_t              ring[AQ_TEST_CAP];

    volatile int          running;
    volatile int          hold;
    volatile int          decode_parked;
    volatile int          output_parked;

    volatile int          active_decode;
    volatile int          active_output;
    volatile uint32_t     epoch;
    volatile uint32_t     resampler_gen;

    volatile uint32_t     errors;
    volatile uint32_t     seeks_done;
    volatile uint64_t     pushed;
    volatile uint64_t     popped;
} aq_stress_ctx;

static void *aq_stress_producer(void *arg)
{
    aq_stress_ctx *s = (aq_stress_ctx *)arg;
    uint32_t last_epoch = 0;
    uint32_t seq = 1;
    int expected_accum = 0;

    while (__atomic_load_n(&s->running, __ATOMIC_ACQUIRE)) {
        if (evo_audio_park_hold_get(&s->hold)) {
            evo_audio_park_set_parked(&s->decode_parked, 1);
            usleep(100);
            continue;
        }
        if (!evo_audio_park_try_enter(&s->hold, &s->decode_parked)) {
            usleep(100);
            continue;
        }
        if (!__atomic_load_n(&s->running, __ATOMIC_ACQUIRE)) {
            evo_audio_park_set_parked(&s->decode_parked, 1);
            break;
        }

        (void)__atomic_fetch_add(&s->active_decode, 1, __ATOMIC_SEQ_CST);

        const uint32_t cur_epoch = __atomic_load_n(&s->epoch, __ATOMIC_ACQUIRE);
        const uint32_t gen0 = __atomic_load_n(&s->resampler_gen, __ATOMIC_ACQUIRE);

        if (cur_epoch != last_epoch) {
            if (evo_audio_queue_state_accum_pos(&s->q) != 0)
                (void)__atomic_fetch_or(&s->errors, AQ_ERR_ACCUM_DIRTY, __ATOMIC_RELAXED);
            last_epoch = cur_epoch;
            seq = 1;
            expected_accum = 0;
        } else if (evo_audio_queue_state_accum_pos(&s->q) != expected_accum) {
            (void)__atomic_fetch_or(&s->errors, AQ_ERR_ACCUM_DIRTY, __ATOMIC_RELAXED);
        }

        /* Simulate swr_convert work; seeker must never bump resampler_gen here. */
        usleep(20);
        if (__atomic_load_n(&s->resampler_gen, __ATOMIC_ACQUIRE) != gen0)
            (void)__atomic_fetch_or(&s->errors, AQ_ERR_RESAMPLER_RACE, __ATOMIC_RELAXED);

        expected_accum = (expected_accum + 17) & 63;
        evo_audio_queue_state_set_accum_pos(&s->q, expected_accum);

        int tries = 0;
        while (__atomic_load_n(&s->running, __ATOMIC_ACQUIRE) &&
               !evo_audio_park_hold_get(&s->hold) &&
               evo_audio_queue_state_count(&s->q) >= AQ_TEST_CAP &&
               tries < 10) {
            usleep(50);
            tries++;
        }

        if (__atomic_load_n(&s->running, __ATOMIC_ACQUIRE) &&
            !evo_audio_park_hold_get(&s->hold)) {
            if (evo_audio_queue_state_count(&s->q) >= AQ_TEST_CAP) {
                evo_audio_queue_state_note_drop(&s->q);
                seq++;
            } else {
                const int w = evo_audio_queue_state_write_index(&s->q);
                s->ring[w] = ((uint64_t)cur_epoch << 32) | (uint64_t)seq++;
                (void)evo_audio_queue_state_commit_push(&s->q, AQ_TEST_CAP);
                (void)__atomic_fetch_add(&s->pushed, (uint64_t)1, __ATOMIC_RELAXED);
            }
        }

        (void)__atomic_fetch_sub(&s->active_decode, 1, __ATOMIC_SEQ_CST);
        evo_audio_park_set_parked(&s->decode_parked, 1);
    }

    evo_audio_park_set_parked(&s->decode_parked, 1);
    return NULL;
}

static void *aq_stress_consumer(void *arg)
{
    aq_stress_ctx *s = (aq_stress_ctx *)arg;
    uint32_t last_epoch = 0;
    uint32_t last_seq = 0;

    while (__atomic_load_n(&s->running, __ATOMIC_ACQUIRE)) {
        if (evo_audio_park_hold_get(&s->hold)) {
            evo_audio_park_set_parked(&s->output_parked, 1);
            usleep(100);
            continue;
        }
        if (!evo_audio_park_try_enter(&s->hold, &s->output_parked)) {
            usleep(100);
            continue;
        }
        if (!__atomic_load_n(&s->running, __ATOMIC_ACQUIRE)) {
            evo_audio_park_set_parked(&s->output_parked, 1);
            break;
        }

        (void)__atomic_fetch_add(&s->active_output, 1, __ATOMIC_SEQ_CST);

        const uint32_t cur_epoch = __atomic_load_n(&s->epoch, __ATOMIC_ACQUIRE);
        if (cur_epoch != last_epoch) {
            last_epoch = cur_epoch;
            last_seq = 0;
        }

        if (evo_audio_queue_state_count(&s->q) > 0) {
            const int r = evo_audio_queue_state_read_index(&s->q);
            const uint64_t tag = s->ring[r];
            const uint32_t tag_epoch = (uint32_t)(tag >> 32);
            const uint32_t tag_seq = (uint32_t)(tag & 0xFFFFFFFFu);

            if (tag_epoch != cur_epoch)
                (void)__atomic_fetch_or(&s->errors, AQ_ERR_STALE_EPOCH, __ATOMIC_RELAXED);
            if (tag_seq <= last_seq)
                (void)__atomic_fetch_or(&s->errors, AQ_ERR_SEQ_ORDER, __ATOMIC_RELAXED);
            last_seq = tag_seq;

            /* Simulate sceAudioOutOutput with no mutex held. */
            usleep(50);
            (void)evo_audio_queue_state_commit_pop(&s->q, AQ_TEST_CAP);
            (void)__atomic_fetch_add(&s->popped, (uint64_t)1, __ATOMIC_RELAXED);
        } else {
            usleep(20);
        }

        (void)__atomic_fetch_sub(&s->active_output, 1, __ATOMIC_SEQ_CST);
        evo_audio_park_set_parked(&s->output_parked, 1);
    }

    evo_audio_park_set_parked(&s->output_parked, 1);
    return NULL;
}

static void *aq_stress_observer(void *arg)
{
    aq_stress_ctx *s = (aq_stress_ctx *)arg;
    while (__atomic_load_n(&s->running, __ATOMIC_ACQUIRE)) {
        const int c = evo_audio_queue_state_count(&s->q);
        (void)evo_audio_queue_state_drops(&s->q);
        if (c < 0 || c > AQ_TEST_CAP)
            (void)__atomic_fetch_or(&s->errors, AQ_ERR_COUNT_BOUNDS, __ATOMIC_RELAXED);
        usleep(50);
    }
    return NULL;
}

static void *aq_stress_seeker(void *arg)
{
    aq_stress_ctx *s = (aq_stress_ctx *)arg;

    for (int i = 0; i < AQ_TEST_SEEKS; ++i) {
        /* Alternate immediate back-to-back seeks and brief playback gaps. */
        if (i & 1)
            usleep(500);

        evo_audio_park_hold_set(&s->hold, 1);

        int dec_ok = 0;
        int dec_waited = 0;
        while (dec_waited < 1000) {
            if (evo_audio_park_is_parked(&s->decode_parked)) {
                dec_ok = 1;
                break;
            }
            usleep(1000);
            dec_waited++;
        }
        int out_ok = 0;
        int out_waited = 0;
        while (out_waited < 1000) {
            if (evo_audio_park_is_parked(&s->output_parked)) {
                out_ok = 1;
                break;
            }
            usleep(1000);
            out_waited++;
        }
        if (!dec_ok || !out_ok) {
            (void)__atomic_fetch_or(&s->errors, AQ_ERR_PARK_TIMEOUT, __ATOMIC_RELAXED);
        } else {
            if (__atomic_load_n(&s->active_decode, __ATOMIC_SEQ_CST) != 0)
                (void)__atomic_fetch_or(&s->errors, AQ_ERR_DECODE_ACTIVE, __ATOMIC_RELAXED);
            if (__atomic_load_n(&s->active_output, __ATOMIC_SEQ_CST) != 0)
                (void)__atomic_fetch_or(&s->errors, AQ_ERR_OUTPUT_ACTIVE, __ATOMIC_RELAXED);

            (void)__atomic_fetch_add(&s->resampler_gen, 1u, __ATOMIC_RELEASE);
            (void)__atomic_fetch_add(&s->epoch, 1u, __ATOMIC_RELEASE);
            evo_audio_queue_state_reset(&s->q);

            if (evo_audio_queue_state_count(&s->q) != 0 ||
                evo_audio_queue_state_read_index(&s->q) != 0 ||
                evo_audio_queue_state_write_index(&s->q) != 0 ||
                evo_audio_queue_state_accum_pos(&s->q) != 0) {
                (void)__atomic_fetch_or(&s->errors, AQ_ERR_RESET_DIRTY, __ATOMIC_RELAXED);
            }
            (void)__atomic_fetch_add(&s->seeks_done, 1u, __ATOMIC_RELAXED);
        }

        evo_audio_park_hold_set(&s->hold, 0);
    }

    return NULL;
}

static void test_aq_stress_producer_consumer_seeker(void)
{
    TEST_START("AudioQueue: pthread stress (prod/cons/obs/seek)");

    aq_stress_ctx s;
    memset(&s, 0, sizeof(s));
    s.running = 1;
    s.decode_parked = 1;
    s.output_parked = 1;

    pthread_t prod, cons, obs, seek;
    TEST_ASSERT(pthread_create(&prod, NULL, aq_stress_producer, &s) == 0, "create producer");
    TEST_ASSERT(pthread_create(&cons, NULL, aq_stress_consumer, &s) == 0, "create consumer");
    TEST_ASSERT(pthread_create(&obs,  NULL, aq_stress_observer, &s) == 0, "create observer");
    TEST_ASSERT(pthread_create(&seek, NULL, aq_stress_seeker,   &s) == 0, "create seeker");

    pthread_join(seek, NULL);
    __atomic_store_n(&s.running, 0, __ATOMIC_RELEASE);
    pthread_join(prod, NULL);
    pthread_join(cons, NULL);
    pthread_join(obs,  NULL);

    const uint32_t errs = __atomic_load_n(&s.errors, __ATOMIC_ACQUIRE);
    if (errs != 0u) {
        char msg[64];
        snprintf(msg, sizeof(msg), "stress error flags=0x%x", errs);
        TEST_FAIL(msg);
        return;
    }

    const int final_count = evo_audio_queue_state_count(&s.q);
    TEST_ASSERT(final_count >= 0 && final_count <= AQ_TEST_CAP, "final count out of bounds");
    TEST_ASSERT(__atomic_load_n(&s.seeks_done, __ATOMIC_ACQUIRE) == AQ_TEST_SEEKS, "seeks missing");
    TEST_ASSERT(__atomic_load_n(&s.pushed, __ATOMIC_ACQUIRE) > 0u, "producer never pushed");
    TEST_ASSERT(__atomic_load_n(&s.popped, __ATOMIC_ACQUIRE) > 0u, "consumer never popped");

    TEST_PASS();
}

static void test_pcm_formats(void)
{
    for (int v = -32768; v <= 32767; ++v) {
        int16_t in = (int16_t)v, out = 0;
        float f;
        evo_pcm_from_s16(&f, &in, 1);
        evo_pcm_to_s16(&out, &f, 1);
        TEST_ASSERT(out == in && evo_pcm_limit(f) == f, "every 16-bit value survives float");
    }
    const float bad[] = { 1.5f, -1.5f, __builtin_nanf(""), 0.0f };
    int16_t s[4];
    evo_pcm_to_s16(s, bad, 4);
    TEST_ASSERT(s[0] == 32767 && s[1] == -32768 && s[2] == 0 && s[3] == 0, "limits and NaN");
    TEST_ASSERT(evo_pcm_limit(1.5f) == 1.0f && evo_pcm_limit(-1.5f) == -1.0f &&
                evo_pcm_limit(bad[2]) == 0.0f, "float limits");
}

static void test_pcm_submission(void)
{
    TEST_START("PCM: exact samples, tail padding and rejected blocks");
    static evo_pcm_block block;
    static float samples[AUDIO_BLOCK_SAMPLES * EVO_AUDIO_MAX_CH];
    for (unsigned ch = 1; ch <= 8; ch *= 2) {
        memset(&block, 0x55, sizeof block);
        memset(samples, 0, sizeof samples);
        samples[0] = INT16_MIN;
        samples[17 * ch - 1] = INT16_MAX;
        TEST_ASSERT(evo_pcm_append(&block, 0, samples, 17, ch) == 17, "short input");
        evo_pcm_pad(&block, ch);
        TEST_ASSERT(!memcmp(block.data, samples, AUDIO_BLOCK_SAMPLES * ch * sizeof(float)), "exact zero padding");
        TEST_ASSERT(!evo_pcm_accepted(&block, -1) && !evo_pcm_accepted(NULL, 0), "rejection and underrun");
        TEST_ASSERT(evo_pcm_accepted(&block, 0) == 17, "padding never advances time");
        TEST_ASSERT(evo_pcm_append(&block, 17, samples, AUDIO_BLOCK_SAMPLES, ch) == AUDIO_BLOCK_SAMPLES - 17, "split");
        TEST_ASSERT(evo_pcm_accepted(&block, 0) == AUDIO_BLOCK_SAMPLES, "complete block");
    }
    TEST_ASSERT(evo_pcm_position(10, 42677, 100, 99, 2048) == 10, "before acceptance");
    TEST_ASSERT(evo_pcm_position(10, 42677, 100, 20100, 2048) == 20010, "interpolated clock");
    TEST_ASSERT(evo_pcm_position(10, 42677, 100, 9000000, 2048) == 42677, "underrun freezes");
    TEST_ASSERT(evo_pcm_position(0, 1000, 0, 1000, 48) == 1000, "tail duration");
    TEST_ASSERT(!evo_pcm_append(&block, 0, samples, 1, 9), "invalid layout");
    TEST_PASS();
}

void test_cov_audio_queue(void)
{
    test_pcm_submission();
    test_pcm_formats();
    test_aq_basic_fifo_and_drops();
    test_aq_park_timeout_skips_reset();
    test_aq_stress_producer_consumer_seeker();
}
