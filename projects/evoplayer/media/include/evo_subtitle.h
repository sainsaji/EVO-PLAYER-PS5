/*
 * evo_subtitle.h — subtitle engine: embedded (MKV text tracks) + external SRT.
 *
 * Verbatim move of the EMBEDDED_SUBTITLE_MODULE, SRT_MODULE and
 * SUBTITLE_CONTROLS regions from main.c — Track A step A4 of
 * docs/architecture/architecture.md.
 *
 * TRANSITIONAL: still reads playback-core / resume globals from main.c and
 * the rr_text renderer as plain externs; main.c's seek + start_video_playback
 * still poke prospero_embedded_subtitle_ctx / dbg_sub_demuxed directly. A8
 * (façade) and the eventual rr_* renderer module clean both directions up.
 */
#ifndef EVO_SUBTITLE_H
#define EVO_SUBTITLE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>

/* Below this a subtitle track is signage or a watermark, not dialogue.
 * Used by the embedded-track scorer and the media-info track picker. */
#define PROSPERO_SUBTITLE_MIN_USEFUL_CUES 10

/* External-SRT cue text buffer. The RmlUi caption overlay (#81) wraps and
 * shapes the text itself; MAX_LINES/LINE_SIZE are legacy and unused. */
#define PROSPERO_SUBTITLE_TEXT_SIZE  512
#define PROSPERO_SUBTITLE_MAX_LINES  3
#define PROSPERO_SUBTITLE_LINE_SIZE  160
#define PROSPERO_EMBEDDED_SUBTITLE_TEXT_SIZE 768

typedef struct {
    double start_seconds;
    double end_seconds;
    char   text[PROSPERO_SUBTITLE_TEXT_SIZE];
} ProsperoSubtitleCue;

/* ---------------------------------------------------------------------------
 * Subtitle state. Owned by evo_subtitle.c; read (and, for the marked few,
 * written) across main.c's OSD, settings screens, track picker, debug overlay
 * and the demux/seek path until A8.
 * ------------------------------------------------------------------------ */
extern int prospero_subtitle_count;              /* external-SRT cue count   */
extern int prospero_subtitle_enabled;
extern int prospero_subtitle_face;               /* EVO_FACE_SUB/MENU/TITLE  */
extern int prospero_subtitle_delay_ms;
extern double prospero_subtitle_time_scale;      /* external SRT only, #102 */

/* Manual nudge and auto-sync share one range (#102). */
#define PROSPERO_SUBTITLE_MAX_DELAY_MS 60000
extern int prospero_subtitle_requested_stream;   /* -2 auto, -1 SRT, >=0 emb */
extern char prospero_subtitle_external_label[96]; /* "" = sidecar SRT */
/* Load an SRT as the external track without the "Loaded N cues" toast. */
int prospero_subtitle_load_file_quiet(const char *path);
extern int prospero_subtitle_use_external;
extern int prospero_embedded_subtitle_stream_index;
extern int prospero_embedded_subtitle_count;

/* ---- secondary track (#110) ---------------------------------------------
 * A second line of dialogue drawn with the first: the external SRT or one
 * embedded text track, never the same source as the primary. */
#define PROSPERO_SECONDARY_NONE        (-2)   /* requested: no secondary track */
#define PROSPERO_SECONDARY_POS_STACKED 0      /* directly above the primary    */
#define PROSPERO_SECONDARY_POS_TOP     1      /* top of the screen             */
#define PROSPERO_SECONDARY_COLORS      3      /* yellow, cyan, white           */

extern int prospero_secondary_subtitle_requested; /* -2 none, -1 SRT, >=0 stream */
extern int prospero_secondary_subtitle_stream_index; /* embedded stream, or -1  */
extern int prospero_secondary_use_external;       /* the secondary is the SRT   */
extern int prospero_secondary_delay_ms;           /* its own sync, like the primary's */
extern int prospero_secondary_position;           /* PROSPERO_SECONDARY_POS_*   */
extern int prospero_secondary_color;              /* 0 yellow, 1 cyan, 2 white  */
extern int prospero_secondary_face;               /* 1 small, 2 medium, 3 large, 4 extra large */
extern int prospero_secondary_background;         /* 0 box, 1 shadow, 2 outline, 3 none */
/* Settings -> DEFAULT FONT STYLE, for both captions. */
#define PROSPERO_SUBTITLE_STYLES 4                 /* 0 standard, 1 light, 2 rounded, 3 bold */
extern int prospero_subtitle_style;
/* #231: Settings -> Subtitles, the primary caption's look. prospero_subtitle_face
 * is its size (1 small, 2 medium, 3 large, 4 extra large). */
#define PROSPERO_SUBTITLE_SIZES       4            /* face 1..4 */
#define PROSPERO_SUBTITLE_COLORS      4            /* 0 white, 1 yellow, 2 cyan, 3 green */
#define PROSPERO_SUBTITLE_LIFTS       3            /* 0 bottom, 1 raised, 2 higher */
#define PROSPERO_SUBTITLE_BACKGROUNDS 4            /* 0 box, 1 shadow, 2 outline, 3 none */
extern int prospero_subtitle_color;
extern int prospero_subtitle_lift;
extern int prospero_subtitle_background;

/* Written by main.c's seek / start_video_playback flush path (A5 cleans up). */
extern AVCodecContext *prospero_embedded_subtitle_ctx;

/* Subtitle pipeline counters — dbg_sub_demuxed is bumped by the demux thread
 * in main.c; all five are read by the debug overlay. */
extern int dbg_sub_demuxed;
extern int dbg_sub_entered;
extern int dbg_sub_blank;
extern int dbg_sub_added;
extern int dbg_sub_cid;

