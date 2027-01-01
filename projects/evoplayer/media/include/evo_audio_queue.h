/*
 * evo_audio_queue.h — race-free metadata helpers for the SPSC PCM block ring
 * and the seek park/hold handshake between evo_demux.c and evo_audio_out.c.
 *
 * Pure C/C++ header using only compiler __atomic_* builtins (no <stdatomic.h>,
 * no FFmpeg, no SCE or libc imports), so host pthread tests can exercise the
 * exact production helpers directly.
 *
 * Ownership / invariants:
 *   - Producer (audio decode thread): sole writer of `write` and `accum_pos`
 *     while active; publishes blocks with __ATOMIC_RELEASE before incrementing
 *     `count` with __ATOMIC_ACQ_REL.
 *   - Consumer (audio output thread): sole writer of `read` while active;
 *     reads `count` with __ATOMIC_ACQUIRE before reading slot `read`, and
 *     decrements `count` with __ATOMIC_ACQ_REL only after finishing with it
 *     (including sceAudioOutOutput()).
 *   - Reset (evo_audio_queue_state_reset): called only after both audio threads
 *     are parked or stopped/joined.
 *   - Park handshake (hold / decode_parked / output_parked): uses
 *     __ATOMIC_SEQ_CST on the worker's store(parked=0)->load(hold) and seeker's
 *     store(hold=1)->load(parked) pair (Dekker pattern) so a back-to-back seek
 *     cannot mistake a waking thread's previous parked=1 for a fresh park.
 */
#ifndef EVO_AUDIO_QUEUE_H
#define EVO_AUDIO_QUEUE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct evo_audio_queue_state {
    volatile int      read;
    volatile int      write;
    volatile int      count;
    volatile int      accum_pos;
    volatile uint64_t drops;
} evo_audio_queue_state;

/* ---- PCM queue metadata helpers ---- */

static inline int evo_audio_queue_state_count(const evo_audio_queue_state *q)
{
    return __atomic_load_n(&q->count, __ATOMIC_ACQUIRE);
}

static inline uint64_t evo_audio_queue_state_drops(const evo_audio_queue_state *q)
{
    return __atomic_load_n(&q->drops, __ATOMIC_RELAXED);
}

static inline void evo_audio_queue_state_note_drop(evo_audio_queue_state *q)
{
    (void)__atomic_fetch_add(&q->drops, (uint64_t)1, __ATOMIC_RELAXED);
}

static inline void evo_audio_queue_state_reset_drops(evo_audio_queue_state *q)
{
    __atomic_store_n(&q->drops, (uint64_t)0, __ATOMIC_RELAXED);
}

static inline int evo_audio_queue_state_read_index(const evo_audio_queue_state *q)
{
    return __atomic_load_n(&q->read, __ATOMIC_RELAXED);
}

static inline int evo_audio_queue_state_write_index(const evo_audio_queue_state *q)
{
    return __atomic_load_n(&q->write, __ATOMIC_RELAXED);
}

static inline int evo_audio_queue_state_accum_pos(const evo_audio_queue_state *q)
{
    return __atomic_load_n(&q->accum_pos, __ATOMIC_RELAXED);
}

static inline void evo_audio_queue_state_set_accum_pos(evo_audio_queue_state *q, int pos)
{
    __atomic_store_n(&q->accum_pos, pos, __ATOMIC_RELAXED);
}

/* Call only after memcpy into slot `write` has completed. */
static inline int evo_audio_queue_state_commit_push(evo_audio_queue_state *q, int capacity)
{
    const int next = (__atomic_load_n(&q->write, __ATOMIC_RELAXED) + 1) % capacity;
    __atomic_store_n(&q->write, next, __ATOMIC_RELEASE);
    return __atomic_fetch_add(&q->count, 1, __ATOMIC_ACQ_REL) + 1;
}

/* Call only after finished reading/outputting slot `read`. */
static inline int evo_audio_queue_state_commit_pop(evo_audio_queue_state *q, int capacity)
{
    const int next = (__atomic_load_n(&q->read, __ATOMIC_RELAXED) + 1) % capacity;
    __atomic_store_n(&q->read, next, __ATOMIC_RELEASE);
    return __atomic_fetch_sub(&q->count, 1, __ATOMIC_ACQ_REL) - 1;
}

/* Reset ring indices, count, and accumulator position. Leaves `drops` intact
 * so a seek does not erase drop history. Caller must ensure both audio threads
 * are parked or stopped/joined. */
static inline void evo_audio_queue_state_reset(evo_audio_queue_state *q)
{
    __atomic_store_n(&q->count, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&q->read, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&q->write, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&q->accum_pos, 0, __ATOMIC_RELEASE);
}

/* ---- Seek park / hold handshake helpers ---- */

static inline void evo_audio_park_hold_set(volatile int *hold, int value)
{
    if (value)
        __atomic_store_n(hold, 1, __ATOMIC_SEQ_CST);
    else
        __atomic_store_n(hold, 0, __ATOMIC_RELEASE);
}

static inline int evo_audio_park_hold_get(const volatile int *hold)
{
    return __atomic_load_n(hold, __ATOMIC_ACQUIRE);
}

static inline int evo_audio_park_is_parked(const volatile int *parked)
{
    return __atomic_load_n(parked, __ATOMIC_SEQ_CST);
}

static inline void evo_audio_park_set_parked(volatile int *parked, int value)
{
    __atomic_store_n(parked, value ? 1 : 0, __ATOMIC_RELEASE);
}

/* Leave the parked state only if no hold is currently requested.
 * Returns 1 when entered (caller is now marked unparked and must call
 * evo_audio_park_set_parked(parked, 1) before sleeping or exiting).
 * Returns 0 when a hold was seen; caller remains marked parked. */
static inline int evo_audio_park_try_enter(const volatile int *hold, volatile int *parked)
{
    __atomic_store_n(parked, 0, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(hold, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(parked, 1, __ATOMIC_RELEASE);
        return 0;
    }
    return 1;
}

#ifdef __cplusplus
}
#endif

#endif /* EVO_AUDIO_QUEUE_H */
