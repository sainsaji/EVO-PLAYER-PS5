/*
 * Module: evo_recent
 *
 * Recent-files database. Persists to /data/evoplayer/evo_recent.txt.
 * Extracted from main.c (lines 600–614, 1611–1723, 1428–1445).
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "evo_recent.h"
#include "evo_error.h"
#include "evo_readdir.h"

/* Shared player globals. */
extern char   current_media_path[768];
extern double media_duration_sec;
extern double resume_base_offset_seconds;

/* Functions from main.c that recent depends on. */
extern long long now_ms(void);
extern double    prospero_media_clock_seconds(void);
extern void      clean_media_title(const char *path, char *title, size_t tsz,
                                   char *meta, size_t msz);

/* --------------------------------------------------------------------------
 * State (definitions — extern declarations are in evo_recent.h)
 * -------------------------------------------------------------------------- */

RecentFileEntry recent_files[MAX_RECENT_FILES];
int             recent_file_count = 0;
int             recent_selected   = 0;

static void recent_sub_none(RecentSubtitle *s)
{
    memset(s, 0, sizeof(*s));
    s->track = RECENT_SUB_NONE;
    s->scale = 1.0;
}

/* A tab or line break inside a saved text field would split the line. */
static void recent_copy_field(char *dst, size_t size, const char *src)
{
    snprintf(dst, size, "%s", src ? src : "");
    for (char *c = dst; *c; c++)
        if (*c == '\t' || *c == '\r' || *c == '\n') *c = ' ';
}

/* Like strtok on one tab, but an empty field stays a field: the subtitle
 * label and path are often empty and must not shift what follows. */
static char *recent_next_field(char **cursor)
{
    char *start = *cursor;
    if (!start) return NULL;
    char *tab = strchr(start, '\t');
    if (tab) {
        *tab = '\0';
        *cursor = tab + 1;
    } else {
        start[strcspn(start, "\r\n")] = '\0';
        *cursor = NULL;
    }
    return start;
}

/* --------------------------------------------------------------------------
 * Implementation
 * -------------------------------------------------------------------------- */

void recent_clear(void)
{
    memset(recent_files, 0, sizeof(recent_files));
    for (int i = 0; i < MAX_RECENT_FILES; i++) {
        recent_files[i].audio_stream = -1;
        recent_sub_none(&recent_files[i].sub);
    }
    recent_file_count = 0;
    recent_selected   = 0;
}

void recent_add_or_update(const char *path, const char *title,
                           double last_pos, double duration,
                           int audio_stream)
{
    if (!path || !path[0]) return;

    char clean_path[512];
    evo_url_sanitize(path, clean_path, sizeof(clean_path));

    int existing = -1;
    for (int i = 0; i < recent_file_count; i++) {
        if (strcmp(recent_files[i].path, clean_path) == 0) {
            existing = i;
            break;
        }
    }

    RecentFileEntry entry;
    memset(&entry, 0, sizeof(entry));
    snprintf(entry.path, sizeof(entry.path), "%s", clean_path);

    char clean_title[128];
    evo_url_sanitize(title && title[0] ? title : clean_path, clean_title, sizeof(clean_title));
    snprintf(entry.title, sizeof(entry.title), "%s", clean_title);
    entry.last_pos    = last_pos;
    entry.duration    = duration;
    entry.last_played = now_ms();
    if (audio_stream >= 0) {
        entry.audio_stream = audio_stream;
    } else if (existing >= 0) {
        entry.audio_stream = recent_files[existing].audio_stream;
    } else {
        entry.audio_stream = -1;
    }
    /* #343: the subtitle choice outlives every position update. */
    if (existing >= 0)
        entry.sub = recent_files[existing].sub;
    else
        recent_sub_none(&entry.sub);

    if (existing >= 0) {
        for (int i = existing; i > 0; i--)
            recent_files[i] = recent_files[i - 1];
        recent_files[0] = entry;
    } else {
        int limit = recent_file_count;
        if (limit >= MAX_RECENT_FILES) limit = MAX_RECENT_FILES - 1;
        for (int i = limit; i > 0; i--)
            recent_files[i] = recent_files[i - 1];
        recent_files[0] = entry;
        if (recent_file_count < MAX_RECENT_FILES)
            recent_file_count++;
    }

    recent_selected = 0;
}