/* ---- lifecycle (demux/seek/open/close) ---- */
void prospero_subtitle_clear(void);

/* Unload the external subtitle and delete its backing file - but only when
 * EVO wrote that file itself (a downloaded web/online pick under the data
 * dir). A sidecar the user loaded from their own drive is unloaded, never
 * deleted. Returns 1 when something was unloaded, 0 when there was no
 * external subtitle. */
int prospero_subtitle_external_delete(void);

/* Path of the currently loaded external subtitle ("" none) - the picker
 * uses it to mark which sidecar row is active. */
const char *prospero_subtitle_external_path(void);
int  prospero_subtitle_load_for_media(const char *media_path);
/* Load one subtitle file the caller fetched (a media server's sidecar); returns the cue count. */
int  prospero_subtitle_load_external(const char *path);
int  prospero_embedded_subtitle_open(AVFormatContext *format);
void prospero_embedded_subtitle_reset(void);
void prospero_embedded_subtitle_close(void);
void prospero_embedded_subtitle_decode_packet(AVPacket *packet);

/* Open the secondary track after the primary's open, from what was chosen for
 * this file. Returns 1 when a secondary track is active. */
int  prospero_secondary_subtitle_open(AVFormatContext *format);

/* Demux: does either slot want a packet from this stream? */
int  prospero_subtitle_wants_stream(int stream_index);

/* ---- query used by the media-info track picker ---- */
int  prospero_embedded_subtitle_supported(enum AVCodecID codec_id);   /* text tracks */
int  prospero_embedded_subtitle_is_bitmap(enum AVCodecID codec_id);   /* PGS pictures */

/* A picture subtitle (PGS) is RGBA words (0xAABBGGRR) over the box x,y,w,h of a
 * canvas_w x canvas_h frame. `pixels` is owned by the subtitle engine and stays
 * valid until the next call. */
typedef struct {
    const uint32_t *pixels;
    int x, y, w, h;
    int canvas_w, canvas_h;
} ProsperoSubtitleImage;

int  prospero_embedded_subtitle_image_at(double position, ProsperoSubtitleImage *out);
int  prospero_subtitle_declared_cues(AVStream *stream);
/* 1 for a forced (signs only) track: the disposition flag or "forced" in its title. */
int  prospero_subtitle_stream_is_forced(AVStream *stream);
/* evo_langpref_rank() of the track's language: 2 preferred, 1 English fallback, 0 other. */
int  prospero_subtitle_stream_rank(AVStream *stream);

/* ---- render helpers for prospero_subtitle_draw() (which lives in main.c) ---- */
const ProsperoSubtitleCue *prospero_subtitle_active_cue(double position);
int  prospero_embedded_subtitle_text_at(double position, char *output,
                                        size_t output_size);
void prospero_subtitle_trim(char *text);   /* also used by wrap_text in main.c */

/* ---- controls (input dispatch + settings screen) ---- */
void prospero_subtitle_toggle(void);
void prospero_subtitle_apply_track(int track);
void prospero_subtitle_nudge_delay(int delta_ms);

/* Secondary track (#110). `track` is PROSPERO_SECONDARY_NONE to clear it, -1
 * for the external SRT, or an embedded stream index. Switches in place: the
 * demuxer already delivers every subtitle stream. Returns 1 on success. */
int  prospero_secondary_subtitle_select(int track);

/* Make `track` (-1 the external SRT, or an embedded stream index) the primary.
 * A secondary that held the same source is dropped. Returns 1 on success. */
int  prospero_subtitle_select_primary(int track);
int  prospero_secondary_subtitle_active(void);
void prospero_secondary_nudge_delay(int delta_ms);

/* The secondary caption at media-clock time `clock_seconds`, with its own
 * delay applied. Copies "" and returns 0 when nothing shows. */
int  prospero_secondary_subtitle_text_at(double clock_seconds, char *output,
                                         size_t output_size);

/* Dialogue cues query for preview / dialogue selection */
int  prospero_subtitle_get_cue_count(int is_secondary);
int  prospero_subtitle_get_cue_info(int is_secondary, int cue_index,
                                    double *start_sec, double *end_sec,
                                    char *text_out, size_t text_sz);

/* Sample random cues from loaded subtitles for primary and secondary preview. */
int  prospero_subtitle_sample_random_cues(char *primary_out, size_t primary_sz,
                                         char *secondary_out, size_t secondary_sz);

/* Sample cue texts for primary and secondary previews: reads from dialogue cue at
 * cue_index (0-based) or falls back to clock_seconds when cue_index < 0. */
int  prospero_subtitle_sample_cue_text_by_index(double clock_seconds, int cue_index,
                                               char *primary_out, size_t primary_sz,
                                               char *secondary_out, size_t secondary_sz);

/* Sample cue texts for primary and secondary previews: reads from active cues at
 * clock_seconds or nearest loaded dialogue cues. */
int  prospero_subtitle_sample_cue_text(double clock_seconds,
                                       char *primary_out, size_t primary_sz,
                                       char *secondary_out, size_t secondary_sz);

/* Media clock -> subtitle timeline: clock * scale - delay, floored at 0. */
double prospero_subtitle_position(double clock_seconds);

/* ---- auto-sync (#102, worker in evo_subsync.c) ---- */
int  prospero_subtitle_autosync_available(void);  /* SRT or text track active, local file */
int  prospero_subtitle_autosync_running(void);
void prospero_subtitle_autosync_toggle(void);     /* start, or cancel a run  */
void prospero_subtitle_autosync_pump(void);       /* UI thread, every frame  */
const char *prospero_subtitle_autosync_detail(char *buf, size_t size);

#ifdef __cplusplus
}
#endif

#endif /* EVO_SUBTITLE_H */
