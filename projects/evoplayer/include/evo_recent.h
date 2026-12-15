#ifndef EVO_RECENT_H
#define EVO_RECENT_H

/*
 * Module: evo_recent
 *
 * Recent-files database. Persists to /data/evoplayer/evo_recent.txt.
 * Stores the last 25 played files with path, title, position and duration,
 * the audio track, and (#343) the subtitle choice: track, delay, scale, SRT.
 * One tab-separated line per file; the subtitle fields come last, so an older
 * build reading the file ignores them.
 *
 * Public surface:
 *   recent_clear()
 *   recent_add_or_update(path, title, last_pos, duration)
 *   recent_update_current_position()   -- snapshot current playback pos
 *   recent_save()
 *   recent_load()
 *   recent_lookup(path)                -- returns last position, or 0.0
 *
 * State is exposed read-only via the arrays below for the UI draw code.
 */

#include "evo_data_path.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RECENT_FILE_DB   evo_data_path("evo_recent.txt")
#define MAX_RECENT_FILES 25

/* #343: the subtitle choice remembered for one file. */
#define RECENT_SUB_NONE     (-2)   /* nothing remembered: the auto scan decides */
#define RECENT_SUB_EXTERNAL (-1)   /* the external SRT (sidecar or ONLINE row)  */
#define RECENT_SUB_OFF      (-3)   /* the user turned subtitles off             */

typedef struct {
    int    track;         /* RECENT_SUB_*, or an embedded stream index (>= 0) */
    int    delay_ms;      /* SUB DELAY / AUTO SYNC offset for that track */
    double scale;         /* AUTO SYNC frame-rate ratio, external SRT only */
    char   path[512];     /* the external SRT; "" = whatever the scan loads */
    char   label[96];     /* its picker label ("Italiano - ONLINE"), "" = sidecar */
} RecentSubtitle;

typedef struct {
    char      path[512];
    char      title[128];
    double    last_pos;
    double    duration;
    long long last_played;
    int       audio_stream;   /* -1 for unset/default, or active audio stream index */
    RecentSubtitle sub;       /* #343 */
} RecentFileEntry;

extern RecentFileEntry recent_files[MAX_RECENT_FILES];
extern int             recent_file_count;
extern int             recent_selected;

void   recent_clear(void);
#ifdef __cplusplus
void   recent_add_or_update(const char *path, const char *title,
                             double last_pos, double duration,
                             int audio_stream = -1);
#else
void   recent_add_or_update(const char *path, const char *title,
                             double last_pos, double duration,
                             int audio_stream);
#endif
void   recent_update_current_position(void);
void   recent_save(void);
void   recent_load(void);
double recent_lookup(const char *path);   /* returns last_pos or 0.0 */
int    recent_lookup_audio(const char *path); /* returns audio_stream or -1 */

/* #343: remember the subtitle choice for `path` (an entry already there; NULL
 * forgets it). Does not save - the caller saves with the position. */
void   recent_set_subtitle(const char *path, const RecentSubtitle *sub);
/* 1 and fills `out` when a choice is remembered for `path`, else 0 (and `out`
 * says RECENT_SUB_NONE). */
int    recent_lookup_subtitle(const char *path, RecentSubtitle *out);

/* #233: drop the entry for `path`, and every entry under it when `path` is a
 * folder that was deleted. Saves when anything went. Returns how many went. */
int    recent_forget(const char *path);
/* #233: remove one entry by index / empty the list; both save. */
void   recent_remove_at(int index);
void   recent_clear_all(void);
/* #233: drop local entries whose file is gone (deleted outside EVO). Only when
 * the folder is there and lists something - an unplugged USB stick keeps its
 * entries. Saves when anything went. */
int    recent_prune_missing(void);

#ifdef __cplusplus
}
#endif

#endif /* EVO_RECENT_H */
