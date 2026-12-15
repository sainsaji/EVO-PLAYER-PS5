#ifndef EVO_MEDIA_REMOTE_H
#define EVO_MEDIA_REMOTE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* App-only input bits, separate from the standard pad mask (bit 31 is the
 * pad's own "system has the input" bit, so it stays clear). */
#define EVO_MEDIA_PLAY_PAUSE UINT32_C(0x01000000)
#define EVO_MEDIA_REWIND     UINT32_C(0x02000000)
#define EVO_MEDIA_FORWARD    UINT32_C(0x04000000)
#define EVO_MEDIA_PREV_CHAPTER UINT32_C(0x08000000)
#define EVO_MEDIA_NEXT_CHAPTER UINT32_C(0x10000000)
#define EVO_MEDIA_PLAY       UINT32_C(0x20000000)
#define EVO_MEDIA_PAUSE      UINT32_C(0x40000000)
#define EVO_MEDIA_CHAPTER (EVO_MEDIA_PREV_CHAPTER | EVO_MEDIA_NEXT_CHAPTER)
/* Keys that only ever give a press, never a held state. */
#define EVO_MEDIA_PRESS_ONLY (EVO_MEDIA_PLAY_PAUSE | EVO_MEDIA_PLAY | EVO_MEDIA_PAUSE)
#define EVO_MEDIA_TRANSPORT (EVO_MEDIA_PRESS_ONLY | EVO_MEDIA_REWIND | EVO_MEDIA_FORWARD | \
                             EVO_MEDIA_CHAPTER)

/* The pad ports a remote can arrive on. Other PS5 apps disagree on which one
 * the Media Remote uses, and the pad library hands out a handle for both with
 * no remote paired, so both are read. */
enum {
    EVO_MEDIA_REMOTE_PORT_REMOTE = 0,   /* type 16 (remote control): the login user, else 0xff */
    EVO_MEDIA_REMOTE_PORT_USER2  = 1,   /* type 2 on the login user */
    EVO_MEDIA_REMOTE_PORTS       = 2
};

typedef struct {
    int handle;
    int open_step;         /* 1: user type 16, 2: user 0xff type 16, 3: user type 2 */
    int connected;         /* the last sample's connected word (0x4c) was non-zero */
    int last_key;          /* the last sample's key code (0x6c), for the log */
    uint32_t buttons;      /* this port's mapped state */
    uint32_t suppressed;   /* held through a system overlay: ignored until let go */
} evo_media_remote_port;

typedef struct {
    int user;
    uint64_t retry_at_ms;
    evo_media_remote_port port[EVO_MEDIA_REMOTE_PORTS];
    uint32_t buttons;      /* every port merged */
    /* Asked only when a sample carries the pad's bit 31: non-zero when the
     * system UI (PS menu, an overlay) really has the screen. NULL: trust bit 31. */
    int (*system_has_screen)(void);
    uint64_t seek_pressed_at_ms;
    uint64_t seek_tap_at_ms;
    uint32_t seek_tap;
    uint32_t chapter_key;
    int seek_press_started;
} evo_media_remote;

void evo_media_remote_init(evo_media_remote *remote, int user, int (*system_has_screen)(void));

/* Returns the merged navigation state, accumulating press/release edges
 * from every buffered sample of every port. Play/Pause, Play, Pause and
 * chapter jumps appear only in pressed. When chapter gestures are enabled, a
 * second tap replaces seek with a chapter jump. */
uint32_t evo_media_remote_poll(evo_media_remote *remote, uint64_t now_ms,
                              uint32_t standard, uint32_t previous, int chapter_gestures,
                              uint32_t *pressed, uint32_t *released);
void evo_media_remote_close(evo_media_remote *remote);

#ifdef __cplusplus
}
#endif
#endif