void recent_update_current_position(void)
{
    if (!current_media_path[0]) return;

    double pos = resume_base_offset_seconds + prospero_media_clock_seconds();
    if (pos < 0.0) pos = 0.0;

    char title[128], meta[96];
    clean_media_title(current_media_path, title, sizeof(title), meta, sizeof(meta));

    recent_add_or_update(current_media_path, title, pos, media_duration_sec, -1);
    recent_save();
}

void recent_save(void)
{
    FILE *fp = fopen(RECENT_FILE_DB, "w");
    if (!fp) return;

    for (int i = 0; i < recent_file_count; i++) {
        const RecentSubtitle *s = &recent_files[i].sub;
        char label[sizeof s->label], spath[sizeof s->path];
        recent_copy_field(label, sizeof label, s->label);
        recent_copy_field(spath, sizeof spath, s->path);
        /* #343: track, delay, scale, label, path after the old six fields. */
        fprintf(fp, "%s\t%s\t%.3f\t%.3f\t%lld\t%d\t%d\t%d\t%.6f\t%s\t%s\n",
                recent_files[i].path,
                recent_files[i].title,
                recent_files[i].last_pos,
                recent_files[i].duration,
                recent_files[i].last_played,
                recent_files[i].audio_stream,
                s->track, s->delay_ms, s->scale, label, spath);
    }

    fclose(fp);
}

void recent_load(void)
{
    recent_clear();

    FILE *fp = fopen(RECENT_FILE_DB, "r");
    if (!fp) return;

    char line[2048];
    while (fgets(line, sizeof(line), fp) && recent_file_count < MAX_RECENT_FILES) {
        RecentFileEntry *e = &recent_files[recent_file_count];
        memset(e, 0, sizeof(*e));
        recent_sub_none(&e->sub);

        char *cursor = line;
        char *path        = recent_next_field(&cursor);
        char *title       = recent_next_field(&cursor);
        char *last_pos    = recent_next_field(&cursor);
        char *duration    = recent_next_field(&cursor);
        char *last_played = recent_next_field(&cursor);
        char *audio_stream= recent_next_field(&cursor);
        char *sub_track   = recent_next_field(&cursor);
        char *sub_delay   = recent_next_field(&cursor);
        char *sub_scale   = recent_next_field(&cursor);
        char *sub_label   = recent_next_field(&cursor);
        char *sub_path    = recent_next_field(&cursor);

        if (!path || !path[0] || !title) continue;

        evo_url_sanitize(path, e->path, sizeof(e->path));
        evo_url_sanitize(title[0] ? title : path, e->title, sizeof(e->title));
        e->last_pos     = last_pos     ? atof(last_pos)     : 0.0;
        e->duration     = duration     ? atof(duration)     : 0.0;
        e->last_played  = last_played  ? atoll(last_played)  : 0;
        e->audio_stream = audio_stream && audio_stream[0] ? atoi(audio_stream) : -1;

        /* #343: a line from an older build has no subtitle fields. */
        if (sub_track && sub_track[0]) {
            e->sub.track = atoi(sub_track);
            if (e->sub.track < RECENT_SUB_OFF) e->sub.track = RECENT_SUB_NONE;
            e->sub.delay_ms = sub_delay ? atoi(sub_delay) : 0;
            e->sub.scale = sub_scale && sub_scale[0] ? atof(sub_scale) : 1.0;
            if (!(e->sub.scale > 0.5 && e->sub.scale < 2.0)) e->sub.scale = 1.0;
            recent_copy_field(e->sub.label, sizeof e->sub.label, sub_label);
            recent_copy_field(e->sub.path, sizeof e->sub.path, sub_path);
        }

        recent_file_count++;
    }

    fclose(fp);
}

void recent_remove_at(int index)
{
    if (index < 0 || index >= recent_file_count) return;
    memmove(&recent_files[index], &recent_files[index + 1],
            (size_t)(recent_file_count - index - 1) * sizeof recent_files[0]);
    recent_file_count--;
    memset(&recent_files[recent_file_count], 0, sizeof recent_files[0]);
    if (recent_selected >= recent_file_count) recent_selected = recent_file_count ? recent_file_count - 1 : 0;
    recent_save();
}

void recent_clear_all(void)
{
    recent_clear();
    recent_save();
}

