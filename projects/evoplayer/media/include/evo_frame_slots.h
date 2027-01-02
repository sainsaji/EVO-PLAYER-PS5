#ifndef EVO_FRAME_SLOTS_H
#define EVO_FRAME_SLOTS_H

#include <string.h>

/* Output surfaces of one hardware decoder. A surface is unavailable while
 *  - the reorder window holds it (`reorder` mask, decode thread only),
 *  - a presentation surface or a GPU submission holds a reference, or
 *  - the decoder accepted it and has not returned it yet.
 * On FW 13.60 a call that yields no picture leaves `accepted` at 0, so
 * nothing stays in the decoder: 4 reordered + 2 presented + 1 new target,
 * and one spare. Should a decoder keep a surface, it is skipped, not reused. */
#define EVO_FRAME_SLOTS 8

typedef struct evo_frame_slots {
    unsigned refs[EVO_FRAME_SLOTS];     /* atomic, released by other threads */
    unsigned sent[EVO_FRAME_SLOTS];     /* submission number, 0 = returned   */
    unsigned submissions;
    unsigned next;
} evo_frame_slots;

/* After a decoder reset nothing is in flight. Presented frames stay leased. */
static inline void evo_frame_slots_reset(evo_frame_slots *s)
{
    memset(s->sent, 0, sizeof s->sent);
    s->submissions = 0;
}

/* Claim a target for the next submission, or -1 when every surface is busy.
 * A submission older than `depth` calls can no longer be pending, so a
 * picture the decoder never returned does not leak its surface. */
static inline int evo_frame_slots_take(evo_frame_slots *s, unsigned reorder, unsigned depth)
{
    for (unsigned i = 0; i < EVO_FRAME_SLOTS; ++i) {
        const unsigned idx = (s->next + i) % EVO_FRAME_SLOTS;
        if ((reorder >> idx) & 1u)
            continue;
        if (s->sent[idx] && s->submissions - s->sent[idx] < depth)
            continue;
        if (__atomic_load_n(&s->refs[idx], __ATOMIC_ACQUIRE))
            continue;
        s->sent[idx] = ++s->submissions;
        s->next = (idx + 1) % EVO_FRAME_SLOTS;
        return (int)idx;
    }
    return -1;
}

/* The decoder returned this surface, or never accepted it. */
static inline void evo_frame_slots_returned(evo_frame_slots *s, int idx)
{
    if (idx >= 0 && idx < EVO_FRAME_SLOTS)
        s->sent[idx] = 0;
}

static inline int evo_frame_slots_leased(const evo_frame_slots *s)
{
    for (unsigned i = 0; i < EVO_FRAME_SLOTS; ++i)
        if (__atomic_load_n(&s->refs[i], __ATOMIC_ACQUIRE))
            return 1;
    return 0;
}

#endif