int recent_forget(const char *path)
{
    if (!path || !path[0]) return 0;
    char clean_path[512];
    evo_url_sanitize(path, clean_path, sizeof(clean_path));
    size_t n = strlen(clean_path);
    while (n > 1 && clean_path[n - 1] == '/') clean_path[--n] = '\0';

    int gone = 0;
    for (int i = 0; i < recent_file_count; ) {
        const char *p = recent_files[i].path;
        /* The file itself, or anything inside a deleted folder - not a
         * sibling that merely starts with the same name ("a.mkv" vs "a.mkv2"). */
        if (strncmp(p, clean_path, n) == 0 && (p[n] == '\0' || p[n] == '/')) {
            memmove(&recent_files[i], &recent_files[i + 1],
                    (size_t)(recent_file_count - i - 1) * sizeof recent_files[0]);
            recent_file_count--;
            memset(&recent_files[recent_file_count], 0, sizeof recent_files[0]);
            gone++;
        } else {
            i++;
        }
    }
    if (gone) {
        if (recent_selected >= recent_file_count) recent_selected = recent_file_count ? recent_file_count - 1 : 0;
        recent_save();
    }
    return gone;
}

/* Is `dir` there and does it list anything? An unplugged USB stick leaves an
 * empty mount point (or no folder at all): its files are away, not gone. */
static int dir_has_entries(const char *dir)
{
    evo_dir_t *d = evo_opendir(dir);
    if (!d) return 0;
    int any = 0;
    struct dirent *de;
    while (!any && (de = evo_readdir(d)) != NULL)
        any = strcmp(de->d_name, ".") != 0 && strcmp(de->d_name, "..") != 0;
    evo_closedir(d);
    return any;
}

int recent_prune_missing(void)
{
    int gone = 0;
    for (int i = 0; i < recent_file_count; ) {
        const char *p = recent_files[i].path;
        struct stat st;
        int missing = 0;
        if (p[0] == '/' && stat(p, &st) != 0 && errno == ENOENT) {
            char dir[512];
            snprintf(dir, sizeof dir, "%s", p);
            char *slash = strrchr(dir, '/');
            if (slash && slash != dir) {
                *slash = '\0';
                missing = dir_has_entries(dir);
            }
        }
        if (missing) {
            memmove(&recent_files[i], &recent_files[i + 1],
                    (size_t)(recent_file_count - i - 1) * sizeof recent_files[0]);
            recent_file_count--;
            memset(&recent_files[recent_file_count], 0, sizeof recent_files[0]);
            gone++;
        } else {
            i++;
        }
    }
    if (gone) {
        if (recent_selected >= recent_file_count) recent_selected = recent_file_count ? recent_file_count - 1 : 0;
        recent_save();
    }
    return gone;
}

double recent_lookup(const char *path)
{
    if (!path || !path[0]) return 0.0;
    char clean_path[512];
    evo_url_sanitize(path, clean_path, sizeof(clean_path));
    for (int i = 0; i < recent_file_count; i++) {
        if (strcmp(recent_files[i].path, clean_path) == 0)
            return recent_files[i].last_pos;
    }
    return 0.0;
}

int recent_lookup_audio(const char *path)
{
    if (!path || !path[0]) return -1;
    char clean_path[512];
    evo_url_sanitize(path, clean_path, sizeof(clean_path));
    for (int i = 0; i < recent_file_count; i++) {
        if (strcmp(recent_files[i].path, clean_path) == 0)
            return recent_files[i].audio_stream;
    }
    return -1;
}

static int recent_find(const char *path)
{
    if (!path || !path[0]) return -1;
    char clean_path[512];
    evo_url_sanitize(path, clean_path, sizeof(clean_path));
    for (int i = 0; i < recent_file_count; i++) {
        if (strcmp(recent_files[i].path, clean_path) == 0)
            return i;
    }
    return -1;
}

void recent_set_subtitle(const char *path, const RecentSubtitle *sub)
{
    int i = recent_find(path);
    if (i < 0) return;
    RecentSubtitle *s = &recent_files[i].sub;
    if (!sub || sub->track < RECENT_SUB_OFF) {
        recent_sub_none(s);
        return;
    }
    s->track = sub->track;
    s->delay_ms = sub->delay_ms;
    s->scale = sub->scale > 0.5 && sub->scale < 2.0 ? sub->scale : 1.0;
    recent_copy_field(s->label, sizeof s->label, sub->label);
    recent_copy_field(s->path, sizeof s->path, sub->path);
}

int recent_lookup_subtitle(const char *path, RecentSubtitle *out)
{
    int i = recent_find(path);
    if (out) {
        if (i >= 0) *out = recent_files[i].sub;
        else recent_sub_none(out);
    }
    return i >= 0 && recent_files[i].sub.track != RECENT_SUB_NONE;
}
