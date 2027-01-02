/*
 * evo_subtitle.c — subtitle engine: embedded (MKV text tracks) + external SRT.
 *
 * Verbatim move of the EMBEDDED_SUBTITLE_MODULE, SRT_MODULE and
 * SUBTITLE_CONTROLS regions from main.c (Track A step A4 of
 * docs/architecture/architecture.md). The only edits are `static` -> external
 * linkage on the handful of symbols main.c still touches (see evo_subtitle.h)
 * and the transitional extern block below.
 */
#include "evo_ntfs.h"
#include "evo_subtitle.h"
#include "evo_langpref.h"
#include <stdbool.h>
#include <ctype.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <pthread.h>
#include <dirent.h>
#include "evo_readdir.h"

#include <libavutil/avutil.h>
#include <libavutil/dict.h>
#include <libavutil/mathematics.h>

#include "evo_charset.h"
#include "evo_boot_log.h"
#include "evo_audio_out.h"   /* audio_handle, audio_clock_seconds */
#include "evo_subsync.h"     /* #102 auto-sync worker */
#include "evo_subtitle_sidecar.h"

#ifndef SCREEN_PLAYER
#define SCREEN_PLAYER 2
#endif

/* ---------------------------------------------------------------------------
 * TRANSITIONAL: playback-core / resume state still owned by main.c.
 * Replaced by the evo_pb_*() façade at A8. The on-video caption is now drawn by
 * the kit's playback OSD (#81); main.c only resolves the active cue text here.
 * ------------------------------------------------------------------------ */
extern int              screen;
extern int              player_paused;
extern double           video_clock_seconds;
extern AVFormatContext *play_fmt;
extern AVCodecContext  *audio_ctx;
extern char             current_media_path[512];
extern double           resume_base_offset_seconds;
double evo_media_start_seconds(void);   /* evo_demux.c (#385) */
extern double           requested_resume_seek_pos;
extern long long        controls_last_used_ms;
extern int              audio_stream_index;

void      toast(const char *title, const char *msg);
long long now_ms(void);
int       start_video_playback_at(const char *path, double resume_seconds);

/* Defined in the SRT section below; used by the embedded section above it. */
static void prospero_subtitle_clean_line(const char *input, char *output,
                                         size_t output_size);
static void prospero_subtitle_append_text(char *destination,
                                          size_t destination_size,
                                          const char *line);

/* Was a standalone static in main.c (near the browser-preview globals). */
int prospero_subtitle_delay_ms = 0;

/* #102: subtitle seconds per media second for the external SRT. Auto-sync sets
 * it when the SRT was timed for another framerate (25 vs 23.976 fps). */
double prospero_subtitle_time_scale = 1.0;

/* PROSPERO_EMBEDDED_SUBTITLE_MODULE_START */

/* Cues are decoded when the demuxer reads them, which on a network stream is
 * the whole read-ahead (up to five minutes) before they are shown. 1024 holds
 * about forty minutes of dialogue, and the heaviest fansub typesetting comfortably
 * spans the buffer. */
#define PROSPERO_EMBEDDED_SUBTITLE_MAX_CUES 1024
#define PROSPERO_EMBEDDED_SUBTITLE_TEXT_SIZE 768

typedef struct {
    double start_seconds;
    double end_seconds;

    char text[
        PROSPERO_EMBEDDED_SUBTITLE_TEXT_SIZE
    ];
} ProsperoEmbeddedSubtitleCue;


/*
 * Subtitle pipeline counters. The trace already reported "a stream is
 * selected" and "no cues exist", which is a gap wide enough to hold every
 * stage in between. These split it: demuxed -> reached the decoder -> text
 * survived cleaning -> stored.
 */
int dbg_sub_demuxed;   /* packets av_read_frame gave us on the track */
int dbg_sub_entered;   /* packets that got past the decoder's guard  */
int dbg_sub_blank;     /* decoded but the text cleaned away to empty */
int dbg_sub_added;     /* add_cue calls                              */
int dbg_sub_cid;       /* codec id actually selected                 */

AVCodecContext *
prospero_embedded_subtitle_ctx = NULL;

int
prospero_embedded_subtitle_stream_index = -1;

/* PROSPERO_DIRECT_SUBRIP_START */

/* The codec id a track decodes lives in its slot (#110), below. */

/* PROSPERO_DIRECT_SUBRIP_END */


/* PROSPERO_SUBTITLE_SELECTION_STATE_START */

/*
 * -2 = automatic
 * -1 = external matching SRT
 * >=0 = exact embedded MKV subtitle stream
 */
int prospero_subtitle_requested_stream = -2;

/*
 * Zero renders the active embedded stream.
 * One renders the matching external SRT.
 */
int prospero_subtitle_use_external = 0;

/* PROSPERO_SUBTITLE_SELECTION_STATE_END */


/*
 * #110 - dual subtitles.
 *
 * An embedded text track is a "slot": the decoder its codec needs, a ring of
 * the cues decoded so far, and the stream it follows. Slot 0 is the primary
 * track and keeps the globals the rest of the app already reads
 * (prospero_embedded_subtitle_ctx / _stream_index / _count). Slot 1 is the
 * secondary track and is only ever driven from this file.
 *
 * Two locks per slot, always taken state -> ring:
 *   state_mutex  the decoder context, stream index and codec id. The demux
 *                thread holds it for one packet decode; the UI thread takes it
 *                to switch or close the track, so a decoder is never freed
 *                under a decode in flight.
 *   ring_mutex   the cue ring. The render thread only ever takes this one.
 */
/*
 * A picture cue (Blu-ray PGS): every rect of one display set composed into one
 * palette-indexed image over the bounding box, on the track's canvas, and
 * turned into RGBA (0xAABBGGRR words) only when it is drawn.
 *
 * Like text, a picture is decoded when the demuxer reads it - on a network
 * stream, the read-ahead before it is due. This ring used to hold four, so
 * from a USB stick (a read-ahead of a few packets) PGS showed, and from a
 * debrid or media-server stream (thirty seconds to five minutes ahead) every
 * picture had been pushed out by four later ones before its time came: the
 * picker said PGS, and nothing was ever drawn. It now holds what the
 * read-ahead can carry, at one byte a pixel, within a byte budget; when it is
 * full, pictures already shown go first.
 */
#define PROSPERO_BITMAP_CUES 192
#define PROSPERO_BITMAP_BUDGET_BYTES ((size_t)96 * 1024 * 1024)

typedef struct {
    double    start_seconds;
    double    end_seconds;
    int       x, y, w, h;
    int       canvas_w, canvas_h;
    uint32_t  serial;
    uint8_t  *index;               /* w*h palette indices; NULL = empty slot */
    uint32_t  palette[256];        /* already 0xAABBGGRR */
} ProsperoBitmapCue;

typedef struct {
    int             *stream_index;
    AVCodecContext **ctx;
    int             *count;
    enum AVCodecID   codec_id;
    int              head;
    ProsperoBitmapCue bitmaps[PROSPERO_BITMAP_CUES];
    int              bitmap_count;
    uint32_t         bitmap_serial;
    size_t           bitmap_bytes;     /* index data held */
    double           bitmap_shown_at;  /* last position the renderer asked for */
    ProsperoEmbeddedSubtitleCue cues[
        PROSPERO_EMBEDDED_SUBTITLE_MAX_CUES
    ];
    pthread_mutex_t  ring_mutex;
    pthread_mutex_t  state_mutex;
} ProsperoSubSlot;

int prospero_embedded_subtitle_count = 0;

/* -1 = no embedded track in the secondary slot. */
int prospero_secondary_subtitle_stream_index = -1;
static int             prospero_secondary_cue_count = 0;
static AVCodecContext *prospero_secondary_ctx = NULL;

static ProsperoSubSlot prospero_sub_slot[2] = {
    {
        .stream_index = &prospero_embedded_subtitle_stream_index,
        .ctx          = &prospero_embedded_subtitle_ctx,
        .count        = &prospero_embedded_subtitle_count,
        .codec_id     = AV_CODEC_ID_NONE,
        .ring_mutex   = PTHREAD_MUTEX_INITIALIZER,
        .state_mutex  = PTHREAD_MUTEX_INITIALIZER,
    },
    {
        .stream_index = &prospero_secondary_subtitle_stream_index,
        .ctx          = &prospero_secondary_ctx,
        .count        = &prospero_secondary_cue_count,
        .codec_id     = AV_CODEC_ID_NONE,
        .ring_mutex   = PTHREAD_MUTEX_INITIALIZER,
        .state_mutex  = PTHREAD_MUTEX_INITIALIZER,
    },
};

#define SUB_PRIMARY   (&prospero_sub_slot[0])
#define SUB_SECONDARY (&prospero_sub_slot[1])


int prospero_embedded_subtitle_supported(
    enum AVCodecID codec_id
) {
    return (
        codec_id == AV_CODEC_ID_SUBRIP ||
        codec_id == AV_CODEC_ID_ASS ||
        codec_id == AV_CODEC_ID_SSA ||
        codec_id == AV_CODEC_ID_WEBVTT ||
        codec_id == AV_CODEC_ID_MOV_TEXT   /* MP4/MOV tx3g, the usual debrid .mp4 */
    );
}


/* Picture subtitles the primary track can show. The secondary stays text. */
int prospero_embedded_subtitle_is_bitmap(
    enum AVCodecID codec_id
) {
    return codec_id == AV_CODEC_ID_HDMV_PGS_SUBTITLE;
}


/* Caller holds slot->ring_mutex. */
static void prospero_sub_slot_bitmaps_clear(
    ProsperoSubSlot *slot
) {
    for (int i = 0; i < PROSPERO_BITMAP_CUES; i++) {
        free(slot->bitmaps[i].index);
        slot->bitmaps[i].index = NULL;
    }

    slot->bitmap_count = 0;
    slot->bitmap_bytes = 0;
    slot->bitmap_shown_at = 0.0;
}


static void prospero_sub_slot_reset(
    ProsperoSubSlot *slot
) {
    pthread_mutex_lock(
        &slot->ring_mutex
    );

    slot->head = 0;
    *slot->count = 0;
    prospero_sub_slot_bitmaps_clear(slot);

    pthread_mutex_unlock(
        &slot->ring_mutex
    );
}


/* A seek: every cue in the rings is from the wrong place. The primary decoder
 * is flushed by the seek path; the secondary decoder is ours to flush. */
void prospero_embedded_subtitle_reset(void) {
    prospero_sub_slot_reset(SUB_PRIMARY);
    prospero_sub_slot_reset(SUB_SECONDARY);

    pthread_mutex_lock(
        &SUB_SECONDARY->state_mutex
    );

    if (*SUB_SECONDARY->ctx) {
        avcodec_flush_buffers(
            *SUB_SECONDARY->ctx
        );
    }

    pthread_mutex_unlock(
        &SUB_SECONDARY->state_mutex
    );
}


static void prospero_sub_slot_close(
    ProsperoSubSlot *slot
) {
    prospero_sub_slot_reset(slot);

    pthread_mutex_lock(
        &slot->state_mutex
    );

    if (*slot->ctx) {
        avcodec_free_context(
            slot->ctx
        );
    }

    *slot->stream_index = -1;
    slot->codec_id = AV_CODEC_ID_NONE;

    pthread_mutex_unlock(
        &slot->state_mutex
    );
}


void prospero_embedded_subtitle_close(void) {
    prospero_sub_slot_close(SUB_PRIMARY);
    prospero_sub_slot_close(SUB_SECONDARY);

    prospero_secondary_use_external = 0;
}


/*
 * How many cues a subtitle track claims to hold, or -1 when it does not say.
 *
 * mkvmerge writes per-track STATISTICS tags, and the key is suffixed with the
 * language - NUMBER_OF_FRAMES-eng - so the lookup has to ignore the suffix.
 *
 * This matters more than it looks. Release groups ship a vanity track that is
 * flagged "default", is tagged English, and contains two cues forty minutes
 * in. It wins every metadata-based contest against the real subtitle track
 * and then displays nothing, which is indistinguishable from subtitles being
 * broken. The count is the only field that tells them apart before playback.
 */
int prospero_subtitle_declared_cues(
    AVStream *stream
) {
    if (!stream) {
        return -1;
    }

    AVDictionaryEntry *frames =
        av_dict_get(
            stream->metadata,
            "NUMBER_OF_FRAMES",
            NULL,
            AV_DICT_IGNORE_SUFFIX
        );

    if (
        !frames ||
        !frames->value ||
        !frames->value[0]
    ) {
        return -1;
    }

    long parsed =
        strtol(
            frames->value,
            NULL,
            10
        );

    if (
        parsed < 0 ||
        parsed > 1000000
    ) {
        return -1;
    }

    return (int)parsed;
}


/*
 * What a subtitle track is worth before its codec is considered: its language
 * against SUBTITLE LANGUAGE (evo_langpref), and what kind of track it is.
 *
 * A forced track carries only the signs and foreign-language lines. It is the
 * right pick when the audio is already in the language you read - and the
 * wrong one otherwise: it used to get a bonus here, so an "English (Forced)"
 * flagged default beat the full English track and the screen stayed empty for
 * most of the film while the toast said "English".
 */
static int prospero_subtitle_audio_in(const char *a3)
{
    if (!a3 || !a3[0] || !play_fmt || audio_stream_index < 0 ||
        audio_stream_index >= (int)play_fmt->nb_streams)
        return 0;
    AVStream *a = play_fmt->streams[audio_stream_index];
    if (!a)
        return 0;
    AVDictionaryEntry *l = av_dict_get(a->metadata, "language", NULL, 0);
    return l && l->value && evo_lang_is(l->value, a3);
}

static int prospero_subtitle_title_has(AVStream *stream, const char *word)
{
    AVDictionaryEntry *t = av_dict_get(stream->metadata, "title", NULL, 0);
    if (!t || !t->value || !word || !word[0])
        return 0;
    /* case-insensitive substring, ASCII (strcasestr is not imported) */
    const size_t wn = strlen(word);
    for (const char *p = t->value; *p; ++p) {
        size_t k = 0;
        while (k < wn && p[k] &&
               tolower((unsigned char)p[k]) == tolower((unsigned char)word[k]))
            ++k;
        if (k == wn)
            return 1;
    }
    return 0;
}

static int prospero_subtitle_meta_score(AVStream *stream)
{
    int score = 0;
    AVDictionaryEntry *language =
        av_dict_get(stream->metadata, "language", NULL, 0);
    const int rank = evo_langpref_rank(language ? language->value : NULL, 's');
    if (rank == 2)
        score += 100;
    else if (rank == 1)
        score += 40;

    if (stream->disposition & AV_DISPOSITION_DEFAULT)
        score += 40;

    if (stream->disposition & AV_DISPOSITION_FORCED ||
        prospero_subtitle_title_has(stream, "forced")) {
        const char *want = evo_langpref_subtitle()[0] ? evo_langpref_subtitle() : "eng";
        if (prospero_subtitle_audio_in(want) && rank == 2)
            score += 150;    /* audio already in your language: just the signs */
        else
            score -= 150;    /* never instead of the dialogue */
    }

    if (prospero_subtitle_title_has(stream, "commentary"))
        score -= 200;
    if (prospero_subtitle_title_has(stream, "sdh") ||
        (stream->disposition & AV_DISPOSITION_HEARING_IMPAIRED))
        score -= 5;          /* same dialogue plus [door creaks]: a tie-break */
    return score;
}

int prospero_subtitle_stream_rank(AVStream *stream)
{
    if (!stream)
        return 0;
    AVDictionaryEntry *l = av_dict_get(stream->metadata, "language", NULL, 0);
    return evo_langpref_rank(l ? l->value : NULL, 's');
}

int prospero_subtitle_stream_is_forced(AVStream *stream)
{
    return stream && ((stream->disposition & AV_DISPOSITION_FORCED) ||
                      prospero_subtitle_title_has(stream, "forced"));
}

static int prospero_embedded_subtitle_score_stream(
    AVStream *stream
) {
    if (
        !stream ||
        !stream->codecpar ||
        !prospero_embedded_subtitle_supported(
            stream->codecpar->codec_id
        )
    ) {
        return -100000;
    }

    int score = 10 + prospero_subtitle_meta_score(stream);

    /*
     * Cue count outranks every metadata signal, because it is the only one
     * that reports what the track actually contains rather than what it
     * claims to be. A near-empty track loses even when it is English and
     * flagged default; a rich one gets a modest tie-break bonus.
     */
    {
        int cues =
            prospero_subtitle_declared_cues(
                stream
            );

        if (
            cues >= 0 &&
            cues < PROSPERO_SUBTITLE_MIN_USEFUL_CUES
        ) {
            score -= 1000;
        } else if (cues > 0) {
            score += cues > 50 ? 20 : 5;
        }
    }

    return score;
}


/*
 * Point `slot` at embedded text stream `stream_index` of `format`: open the
 * decoder its codec needs and start following the stream. Returns 1, or 0 with
 * the slot left closed. `title` heads the toast.
 */
static int prospero_sub_slot_start(
    ProsperoSubSlot *slot,
    AVFormatContext *format,
    int stream_index,
    const char *title
) {
    AVStream *stream =
        format->streams[stream_index];

    enum AVCodecID codec_id =
        stream->codecpar->codec_id;

    prospero_sub_slot_close(slot);

    pthread_mutex_lock(
        &slot->state_mutex
    );

    *slot->stream_index = stream_index;
    slot->codec_id = codec_id;

    if (slot == SUB_PRIMARY) {
        dbg_sub_cid = (int)codec_id;
    }

    /*
     * Matroska SubRip packets already contain plain subtitle text.
     * Decode them directly when the PS5 FFmpeg build does not include
     * a registered SubRip decoder.
     */
    if (codec_id != AV_CODEC_ID_SUBRIP) {
        const AVCodec *decoder =
            avcodec_find_decoder(
                codec_id
            );

        AVCodecContext *context = NULL;
        const char *failure = NULL;

        if (!decoder) {
            failure = "TEXT DECODER NOT FOUND";
        } else if (
            !(context = avcodec_alloc_context3(decoder))
        ) {
            failure = "TEXT DECODER FAILED";
        } else if (
            avcodec_parameters_to_context(
                context,
                stream->codecpar
            ) < 0
        ) {
            failure = "TEXT DECODER FAILED";
        } else {
            context->pkt_timebase =
                stream->time_base;

            if (
                avcodec_open2(
                    context,
                    decoder,
                    NULL
                ) < 0
            ) {
                failure = "TEXT DECODER FAILED";
            }
        }

        if (failure) {
            if (context) {
                avcodec_free_context(
                    &context
                );
            }

            *slot->stream_index = -1;
            slot->codec_id = AV_CODEC_ID_NONE;

            pthread_mutex_unlock(
                &slot->state_mutex
            );

            toast(
                "SUBTITLES",
                failure
            );

            return 0;
        }

        *slot->ctx = context;
    }

    pthread_mutex_unlock(
        &slot->state_mutex
    );

    const char *codec_name =
        avcodec_get_name(
            codec_id
        );

    const char *language_name =
        "UNSPECIFIED";

    AVDictionaryEntry *language =
        av_dict_get(
            stream->metadata,
            "language",
            NULL,
            0
        );

    if (
        language &&
        language->value &&
        language->value[0]
    ) {
        language_name =
            language->value;
    }

    char message[128];

    snprintf(
        message,
        sizeof(message),
        "%s / %s",
        language_name,
        codec_name
            ? codec_name
            : "TEXT"
    );

    toast(
        title,
        message
    );

    return 1;
}


int prospero_embedded_subtitle_open(
    AVFormatContext *format
) {
    prospero_embedded_subtitle_close();

    /*
     * A matching external SRT is treated as the selected track.
     */
    if (!format) {
        return 0;
    }

    int best_stream = -1;
    int best_score = -100000;
    int found_pgs = 0;
    int best_pgs = -1;
    int best_pgs_score = 0;

    for (
        unsigned int index = 0;
        index < format->nb_streams;
        index++
    ) {
        AVStream *stream =
            format->streams[index];

        if (
            !stream ||
            !stream->codecpar ||
            stream->codecpar->codec_type !=
                AVMEDIA_TYPE_SUBTITLE
        ) {
            continue;
        }

        if (
            stream->codecpar->codec_id ==
            AV_CODEC_ID_HDMV_PGS_SUBTITLE
        ) {
            /* Picture tracks only win when there is no text track at all. */
            int pgs_score = prospero_subtitle_meta_score(stream);

            if (!found_pgs || pgs_score > best_pgs_score) {
                best_pgs_score = pgs_score;
                best_pgs = (int)index;
            }

            found_pgs = 1;
            continue;
        }

        int score =
            prospero_embedded_subtitle_score_stream(
                stream
            );

        if (score > best_score) {
            best_score = score;
            best_stream = (int)index;
        }
    }

    
    /*
     * D-pad track cycling may request a specific embedded stream.
     */
    if (
        prospero_subtitle_requested_stream >= 0
    ) {
        int requested =
            prospero_subtitle_requested_stream;

        if (
            requested <
            (int)format->nb_streams
        ) {
            AVStream *requested_stream =
                format->streams[requested];

            if (
                requested_stream &&
                requested_stream->codecpar &&
                requested_stream->codecpar->codec_type ==
                    AVMEDIA_TYPE_SUBTITLE &&
                (prospero_embedded_subtitle_supported(
                    requested_stream->codecpar->codec_id
                ) ||
                prospero_embedded_subtitle_is_bitmap(
                    requested_stream->codecpar->codec_id
                ))
            ) {
                best_stream = requested;
            }
        }
    }

    if (best_stream < 0 && found_pgs) {
        best_stream = best_pgs;
    } else if (
        found_pgs && best_stream >= 0 &&
        prospero_subtitle_requested_stream < 0 &&
        prospero_subtitle_stream_rank(format->streams[best_pgs]) == 2 &&
        !prospero_subtitle_stream_is_forced(format->streams[best_pgs]) &&
        prospero_subtitle_stream_rank(format->streams[best_stream]) < 2
    ) {
        /* The text track won only on being text; the picture one is in the
         * language you asked for and the text one is not. */
        best_stream = best_pgs;
    }

    if (best_stream < 0) {
        return 0;
    }

    return prospero_sub_slot_start(
        SUB_PRIMARY,
        format,
        best_stream,
        "EMBEDDED SUBTITLES"
    );
}


static const char *
prospero_embedded_subtitle_ass_payload(
    const char *ass
) {
    if (!ass) {
        return NULL;
    }

    int fields_to_skip =
        strncmp(
            ass,
            "Dialogue:",
            9
        ) == 0
            ? 9
            : 8;

    const char *cursor = ass;
    int comma_count = 0;

    while (*cursor) {
        if (*cursor == ',') {
            comma_count++;

            if (
                comma_count >=
                fields_to_skip
            ) {
                return cursor + 1;
            }
        }

        cursor++;
    }

    return ass;
}


static void prospero_embedded_subtitle_extract_text(
    AVSubtitle *subtitle,
    char *output,
    size_t output_size
) {
    if (
        !subtitle ||
        !output ||
        output_size == 0
    ) {
        return;
    }

    output[0] = 0;

    for (
        unsigned int index = 0;
        index < subtitle->num_rects;
        index++
    ) {
        AVSubtitleRect *rectangle =
            subtitle->rects[index];

        if (!rectangle) {
            continue;
        }

        const char *raw_text = NULL;

        if (
            rectangle->text &&
            rectangle->text[0]
        ) {
            raw_text =
                rectangle->text;
        } else if (
            rectangle->ass &&
            rectangle->ass[0]
        ) {
            raw_text =
                prospero_embedded_subtitle_ass_payload(
                    rectangle->ass
                );
        }

        if (!raw_text || !raw_text[0]) {
            continue;
        }

        char cleaned[
            PROSPERO_EMBEDDED_SUBTITLE_TEXT_SIZE
        ];

        prospero_subtitle_clean_line(
            raw_text,
            cleaned,
            sizeof(cleaned)
        );

        if (cleaned[0]) {
            prospero_subtitle_append_text(
                output,
                output_size,
                cleaned
            );
        }
    }
}


#define PROSPERO_SAMPLE_POOL_SIZE 64
static char s_sample_cue_pool[2][PROSPERO_SAMPLE_POOL_SIZE][PROSPERO_EMBEDDED_SUBTITLE_TEXT_SIZE];
static int s_sample_cue_count[2] = {0, 0};
static pthread_mutex_t s_sample_pool_mutex = PTHREAD_MUTEX_INITIALIZER;
/* Which film and track each pool was filled from. The pools were never
 * cleared, so the picker's preview showed lines from the previous film. */
static char s_sample_pool_key[2][540];

/* Caller holds s_sample_pool_mutex. Empties the pool when the media or the
 * subtitle track it belongs to has changed. */
static void sample_pool_sync_locked(int slot_idx)
{
    int idx = slot_idx ? prospero_secondary_subtitle_stream_index
                       : prospero_embedded_subtitle_stream_index;
    char key[sizeof(s_sample_pool_key[0])];
    snprintf(key, sizeof(key), "%d|%s", idx, current_media_path);
    if (strcmp(key, s_sample_pool_key[slot_idx]) != 0) {
        snprintf(s_sample_pool_key[slot_idx], sizeof(s_sample_pool_key[0]), "%s", key);
        s_sample_cue_count[slot_idx] = 0;
    }
}

static void prospero_embedded_subtitle_add_cue(
    ProsperoSubSlot *slot,
    double start_seconds,
    double end_seconds,
    const char *text
) {
    if (
        !text ||
        !text[0] ||
        end_seconds <= start_seconds
    ) {
        return;
    }

    int slot_idx = (slot == SUB_SECONDARY) ? 1 : 0;
    pthread_mutex_lock(&s_sample_pool_mutex);
    sample_pool_sync_locked(slot_idx);
    if (s_sample_cue_count[slot_idx] < PROSPERO_SAMPLE_POOL_SIZE) {
        snprintf(s_sample_cue_pool[slot_idx][s_sample_cue_count[slot_idx]],
                 sizeof(s_sample_cue_pool[slot_idx][0]), "%s", text);
        s_sample_cue_count[slot_idx]++;
    } else {
        int r_idx = rand() % PROSPERO_SAMPLE_POOL_SIZE; /* NOSONAR: reservoir sampling, not security */
        snprintf(s_sample_cue_pool[slot_idx][r_idx],
                 sizeof(s_sample_cue_pool[slot_idx][0]), "%s", text);
    }
    pthread_mutex_unlock(&s_sample_pool_mutex);

    pthread_mutex_lock(
        &slot->ring_mutex
    );

    if (
        *slot->count >=
        PROSPERO_EMBEDDED_SUBTITLE_MAX_CUES
    ) {
        slot->head =
            (
                slot->head +
                1
            ) %
            PROSPERO_EMBEDDED_SUBTITLE_MAX_CUES;

        (*slot->count)--;
    }

    int write_index =
        (
            slot->head +
            *slot->count
        ) %
        PROSPERO_EMBEDDED_SUBTITLE_MAX_CUES;

    ProsperoEmbeddedSubtitleCue *cue =
        &slot->cues[
            write_index
        ];

    cue->start_seconds =
        start_seconds;

    cue->end_seconds =
        end_seconds;

    snprintf(
        cue->text,
        sizeof(cue->text),
        "%s",
        text
    );

    (*slot->count)++;

    pthread_mutex_unlock(
        &slot->ring_mutex
    );
}


/*
 * One decoded picture subtitle into the slot's bitmap ring. A display set with
 * no rects clears the screen: it ends the cue before it instead of adding one.
 * Caller holds slot->state_mutex.
 */
static void prospero_sub_slot_add_bitmap(
    ProsperoSubSlot *slot,
    const AVSubtitle *subtitle,
    double start_seconds,
    double end_seconds
) {
    AVCodecContext *context = *slot->ctx;
    int canvas_w = context ? context->width : 0;
    int canvas_h = context ? context->height : 0;

    int min_x = 0x7fffffff, min_y = 0x7fffffff, max_x = 0, max_y = 0;
    int rects = 0;

    for (unsigned int i = 0; i < subtitle->num_rects; i++) {
        const AVSubtitleRect *r = subtitle->rects[i];

        if (
            !r || r->type != SUBTITLE_BITMAP ||
            !r->data[0] || !r->data[1] ||
            r->w <= 0 || r->h <= 0
        ) {
            continue;
        }

        if (r->x < min_x) min_x = r->x;
        if (r->y < min_y) min_y = r->y;
        if (r->x + r->w > max_x) max_x = r->x + r->w;
        if (r->y + r->h > max_y) max_y = r->y + r->h;
        rects++;
    }

    pthread_mutex_lock(
        &slot->ring_mutex
    );

    if (rects == 0) {
        /* Clear: the newest picture stops being shown here. */
        ProsperoBitmapCue *last = NULL;
        for (int i = 0; i < PROSPERO_BITMAP_CUES; i++) {
            ProsperoBitmapCue *c = &slot->bitmaps[i];
            if (c->index && (!last || c->serial > last->serial))
                last = c;
        }
        if (last && last->end_seconds > start_seconds)
            last->end_seconds = start_seconds;

        pthread_mutex_unlock(
            &slot->ring_mutex
        );

        return;
    }

    const int w = max_x - min_x;
    const int h = max_y - min_y;
    const size_t bytes = (size_t)w * (size_t)h;

    if (
        w <= 0 || h <= 0 ||
        bytes > (size_t)4096 * 2160
    ) {
        pthread_mutex_unlock(
            &slot->ring_mutex
        );

        return;
    }

    /*
     * Room: first the pictures that are over (ended before the position the
     * player last drew), then - only if the budget still says no - the oldest.
     * Dropping the oldest is what the four-slot ring did all the time; here it
     * only happens with minutes of pictures queued, and those are the ones
     * furthest behind the screen anyway.
     */
    for (;;) {
        int free_slot = -1, done = -1, oldest = -1;
        for (int i = 0; i < PROSPERO_BITMAP_CUES; i++) {
            ProsperoBitmapCue *c = &slot->bitmaps[i];
            if (!c->index) {
                if (free_slot < 0) free_slot = i;
                continue;
            }
            if (c->end_seconds < slot->bitmap_shown_at - 1.0 &&
                (done < 0 || c->serial < slot->bitmaps[done].serial))
                done = i;
            if (oldest < 0 || c->serial < slot->bitmaps[oldest].serial)
                oldest = i;
        }
        const int over = slot->bitmap_bytes + bytes > PROSPERO_BITMAP_BUDGET_BYTES;
        if (free_slot >= 0 && !over)
            break;
        const int victim = done >= 0 ? done : oldest;
        if (victim < 0)
            break;
        ProsperoBitmapCue *v = &slot->bitmaps[victim];
        slot->bitmap_bytes -= (size_t)v->w * (size_t)v->h;
        free(v->index);
        v->index = NULL;
        slot->bitmap_count--;
    }

    int at = -1;
    for (int i = 0; i < PROSPERO_BITMAP_CUES && at < 0; i++)
        if (!slot->bitmaps[i].index)
            at = i;
    uint8_t *index = at >= 0 ? (uint8_t *)calloc(bytes, 1) : NULL;

    if (!index) {
        pthread_mutex_unlock(
            &slot->ring_mutex
        );

        return;
    }

    ProsperoBitmapCue *cue = &slot->bitmaps[at];
    /* Index 0 of the composed box is left transparent; each rect brings its own
     * palette, so the cue keeps one merged palette: rect k's entries are
     * re-numbered only when two rects disagree (rare - one PDS serves a set). */
    memset(cue->palette, 0, sizeof cue->palette);
    int palette_from = -1;

    for (unsigned int i = 0; i < subtitle->num_rects; i++) {
        const AVSubtitleRect *r = subtitle->rects[i];

        if (
            !r || r->type != SUBTITLE_BITMAP ||
            !r->data[0] || !r->data[1] ||
            r->w <= 0 || r->h <= 0
        ) {
            continue;
        }

        const uint32_t *palette =
            (const uint32_t *)r->data[1];
        const int colors = r->nb_colors > 0 && r->nb_colors <= 256 ? r->nb_colors : 256;

        if (palette_from < 0) {
            /* The palette is 0xAARRGGBB; the frame wants R,G,B,A bytes. */
            for (int k = 0; k < colors; k++) {
                const uint32_t c = palette[k];
                cue->palette[k] =
                    (c & 0xff000000u) |
                    ((c & 0x000000ffu) << 16) |
                    (c & 0x0000ff00u) |
                    ((c >> 16) & 0xffu);
            }
            palette_from = (int)i;
        }

        for (int row = 0; row < r->h; row++) {
            const uint8_t *src =
                r->data[0] + (size_t)row * (size_t)r->linesize[0];

            uint8_t *dst =
                index +
                (size_t)(r->y - min_y + row) * (size_t)w +
                (size_t)(r->x - min_x);

            memcpy(dst, src, (size_t)r->w);
        }
    }

    cue->start_seconds = start_seconds;
    cue->end_seconds = end_seconds;
    cue->x = min_x;
    cue->y = min_y;
    cue->w = w;
    cue->h = h;
    cue->canvas_w = canvas_w > 0 ? canvas_w : 1920;
    cue->canvas_h = canvas_h > 0 ? canvas_h : 1080;
    cue->index = index;
    cue->serial = ++slot->bitmap_serial;
    slot->bitmap_count++;
    slot->bitmap_bytes += bytes;

    pthread_mutex_unlock(
        &slot->ring_mutex
    );
}


/* Caller holds slot->state_mutex. */
static void prospero_sub_slot_decode_locked(
    ProsperoSubSlot *slot,
    AVPacket *packet
) {
    const int primary =
        slot == SUB_PRIMARY;

    const int stream_index =
        *slot->stream_index;

    if (
        !play_fmt ||
        stream_index < 0
    ) {
        return;
    }

    if (primary) {
        dbg_sub_entered++;
    }

    AVStream *stream =
        play_fmt->streams[
            stream_index
        ];

    int64_t timestamp =
        packet->pts != AV_NOPTS_VALUE
            ? packet->pts
            : packet->dts;

    double base_seconds = 0.0;

    if (timestamp != AV_NOPTS_VALUE) {
        base_seconds =
            timestamp *
            av_q2d(
                stream->time_base
            );
    }

    double packet_duration = 0.0;

    if (packet->duration > 0) {
        packet_duration =
            packet->duration *
            av_q2d(
                stream->time_base
            );
    }

    if (packet_duration <= 0.0) {
        packet_duration = 5.0;
    }

    /*
     * Direct Matroska SubRip path.
     */
    if (
        slot->codec_id ==
        AV_CODEC_ID_SUBRIP
    ) {
        if (
            !packet->data ||
            packet->size <= 0
        ) {
            return;
        }

        size_t copy_size =
            (size_t)packet->size;

        if (
            copy_size >=
            PROSPERO_EMBEDDED_SUBTITLE_TEXT_SIZE
        ) {
            copy_size =
                PROSPERO_EMBEDDED_SUBTITLE_TEXT_SIZE - 1;
        }

        char raw_text[
            PROSPERO_EMBEDDED_SUBTITLE_TEXT_SIZE
        ];

        memcpy(
            raw_text,
            packet->data,
            copy_size
        );

        raw_text[copy_size] = 0;

        char cleaned[
            PROSPERO_EMBEDDED_SUBTITLE_TEXT_SIZE
        ];

        prospero_subtitle_clean_line(
            raw_text,
            cleaned,
            sizeof(cleaned)
        );

        if (cleaned[0]) {
            if (primary) {
                dbg_sub_added++;
            }

            prospero_embedded_subtitle_add_cue(
                slot,
                base_seconds,
                base_seconds + packet_duration,
                cleaned
            );
        } else if (primary) {
            dbg_sub_blank++;
        }

        return;
    }

    if (!*slot->ctx) {
        return;
    }

    AVSubtitle subtitle;

    memset(
        &subtitle,
        0,
        sizeof(subtitle)
    );

    subtitle.pts =
        AV_NOPTS_VALUE;

    int got_subtitle = 0;

    int result =
        avcodec_decode_subtitle2(
            *slot->ctx,
            &subtitle,
            &got_subtitle,
            packet
        );

    if (
        result < 0 ||
        !got_subtitle
    ) {
        avsubtitle_free(
            &subtitle
        );

        return;
    }

    if (
        subtitle.pts !=
        AV_NOPTS_VALUE
    ) {
        base_seconds =
            (double)subtitle.pts /
            (double)AV_TIME_BASE;
    }

    double start_seconds =
        base_seconds +
        subtitle.start_display_time /
            1000.0;

    double end_seconds =
        base_seconds +
        subtitle.end_display_time /
            1000.0;

    /* #385: the cue is in the file's clock, the player counts from 0. */
    start_seconds -= evo_media_start_seconds();
    end_seconds -= evo_media_start_seconds();

    if (
        end_seconds <= start_seconds ||
        end_seconds - start_seconds >
            120.0
    ) {
        end_seconds =
            start_seconds +
            packet_duration;
    }

    if (end_seconds <= start_seconds) {
        end_seconds =
            start_seconds + 5.0;
    }

    if (prospero_embedded_subtitle_is_bitmap(slot->codec_id)) {
        prospero_sub_slot_add_bitmap(
            slot,
            &subtitle,
            start_seconds,
            end_seconds
        );

        avsubtitle_free(
            &subtitle
        );

        return;
    }

    char text[
        PROSPERO_EMBEDDED_SUBTITLE_TEXT_SIZE
    ];

    prospero_embedded_subtitle_extract_text(
        &subtitle,
        text,
        sizeof(text)
    );

    if (text[0]) {
        prospero_embedded_subtitle_add_cue(
            slot,
            start_seconds,
            end_seconds,
            text
        );
    }

    avsubtitle_free(
        &subtitle
    );
}


static void prospero_sub_slot_decode(
    ProsperoSubSlot *slot,
    AVPacket *packet
) {
    /* Read unlocked on purpose: a stale value only costs one needless lock,
     * or one packet left for the next demux pass after a switch. */
    if (packet->stream_index != *slot->stream_index) {
        return;
    }

    pthread_mutex_lock(
        &slot->state_mutex
    );

    prospero_sub_slot_decode_locked(
        slot,
        packet
    );

    pthread_mutex_unlock(
        &slot->state_mutex
    );
}


void prospero_embedded_subtitle_decode_packet(
    AVPacket *packet
) {
    if (!packet) {
        return;
    }

    prospero_sub_slot_decode(SUB_PRIMARY, packet);
    prospero_sub_slot_decode(SUB_SECONDARY, packet);
}


static int prospero_sub_slot_text_at(
    ProsperoSubSlot *slot,
    double position,
    char *output,
    size_t output_size
) {
    if (
        !output ||
        output_size == 0
    ) {
        return 0;
    }

    output[0] = 0;

    pthread_mutex_lock(
        &slot->ring_mutex
    );

    const ProsperoEmbeddedSubtitleCue *
        selected = NULL;

    for (
        int offset = 0;
        offset <
            *slot->count;
        offset++
    ) {
        int index =
            (
                slot->head +
                offset
            ) %
            PROSPERO_EMBEDDED_SUBTITLE_MAX_CUES;

        const ProsperoEmbeddedSubtitleCue *cue =
            &slot->cues[
                index
            ];

        if (
            position >= cue->start_seconds &&
            position <= cue->end_seconds
        ) {
            if (
                !selected ||
                cue->start_seconds >
                    selected->start_seconds
            ) {
                selected = cue;
            }
        }
    }

    if (selected) {
        snprintf(
            output,
            output_size,
            "%s",
            selected->text
        );
    }

    pthread_mutex_unlock(
        &slot->ring_mutex
    );

    return output[0] != 0;
}


int prospero_embedded_subtitle_text_at(
    double position,
    char *output,
    size_t output_size
) {
    return prospero_sub_slot_text_at(
        SUB_PRIMARY,
        position,
        output,
        output_size
    );
}


/*
 * The picture subtitle showing at `position`, for the render thread. The pixels
 * are copied into a buffer the render side owns when the cue changes, so the
 * demux thread recycling its ring never frees what is being drawn.
 */
int prospero_embedded_subtitle_image_at(
    double position,
    ProsperoSubtitleImage *out
) {
    static uint32_t *view = NULL;
    static size_t view_cap = 0;
    static uint32_t view_serial = 0;
    static ProsperoSubtitleImage view_info;

    if (!out) {
        return 0;
    }

    ProsperoSubSlot *slot = SUB_PRIMARY;
    int found = 0;

    pthread_mutex_lock(
        &slot->ring_mutex
    );

    const ProsperoBitmapCue *selected = NULL;
    slot->bitmap_shown_at = position;

    for (int i = 0; i < PROSPERO_BITMAP_CUES; i++) {
        const ProsperoBitmapCue *cue = &slot->bitmaps[i];

        if (
            cue->index &&
            position >= cue->start_seconds &&
            position < cue->end_seconds &&
            (!selected || cue->serial > selected->serial)
        ) {
            selected = cue;
        }
    }

    if (selected) {
        if (selected->serial != view_serial || !view) {
            size_t need =
                (size_t)selected->w * (size_t)selected->h;

            if (need > view_cap) {
                uint32_t *grown =
                    realloc(view, need * sizeof(uint32_t));

                if (grown) {
                    view = grown;
                    view_cap = need;
                }
            }

            if (need <= view_cap && view) {
                for (size_t k = 0; k < need; k++)
                    view[k] = selected->palette[selected->index[k]];
                view_serial = selected->serial;
                view_info.pixels = view;
                view_info.x = selected->x;
                view_info.y = selected->y;
                view_info.w = selected->w;
                view_info.h = selected->h;
                view_info.canvas_w = selected->canvas_w;
                view_info.canvas_h = selected->canvas_h;
            } else {
                selected = NULL;
            }
        }

        if (selected) {
            *out = view_info;
            found = 1;
        }
    }

    pthread_mutex_unlock(
        &slot->ring_mutex
    );

    return found;
}

/* PROSPERO_EMBEDDED_SUBTITLE_MODULE_END */
/* PROSPERO_SRT_MODULE_START */

#define PROSPERO_SUBTITLE_MAX_CUES 32768

typedef struct {
    double start_seconds;
    double end_seconds;
    uint32_t offset;
    uint32_t length;
} SubtitleEntry;

typedef struct {
    SubtitleEntry *cues;
    int *by_start;
    double *prefix_end;
    char *text;
    int count;
    int refs;
} SubtitleSnapshot;

static pthread_mutex_t s_external_mutex = PTHREAD_MUTEX_INITIALIZER;
static SubtitleSnapshot *s_external;

static void subtitle_snapshot_free(SubtitleSnapshot *snapshot) {
    free(snapshot->by_start);
    free(snapshot->prefix_end);
    free(snapshot->cues);
    free(snapshot->text);
    free(snapshot);
}

static void subtitle_sort_ids(SubtitleSnapshot *snapshot, int *tmp, int lo, int hi) {
    if (hi - lo < 2) return;
    int mid = lo + (hi - lo) / 2;
    subtitle_sort_ids(snapshot, tmp, lo, mid);
    subtitle_sort_ids(snapshot, tmp, mid, hi);

    int *ids = snapshot->by_start;
    const SubtitleEntry *cues = snapshot->cues;
    if (cues[ids[mid - 1]].start_seconds <= cues[ids[mid]].start_seconds) return;

    /* Taking the left cue on ties preserves file order. */
    int left = lo, right = mid;
    for (int i = lo; i < hi; ++i) {
        if (right == hi || (left < mid &&
            cues[ids[left]].start_seconds <= cues[ids[right]].start_seconds))
            tmp[i] = ids[left++];
        else
            tmp[i] = ids[right++];
    }
    memcpy(ids + lo, tmp + lo, (size_t)(hi - lo) * sizeof(*ids));
}

static int subtitle_build_index(SubtitleSnapshot *snapshot) {
    int n = snapshot->count;
    snapshot->by_start = malloc((size_t)n * sizeof(*snapshot->by_start));
    if (!snapshot->by_start) return 0;
    int *tmp = malloc((size_t)n * sizeof(*tmp));
    if (!tmp) return 0;
    for (int i = 0; i < n; ++i) snapshot->by_start[i] = i;
    subtitle_sort_ids(snapshot, tmp, 0, n);
    free(tmp);

    snapshot->prefix_end = malloc((size_t)n * sizeof(*snapshot->prefix_end));
    if (!snapshot->prefix_end) return 0;
    double latest = snapshot->cues[snapshot->by_start[0]].end_seconds;
    for (int i = 0; i < n; ++i) {
        double end = snapshot->cues[snapshot->by_start[i]].end_seconds;
        if (end > latest) latest = end;
        snapshot->prefix_end[i] = latest;
    }
    return 1;
}

/* The published pointer owns one reference. Long scans take another so
 * they can run without blocking the audio and render threads. */
static SubtitleSnapshot *subtitle_snapshot_acquire(void) {
    pthread_mutex_lock(&s_external_mutex);
    SubtitleSnapshot *snapshot = s_external;
    if (snapshot) snapshot->refs++;
    pthread_mutex_unlock(&s_external_mutex);
    return snapshot;
}

static void subtitle_snapshot_release(SubtitleSnapshot *snapshot) {
    if (!snapshot) return;
    pthread_mutex_lock(&s_external_mutex);
    int last = --snapshot->refs == 0;
    pthread_mutex_unlock(&s_external_mutex);
    if (last) subtitle_snapshot_free(snapshot);
}

static void subtitle_snapshot_publish(SubtitleSnapshot *snapshot) {
    pthread_mutex_lock(&s_external_mutex);
    SubtitleSnapshot *old = s_external;
    s_external = snapshot;
    pthread_mutex_unlock(&s_external_mutex);
    subtitle_snapshot_release(old);
}

int prospero_subtitle_count(void) {
    pthread_mutex_lock(&s_external_mutex);
    int count = s_external ? s_external->count : 0;
    pthread_mutex_unlock(&s_external_mutex);
    return count;
}

int prospero_subtitle_enabled = 1;
int prospero_subtitle_face = 2;  /* 1 SMALL, 2 MEDIUM (DEFAULT), 3 LARGE, 4 EXTRA LARGE (#231) */

static char prospero_subtitle_path[512] = {0};

const char *prospero_subtitle_external_path(void) {
    return prospero_subtitle_path;
}


/* What the external track is, for the picker ("Italiano · ONLINE"); "" = a
 * plain sidecar SRT. */
char prospero_subtitle_external_label[96] = {0};

void prospero_subtitle_clear(void) {
    /* Media change or stop: an analysis of the old file must not land on the
     * new one, and its offset/ratio belong to the old SRT too. */
    evo_subsync_cancel();
    subtitle_snapshot_publish(NULL);
    prospero_subtitle_path[0] = 0;
    prospero_subtitle_external_label[0] = 0;
    prospero_subtitle_delay_ms = 0;
    prospero_subtitle_time_scale = 1.0;
    prospero_secondary_delay_ms = 0;
}


void prospero_subtitle_unload_external(void) {
    prospero_subtitle_clear();
    prospero_subtitle_use_external = 0;
    prospero_subtitle_enabled = 0;
}


void prospero_subtitle_trim(
    char *text
) {
    if (!text) {
        return;
    }

    size_t length =
        strlen(text);

    while (
        length > 0 &&
        (
            text[length - 1] == '\r' ||
            text[length - 1] == '\n' ||
            text[length - 1] == ' ' ||
            text[length - 1] == '\t'
        )
    ) {
        text[--length] = 0;
    }

    size_t start = 0;

    while (
        text[start] == ' ' ||
        text[start] == '\t'
    ) {
        start++;
    }

    if (start > 0) {
        memmove(
            text,
            text + start,
            strlen(text + start) + 1
        );
    }
}


static int prospero_subtitle_parse_timing(
    const char *line,
    double *start_seconds,
    double *end_seconds
) {
    int start_hour = 0;
    int start_minute = 0;
    int start_second = 0;
    int start_millisecond = 0;

    int end_hour = 0;
    int end_minute = 0;
    int end_second = 0;
    int end_millisecond = 0;

    char start_separator = 0;
    char end_separator = 0;

    int matched =
        sscanf(
            line,
            "%d:%d:%d%c%d --> %d:%d:%d%c%d",
            &start_hour,
            &start_minute,
            &start_second,
            &start_separator,
            &start_millisecond,
            &end_hour,
            &end_minute,
            &end_second,
            &end_separator,
            &end_millisecond
        );

    if (matched != 10) {
        return 0;
    }

    if (
        (
            start_separator != ',' &&
            start_separator != '.'
        ) ||
        (
            end_separator != ',' &&
            end_separator != '.'
        )
    ) {
        return 0;
    }

    *start_seconds =
        start_hour * 3600.0 +
        start_minute * 60.0 +
        start_second +
        start_millisecond / 1000.0;

    *end_seconds =
        end_hour * 3600.0 +
        end_minute * 60.0 +
        end_second +
        end_millisecond / 1000.0;

    return (
        *end_seconds >=
        *start_seconds
    );
}


/*
 * Bytes of the next UTF-8 character in `text` if the complete character fits
 * in `available` bytes, or 0 when it does not. Malformed bytes count as one
 * byte so callers always make progress, and probing stops at the NUL.
 */
static size_t subtitle_utf8_char_length(
    const char *text,
    size_t available
) {
    if (
        !text ||
        available == 0 ||
        !text[0]
    ) {
        return 0;
    }

    unsigned char lead =
        (unsigned char)text[0];

    size_t length = 1;

    if (lead < 0x80) {
        length = 1;
    } else if (
        lead >= 0xC2 &&
        lead <= 0xDF
    ) {
        unsigned char second =
            (unsigned char)text[1];

        if (
            second >= 0x80 &&
            second <= 0xBF
        ) {
            length = 2;
        }
    } else if (
        lead >= 0xE0 &&
        lead <= 0xEF
    ) {
        unsigned char second =
            (unsigned char)text[1];

        int second_ok =
            lead == 0xE0
                ? (second >= 0xA0 && second <= 0xBF)
                : lead == 0xED
                    ? (second >= 0x80 && second <= 0x9F)
                    : (second >= 0x80 && second <= 0xBF);

        if (second_ok) {
            unsigned char third =
                (unsigned char)text[2];

            if (
                third >= 0x80 &&
                third <= 0xBF
            ) {
                length = 3;
            }
        }
    } else if (
        lead >= 0xF0 &&
        lead <= 0xF4
    ) {
        unsigned char second =
            (unsigned char)text[1];

        int second_ok =
            lead == 0xF0
                ? (second >= 0x90 && second <= 0xBF)
                : lead == 0xF4
                    ? (second >= 0x80 && second <= 0x8F)
                    : (second >= 0x80 && second <= 0xBF);

        if (second_ok) {
            unsigned char third =
                (unsigned char)text[2];

            if (
                third >= 0x80 &&
                third <= 0xBF
            ) {
                unsigned char fourth =
                    (unsigned char)text[3];

                if (
                    fourth >= 0x80 &&
                    fourth <= 0xBF
                ) {
                    length = 4;
                }
            }
        }
    }

    if (length > available) {
        return 0;
    }

    return length;
}


static void prospero_subtitle_clean_line(
    const char *input,
    char *output,
    size_t output_size
) {
    if (
        !input ||
        !output ||
        output_size == 0
    ) {
        return;
    }

    size_t write_index = 0;
    int drawing = 0;   /* ASS \p1..: the text is vector drawing commands */

    for (
        size_t index = 0;
        input[index] && /* NOSONAR: input is NUL-terminated */
        write_index + 1 < output_size;
        index++
    ) {
        unsigned char value =
            (unsigned char)input[index];

        /* An HTML-style tag is '<' then a letter or '/', closed by '>'.
         * Any other '<' is text ("I <3 you", "2 < 3"). */
        if (value == '<') {
            unsigned char next = (unsigned char)input[index + 1];
            const char *close = strchr(input + index + 1, '>');
            if (close && (next == '/' || isalpha(next))) {
                index = (size_t)(close - input);
                continue;
            }
        }

        /* An ASS override block {...}: dropped, but \p<n> inside it turns
         * drawing mode on (n > 0) or off (0). */
        if (value == '{') {
            const char *close = strchr(input + index + 1, '}');
            if (close) {
                for (const char *c = input + index + 1; c + 2 <= close; c++)
                    if (c[0] == '\\' && c[1] == 'p' && isdigit((unsigned char)c[2]))
                        drawing = c[2] != '0';
                index = (size_t)(close - input);
                continue;
            }
        }

        if (drawing) {
            continue;
        }

        if (
            value == '\\' &&
            (
                input[index + 1] == 'N' ||
                input[index + 1] == 'n'
            )
        ) {
            output[write_index++] = '\n';
            index++;
            continue;
        }

        if (
            value == '\\' &&
            input[index + 1] == 'h'
        ) {
            output[write_index++] = ' ';
            index++;
            continue;
        }

        if (
            strncmp(
                input + index,
                "&amp;",
                5
            ) == 0
        ) {
            output[write_index++] = '&';
            index += 4;
            continue;
        }

        if (
            strncmp(
                input + index,
                "&lt;",
                4
            ) == 0
        ) {
            output[write_index++] = '<';
            index += 3;
            continue;
        }

        if (
            strncmp(
                input + index,
                "&gt;",
                4
            ) == 0
        ) {
            output[write_index++] = '>';
            index += 3;
            continue;
        }

        if (
            strncmp(
                input + index,
                "&nbsp;",
                6
            ) == 0
        ) {
            output[write_index++] = ' ';
            index += 5;
            continue;
        }

        /*
         * Normalize common UTF-8 punctuation to characters supported
         * by the current UI font.
         */
        if (
            value == 0xE2 &&
            (unsigned char)input[index + 1] == 0x80
        ) {
            unsigned char third =
                (unsigned char)input[index + 2];

            if (
                third == 0x98 ||
                third == 0x99
            ) {
                output[write_index++] = '\'';
                index += 2;
                continue;
            }

            if (
                third == 0x9C ||
                third == 0x9D
            ) {
                output[write_index++] = '"';
                index += 2;
                continue;
            }

            if (
                third == 0x93 ||
                third == 0x94
            ) {
                output[write_index++] = '-';
                index += 2;
                continue;
            }

            if (third == 0xA6) {
                if (
                    write_index + 3 >=
                    output_size
                ) {
                    break;
                }

                output[write_index++] = '.';
                output[write_index++] = '.';
                output[write_index++] = '.';

                index += 2;
                continue;
            }
        }

        if (
            value == 0xC2 &&
            (unsigned char)input[index + 1] == 0xA0
        ) {
            output[write_index++] = ' ';
            index++;
            continue;
        }

        /*
         * #81: pass UTF-8 through untouched. The old code folded every byte
         * >= 128 to '?' because the bitmap caption font was ASCII-only; the
         * kit's caption overlay renders real Unicode (the Noto fallback and
         * complex-script faces). Copy a whole sequence at a time, and stop when it does not
         * fit so a later ASCII byte cannot be spliced after the dropped
         * character. The curly-quote / dash / ellipsis normalisation above
         * still runs (harmless, and keeps lines compact).
         */
        {
            size_t length =
                subtitle_utf8_char_length(
                    input + index,
                    output_size - 1 - write_index
                );

            if (length == 0) {
                break;
            }

            if (length > 1) {
                memcpy(
                    output + write_index,
                    input + index,
                    length
                );

                write_index += length;
                index += length - 1;
                continue;
            }

            if (value == '\t') {
                value = ' ';
            }

            output[write_index++] =
                (char)value;
        }
    }

    output[write_index] = 0;
    prospero_subtitle_trim(output);
}


static void prospero_subtitle_append_text(
    char *destination,
    size_t destination_size,
    const char *line
) {
    if (
        !destination ||
        !line ||
        destination_size == 0
    ) {
        return;
    }

    size_t used =
        strlen(destination);

    if (used >= destination_size) {
        return;
    }

    size_t capacity =
        destination_size - 1 - used;

    size_t first_length =
        subtitle_utf8_char_length(
            line,
            capacity
        );

    if (first_length == 0) {
        return;
    }

    if (used > 0) {
        if (first_length + 1 > capacity) {
            return;
        }

        destination[used++] = '\n';
        capacity--;
    }

    size_t index = 0;

    while (line[index]) {
        size_t length =
            subtitle_utf8_char_length(
                line + index,
                capacity
            );

        if (length == 0) {
            break;
        }

        memcpy(
            destination + used,
            line + index,
            length
        );

        used += length;
        index += length;
        capacity -= length;
    }

    destination[used] = 0;
}


static int prospero_subtitle_sidecar_path(
    const char *media_path,
    char *output,
    size_t output_size,
    const char *extension
) {
    if (
        !media_path ||
        !media_path[0] ||
        !output ||
        output_size == 0
    ) {
        return 0;
    }

    snprintf(
        output,
        output_size,
        "%s",
        media_path
    );

    char *last_slash =
        strrchr(output, '/');

    char *last_dot =
        strrchr(output, '.');

    if (
        last_dot &&
        (
            !last_slash ||
            last_dot > last_slash
        )
    ) {
        *last_dot = 0;
    }

    size_t used =
        strlen(output);

    if (
        used + strlen(extension) + 1 >
        output_size
    ) {
        return 0;
    }

    strcat(
        output,
        extension
    );

    return 1;
}


/* A subtitle file read into memory as UTF-8 (#128), handed out a line at a time. */
typedef struct {
    char *text;
    size_t pos;
} SubtitleText;

static int subtitle_text_open(SubtitleText *t, const char *path) {
    t->text = NULL;
    t->pos = 0;

    size_t cap = 64 * 1024;
    size_t len = 0;
    unsigned char *raw = NULL;

    /* #217: a subtitle next to a video on an NTFS drive (ntfs:// path). */
    if (evo_ntfs_is_url(path)) {
        if (evo_ntfs_read_file(path, &raw, &len, 8u * 1024u * 1024u) != 0) {
            return 0;
        }
        goto have_raw;
    }

    FILE *file = fopen(path, "rb");

    if (!file) {
        return 0;
    }

    raw = (unsigned char *)malloc(cap);

    while (raw) {
        size_t got = fread(raw + len, 1, cap - len, file);

        len += got;

        if (len < cap) {
            break;
        }

        if (cap >= 8u * 1024u * 1024u) {
            break; /* far larger than any subtitle file */
        }

        cap *= 2;

        unsigned char *bigger = (unsigned char *)realloc(raw, cap);

        if (!bigger) {
            free(raw);
            raw = NULL;
        } else {
            raw = bigger;
        }
    }

    fclose(file);

have_raw:
    if (!raw) {
        return 0;
    }

    const char *name = NULL;

    t->text = evo_charset_to_utf8(raw, len, path, &name);
    free(raw);

    if (!t->text) {
        return 0;
    }

    evo_boot_log("subtitles: %s read as %s", path, name ? name : "?");

    return 1;
}

/* fgets() over the converted text: one line, newline kept, NUL-terminated. */
static char *subtitle_text_gets(char *line, size_t size, SubtitleText *t) {
    if (!t->text || !t->text[t->pos] || size < 2) {
        return NULL;
    }

    size_t start = t->pos;
    size_t end = start;

    while (t->text[end] && t->text[end] != '\n') {
        end++;
    }

    if (t->text[end] == '\n') {
        end++;
    }

    t->pos = end;

    size_t n = 0;
    size_t index = start;

    while (index < end) {
        size_t length =
            subtitle_utf8_char_length(
                t->text + index,
                size - 1 - n
            );

        if (length == 0) {
            break;
        }

        memcpy(line + n, t->text + index, length);

        n += length;
        index += length;
    }

    if (
        n > 0 &&
        line[n - 1] == '\r' &&
        index < end &&
        t->text[index] == '\n'
    ) {
        n--;
    }

    line[n] = 0;
    return line;
}

static void subtitle_text_close(SubtitleText *t) {
    free(t->text);
    t->text = NULL;
}

static int prospero_subtitle_load_file(
    const char *path
) {
    /*
     * #128: read the whole file and turn it into UTF-8 first. Sidecars come in
     * UTF-16 and in legacy code pages (Windows-1251/1253/1255/1256, TIS-620,
     * GBK, Big5, Shift-JIS, EUC-KR); the lines below then read the UTF-8 text.
     */
    SubtitleText src;

    if (!subtitle_text_open(&src, path)) {
        return 0;
    }

    /* Timing lines and separators leave room for the string terminators.
     * The decoded input is bounded by the 8 MiB source and UTF-8 conversion. */
    size_t arena_size = strlen(src.text) + 1;
    SubtitleSnapshot *snapshot = malloc(sizeof(*snapshot));
    if (!snapshot) {
        subtitle_text_close(&src);
        return 0;
    }
    *snapshot = (SubtitleSnapshot){ .refs = 1, .text = malloc(arena_size) };
    if (!snapshot->text) goto failed;

    size_t used = 0;
    int capacity = 0;
    char line[1024];

    while (subtitle_text_gets(line, sizeof(line), &src)) {
        prospero_subtitle_trim(line);

        if (!line[0]) {
            continue;
        }

        char timing_line[1024];

        if (strstr(line, "-->")) {
            snprintf(
                timing_line,
                sizeof(timing_line),
                "%s",
                line
            );
        } else {
            if (
                !subtitle_text_gets(timing_line, sizeof(timing_line), &src)
            ) {
                break;
            }

            prospero_subtitle_trim(
                timing_line
            );

            if (
                !strstr(
                    timing_line,
                    "-->"
                )
            ) {
                continue;
            }
        }

        double start_seconds = 0.0;
        double end_seconds = 0.0;

        if (
            !prospero_subtitle_parse_timing(
                timing_line,
                &start_seconds,
                &end_seconds
            )
        ) {
            continue;
        }

        char text[PROSPERO_SUBTITLE_TEXT_SIZE] = {0};

        while (
            subtitle_text_gets(line, sizeof(line), &src)
        ) {
            prospero_subtitle_trim(line);

            if (!line[0]) {
                break;
            }

            char cleaned[
                PROSPERO_SUBTITLE_TEXT_SIZE
            ];

            prospero_subtitle_clean_line(
                line,
                cleaned,
                sizeof(cleaned)
            );

            if (cleaned[0]) {
                prospero_subtitle_append_text(
                    text,
                    sizeof(text),
                    cleaned
                );
            }
        }

        if (!text[0]) continue;

        size_t length = strlen(text) + 1;
        if (length > arena_size - used) goto failed;
        if (snapshot->count == capacity) {
            /* Reject oversized files instead of publishing a partial track. */
            if (capacity >= PROSPERO_SUBTITLE_MAX_CUES) goto failed;
            capacity = capacity ? capacity * 2 : 128;
            SubtitleEntry *entries = realloc(snapshot->cues, (size_t)capacity * sizeof(*entries));
            if (!entries) goto failed;
            snapshot->cues = entries;
        }
        memcpy(snapshot->text + used, text, length);
        snapshot->cues[snapshot->count++] = (SubtitleEntry){
            start_seconds, end_seconds, (uint32_t)used, (uint32_t)length
        };
        used += length;
    }

    int count = snapshot->count;
    if (!count) goto failed;
    subtitle_text_close(&src);
    if (!subtitle_build_index(snapshot)) goto failed;
    snprintf(
        prospero_subtitle_path,
        sizeof(prospero_subtitle_path),
        "%s",
        path
    );

    subtitle_snapshot_publish(snapshot);
    return count;

failed:
    subtitle_text_close(&src);
    subtitle_snapshot_free(snapshot);
    return 0;
}


int prospero_subtitle_load_file_quiet(const char *path) {
    return prospero_subtitle_load_file(path);
}


int prospero_subtitle_load_external(const char *path) {
    int count = prospero_subtitle_load_file(path);

    if (count > 0) {
        char message[96];

        snprintf(message, sizeof(message), "Loaded %d cues", count);
        toast("SUBTITLES", message);
    }

    return count;
}


int prospero_subtitle_load_for_media(
    const char *media_path
) {
    prospero_subtitle_clear();

    char sidecar_path[512];

    /* Scanned best-first, so downloaded language sidecars auto-load:
     *   1. <movie>.<your SUBTITLE LANGUAGE>.srt     (e.g. Movie.en.srt)
     *   2. <movie>.srt                              (the classic sidecar)
     *   3. <movie>.<anything>.srt (first found)
     * Increments (Movie.en.2.srt) rank like their base language, newest
     * numbered file first is NOT tracked - the plain language name wins. */
    const char *pref = evo_langpref_subtitle();
    char pref3[4] = {0};
    int have_pref = pref && pref[0] && evo_lang_normalize(pref, pref3) != 0;

    int best_count = 0;
    char best_path[512] = {0};
    int best_rank = -1;

    /* rank a sidecar candidate's suffix (".srt" / ".en.srt" / ".en.2.srt") */
    #define SUFFIX_RANK(rest_) ({                                          \
        int _r = 1;                                                             \
        if (strcasecmp((rest_), ".srt") == 0)       \
            _r = 10;                                                            \
        else if ((rest_)[0] == '.') {                                           \
            char tag[16];                                                       \
            int ti = 0;                                                         \
            const char *q = (rest_) + 1;                                        \
            while (*q && *q != '.' && ti < 15) tag[ti++] = *q++;                \
            tag[ti] = 0;                                                        \
            if (have_pref && evo_lang_is(tag, pref3))                           \
                _r = 20;                                                        \
            else if (strcasecmp(tag, "en") == 0)                                \
                _r = 5;                                                         \
        }                                                                       \
        _r;                                                                     \
    })

    if (media_path && media_path[0] == '/') {
        const char *slash = strrchr(media_path, '/');
        if (slash && slash[1]) {
            char stem[256];
            snprintf(stem, sizeof stem, "%s", slash + 1);
            char *dot = strrchr(stem, '.');
            if (dot && dot != stem) *dot = 0;
            char dir[600];
            snprintf(dir, sizeof dir, "%.*s", (int)(slash - media_path + 1), media_path);

            evo_dir_t *d = evo_opendir(dir);
            if (d) {
                struct dirent *e;
                while ((e = evo_readdir(d)) != NULL) {
                    const char *name = e->d_name;
                    const char *suffix = evo_srt_sidecar_suffix(name, stem);
                    if (!suffix) continue;
                    int r = SUFFIX_RANK(suffix);
                    if (r > best_rank) {
                        best_rank = r;
                        snprintf(best_path, sizeof best_path, "%s%s", dir, name);
                        if (r >= 20) break;   /* the preferred language: done */
                    }
                }
                evo_closedir(d);
            }
        }
    }
    #undef SUFFIX_RANK

    /* fall back to the classic exact sidecar when the folder scan found
     * nothing (covers the .SRT case-insensitivity rules of the old code) */
    if (best_rank < 0) {
        if (prospero_subtitle_sidecar_path(media_path, sidecar_path,
                                           sizeof(sidecar_path), ".srt") ||
            prospero_subtitle_sidecar_path(media_path, sidecar_path,
                                           sizeof(sidecar_path), ".SRT")) {
            snprintf(best_path, sizeof best_path, "%s", sidecar_path);
            best_rank = 10;
        }
    }

    if (best_path[0]) {
        int count = prospero_subtitle_load_file(best_path);
        if (count > 0) {
            char message[96];
            snprintf(message, sizeof(message), "Loaded %d cues", count);
            toast("SUBTITLES", message);
            return count;
        }
    }

    prospero_subtitle_clear();
    return 0;
}


/* Caller holds s_external_mutex. Length includes the terminator. */
static void subtitle_copy_cue(int index, ProsperoSubtitleCue *out) {
    const SubtitleEntry *cue = &s_external->cues[index];
    out->start_seconds = cue->start_seconds;
    out->end_seconds = cue->end_seconds;
    memcpy(out->text, s_external->text + cue->offset, cue->length);
}

int prospero_subtitle_active_cue(double position, ProsperoSubtitleCue *out) {
    if (!out) return 0;
    pthread_mutex_lock(&s_external_mutex);
    int low = 0;
    int count = s_external ? s_external->count : 0;
    int high = count;
    int found = 0;
    /* The first prefix reaching position ends at the earliest cue that
     * hasn't expired. If it hasn't started yet, no later cue has either. */
    while (low < high) {
        int middle = low + (high - low) / 2;
        if (s_external->prefix_end[middle] < position)
            low = middle + 1;
        else
            high = middle;
    }
    if (low < count) {
        int id = s_external->by_start[low];
        if (s_external->cues[id].start_seconds <= position) {
            subtitle_copy_cue(id, out);
            found = 1;
        }
    }
    pthread_mutex_unlock(&s_external_mutex);
    return found;
}

/* PROSPERO_SRT_MODULE_END */
/* PROSPERO_SUBTITLE_CONTROLS_START */

void prospero_subtitle_toggle(void) {
    int available =
        prospero_subtitle_count() > 0 ||
        prospero_embedded_subtitle_stream_index >= 0;

    if (!available) {
        prospero_subtitle_enabled = 0;

        toast(
            "SUBTITLES",
            "NO SUPPORTED TEXT TRACK"
        );

        return;
    }

    prospero_subtitle_enabled =
        !prospero_subtitle_enabled;

    toast(
        "SUBTITLES",
        prospero_subtitle_enabled
            ? "ON"
            : "OFF"
    );

    controls_last_used_ms = now_ms();
}



static void prospero_subtitle_track_label(
    int track,
    char *output,
    size_t output_size
) {
    if (
        !output ||
        output_size == 0
    ) {
        return;
    }

    if (track < 0) {
        snprintf(
            output,
            output_size,
            "EXTERNAL SRT"
        );

        return;
    }

    if (
        !play_fmt ||
        track >= (int)play_fmt->nb_streams
    ) {
        snprintf(
            output,
            output_size,
            "EMBEDDED TEXT"
        );

        return;
    }

    AVStream *stream =
        play_fmt->streams[track];

    const char *language_name =
        "UNSPECIFIED";

    AVDictionaryEntry *language =
        av_dict_get(
            stream->metadata,
            "language",
            NULL,
            0
        );

    if (
        language &&
        language->value &&
        language->value[0]
    ) {
        language_name = language->value;
    }

    const char *codec_name =
        avcodec_get_name(
            stream->codecpar->codec_id
        );

    snprintf(
        output,
        output_size,
        "%s / %s",
        language_name,
        codec_name
            ? codec_name
            : "TEXT"
    );
}


/*
 * Switch to `track` (-1 meaning the external SRT) and carry on from where we
 * are. Selecting a subtitle stream is a demuxer-open decision, so the file is
 * reopened and seeked back to the current position rather than switched in
 * place; the pause state survives so this does not silently start playing a
 * paused film.
 *
 * Split out of the D-pad cycler so the picker performs the identical switch.
 * Cycling made sense when a file had two tracks. Retail rips carry thirty-odd
 * and cycling through them one restart at a time is unusable, so the cycler
 * is now the fallback path and the picker is the one people will use.
 */
void prospero_subtitle_apply_track(int track)
{
    char label[128];

    if (
        !play_fmt ||
        !current_media_path[0]
    ) {
        return;
    }

    prospero_subtitle_track_label(
        track,
        label,
        sizeof(label)
    );

    double position =
        resume_base_offset_seconds +
        (
            audio_ctx &&
            audio_handle >= 1
                ? audio_clock_seconds
                : video_clock_seconds
        );

    if (position < 0.0) {
        position = 0.0;
    }

    int restore_paused = player_paused;

    char playback_path[512];

    snprintf(
        playback_path,
        sizeof(playback_path),
        "%s",
        current_media_path
    );

    prospero_subtitle_requested_stream = track;

    /* The track about to become the primary cannot also be the secondary. */
    if (
        prospero_secondary_subtitle_requested == track
    ) {
        prospero_secondary_subtitle_requested =
            PROSPERO_SECONDARY_NONE;
    }

    requested_resume_seek_pos = position;
    resume_base_offset_seconds = position;

    /* Re-open at the position the picture is at, not the start of the file:
     * requested_resume_seek_pos is no longer read by the open path. */
    if (
        !start_video_playback_at(
            playback_path, position
        )
    ) {
        prospero_subtitle_requested_stream = -2;

        toast(
            "SUBTITLES",
            "TRACK CHANGE FAILED"
        );

        return;
    }

    if (restore_paused) {
        player_paused = 1;
    }

    prospero_subtitle_enabled = 1;

    toast(
        "SUBTITLES",
        label
    );

    controls_last_used_ms = now_ms();
}


/* PROSPERO_SUBTITLE_CONTROLS_END */
void prospero_subtitle_nudge_delay(int delta_ms)
{
    char msg[64];
    prospero_subtitle_delay_ms += delta_ms;
    if (prospero_subtitle_delay_ms < -PROSPERO_SUBTITLE_MAX_DELAY_MS)
        prospero_subtitle_delay_ms = -PROSPERO_SUBTITLE_MAX_DELAY_MS;
    if (prospero_subtitle_delay_ms > PROSPERO_SUBTITLE_MAX_DELAY_MS)
        prospero_subtitle_delay_ms = PROSPERO_SUBTITLE_MAX_DELAY_MS;

    if (prospero_subtitle_delay_ms == 0)
        snprintf(msg, sizeof(msg), "0 ms (sync)");
    else
        snprintf(
            msg,
            sizeof(msg),
            "%+d ms",
            prospero_subtitle_delay_ms);
    toast("SUB DELAY", msg);
    controls_last_used_ms = now_ms();
}

double prospero_subtitle_position(double clock_seconds)
{
    /* The ratio is measured against the external SRT only; embedded tracks are
     * muxed with the video and never drift. */
    double scale = prospero_subtitle_use_external
                 ? prospero_subtitle_time_scale : 1.0;
    double pos = clock_seconds * scale -
                 (double)prospero_subtitle_delay_ms / 1000.0;
    return pos < 0.0 ? 0.0 : pos;
}

/* PROSPERO_SECONDARY_SUBTITLE_START (#110) */

/*
 * The secondary track: a second line of dialogue drawn with the first, for
 * bilingual viewing. It is the external SRT or one embedded text track, never
 * the same source as the primary. What was chosen is kept per file, so a
 * reopen of the same file (audio change, primary change) keeps it and a
 * different file starts without one.
 */
int prospero_secondary_subtitle_requested = PROSPERO_SECONDARY_NONE;
int prospero_secondary_use_external = 0;
int prospero_secondary_delay_ms = 0;
int prospero_secondary_position = PROSPERO_SECONDARY_POS_STACKED;
int prospero_secondary_color = 0;
int prospero_secondary_face = 2;             /* 1 small, 2 medium, 3 large, 4 extra large */
int prospero_secondary_background = 0;       /* 0 box, 1 shadow, 2 outline, 3 none */
int prospero_subtitle_style = 0;
int prospero_subtitle_color = 0;       /* #231: white */
int prospero_subtitle_lift = 0;        /* #231: at the bottom */
int prospero_subtitle_background = 0;  /* #231: the box EVO always drew */

static char prospero_secondary_media[768] = {0};


int prospero_secondary_subtitle_active(void) {
    if (prospero_secondary_use_external) {
        /* One SRT cannot be both tracks. */
        return !prospero_subtitle_use_external &&
               prospero_subtitle_count() > 0;
    }

    return prospero_secondary_subtitle_stream_index >= 0;
}


int prospero_subtitle_wants_stream(int stream_index) {
    return stream_index >= 0 &&
           (
               stream_index == prospero_embedded_subtitle_stream_index ||
               stream_index == prospero_secondary_subtitle_stream_index
           );
}


static int prospero_secondary_stream_usable(int stream_index) {
    if (
        !play_fmt ||
        stream_index < 0 ||
        stream_index >= (int)play_fmt->nb_streams
    ) {
        return 0;
    }

    AVStream *stream =
        play_fmt->streams[stream_index];

    return stream &&
           stream->codecpar &&
           stream->codecpar->codec_type ==
               AVMEDIA_TYPE_SUBTITLE &&
           prospero_embedded_subtitle_supported(
               stream->codecpar->codec_id
           );
}


/* The secondary gives up its track without a word: the primary is taking it. */
static void prospero_secondary_drop(void) {
    prospero_secondary_subtitle_requested =
        PROSPERO_SECONDARY_NONE;
    prospero_secondary_use_external = 0;
    prospero_secondary_delay_ms = 0;
    prospero_sub_slot_close(SUB_SECONDARY);
}


int prospero_secondary_subtitle_open(
    AVFormatContext *format
) {
    prospero_secondary_use_external = 0;

    if (
        strcmp(
            prospero_secondary_media,
            current_media_path
        ) != 0
    ) {
        /* A different file: the choice was made for the last one. */
        prospero_secondary_subtitle_requested =
            PROSPERO_SECONDARY_NONE;
        prospero_secondary_media[0] = 0;
    }

    int wanted =
        prospero_secondary_subtitle_requested;

    if (
        !format ||
        wanted == PROSPERO_SECONDARY_NONE
    ) {
        return 0;
    }

    if (wanted < 0) {
        if (
            prospero_subtitle_count() > 0 &&
            !prospero_subtitle_use_external
        ) {
            prospero_secondary_use_external = 1;
            return 1;
        }

        return 0;
    }

    if (
        !prospero_secondary_stream_usable(wanted) ||
        (
            !prospero_subtitle_use_external &&
            wanted == prospero_embedded_subtitle_stream_index
        )
    ) {
        return 0;
    }

    return prospero_sub_slot_start(
        SUB_SECONDARY,
        format,
        wanted,
        "SECONDARY SUBTITLES"
    );
}


int prospero_secondary_subtitle_select(int track) {
    if (track == PROSPERO_SECONDARY_NONE) {
        prospero_secondary_drop();

        toast(
            "SECONDARY SUBTITLES",
            "OFF"
        );

        return 1;
    }

    if (
        !play_fmt ||
        !current_media_path[0]
    ) {
        return 0;
    }

    if (track == -1) {
        if (prospero_subtitle_count() <= 0) {
            toast(
                "SECONDARY SUBTITLES",
                "NO EXTERNAL SRT"
            );

            return 0;
        }

        if (prospero_subtitle_use_external) {
            toast(
                "SECONDARY SUBTITLES",
                "THE SRT IS THE PRIMARY TRACK"
            );

            return 0;
        }

        prospero_sub_slot_close(SUB_SECONDARY);
        prospero_secondary_use_external = 1;

        toast(
            "SECONDARY SUBTITLES",
            "EXTERNAL SRT"
        );
    } else {
        if (!prospero_secondary_stream_usable(track)) {
            toast(
                "SECONDARY SUBTITLES",
                "NOT A TEXT TRACK"
            );

            return 0;
        }

        if (
            !prospero_subtitle_use_external &&
            track == prospero_embedded_subtitle_stream_index
        ) {
            toast(
                "SECONDARY SUBTITLES",
                "THAT IS THE PRIMARY TRACK"
            );

            return 0;
        }

        prospero_secondary_use_external = 0;

        if (
            !prospero_sub_slot_start(
                SUB_SECONDARY,
                play_fmt,
                track,
                "SECONDARY SUBTITLES"
            )
        ) {
            return 0;
        }
    }

    prospero_secondary_subtitle_requested = track;

    snprintf(
        prospero_secondary_media,
        sizeof(prospero_secondary_media),
        "%s",
        current_media_path
    );

    /* A different track has its own timing. */
    prospero_secondary_delay_ms = 0;
    prospero_subtitle_enabled = 1;
    controls_last_used_ms = now_ms();

    return 1;
}


void prospero_secondary_nudge_delay(int delta_ms) {
    char msg[64];

    prospero_secondary_delay_ms += delta_ms;

    if (prospero_secondary_delay_ms < -PROSPERO_SUBTITLE_MAX_DELAY_MS)
        prospero_secondary_delay_ms = -PROSPERO_SUBTITLE_MAX_DELAY_MS;
    if (prospero_secondary_delay_ms > PROSPERO_SUBTITLE_MAX_DELAY_MS)
        prospero_secondary_delay_ms = PROSPERO_SUBTITLE_MAX_DELAY_MS;

    if (prospero_secondary_delay_ms == 0)
        snprintf(msg, sizeof(msg), "0 ms (sync)");
    else
        snprintf(
            msg,
            sizeof(msg),
            "%+d ms",
            prospero_secondary_delay_ms);

    toast("2ND SUB DELAY", msg);
    controls_last_used_ms = now_ms();
}


int prospero_secondary_subtitle_text_at(
    double clock_seconds,
    char *output,
    size_t output_size
) {
    if (
        !output ||
        output_size == 0
    ) {
        return 0;
    }

    output[0] = 0;

    if (!prospero_secondary_subtitle_active()) {
        return 0;
    }

    /* The SRT's framerate ratio applies to whichever track is the SRT. */
    double scale = prospero_secondary_use_external
                 ? prospero_subtitle_time_scale : 1.0;
    double position = clock_seconds * scale -
                      (double)prospero_secondary_delay_ms / 1000.0;

    if (position < 0.0) {
        position = 0.0;
    }

    if (prospero_secondary_use_external) {
        ProsperoSubtitleCue cue;

        if (prospero_subtitle_active_cue(position, &cue)) {
            snprintf(
                output,
                output_size,
                "%s",
                cue.text
            );
        }
    } else {
        prospero_sub_slot_text_at(
            SUB_SECONDARY,
            position,
            output,
            output_size
        );
    }

    return output[0] != 0;
}

static void clean_sample_str(char *str) {
    if (!str) return;
    for (char *p = str; *p; p++) {
        if (*p == '\r' || *p == '\n' || *p == '\t') *p = ' ';
    }
    char *dst = str;
    int space = 1;
    for (char *src = str; *src; src++) {
        if (*src == ' ') {
            if (!space) { *dst++ = ' '; space = 1; }
        } else {
            *dst++ = *src;
            space = 0;
        }
    }
    if (dst > str && *(dst - 1) == ' ') dst--;
    *dst = '\0';
}

/* The subtitle picker's preview lines come only from cues playback has
 * already decoded (prospero_embedded_subtitle_add_cue feeds the sample pool).
 * It used to re-open the media file here, on the UI thread, and read up to 500
 * subtitle packets when the pool was empty. A picture track (PGS, DVD, DVB)
 * never yields text, so on a large Blu-ray remux that read scanned gigabytes
 * of the file and the app froze until the system killed it (#266, #279). */

int prospero_subtitle_get_cue_count(int is_secondary) {
    if (is_secondary) {
        if (!prospero_secondary_subtitle_active()) return 0;
        if (prospero_secondary_use_external) {
            return prospero_subtitle_count();
        }
        if (prospero_secondary_subtitle_stream_index >= 0) {
            pthread_mutex_lock(&prospero_sub_slot[1].ring_mutex);
            int cnt = *prospero_sub_slot[1].count;
            pthread_mutex_unlock(&prospero_sub_slot[1].ring_mutex);
            if (cnt > PROSPERO_EMBEDDED_SUBTITLE_MAX_CUES)
                cnt = PROSPERO_EMBEDDED_SUBTITLE_MAX_CUES;
            if (cnt > 0) return cnt;
            pthread_mutex_lock(&s_sample_pool_mutex);
            sample_pool_sync_locked(1);
            int scnt = s_sample_cue_count[1];
            pthread_mutex_unlock(&s_sample_pool_mutex);
            return scnt > 0 ? scnt : 0;
        }
        return 0;
    }

    if (prospero_subtitle_use_external) {
        return prospero_subtitle_count();
    }
    if (prospero_embedded_subtitle_stream_index >= 0) {
        pthread_mutex_lock(&prospero_sub_slot[0].ring_mutex);
        int cnt = *prospero_sub_slot[0].count;
        pthread_mutex_unlock(&prospero_sub_slot[0].ring_mutex);
        if (cnt > PROSPERO_EMBEDDED_SUBTITLE_MAX_CUES)
            cnt = PROSPERO_EMBEDDED_SUBTITLE_MAX_CUES;
        if (cnt > 0) return cnt;
        pthread_mutex_lock(&s_sample_pool_mutex);
        sample_pool_sync_locked(0);
        int scnt = s_sample_cue_count[0];
        pthread_mutex_unlock(&s_sample_pool_mutex);
        return scnt > 0 ? scnt : 0;
    }
    return prospero_subtitle_count();
}

static int subtitle_external_info(int index, double *start, double *end,
                                  char *text, size_t size) {
    ProsperoSubtitleCue cue;
    pthread_mutex_lock(&s_external_mutex);
    int found = s_external && index >= 0 && index < s_external->count;
    if (found) subtitle_copy_cue(index, &cue);
    pthread_mutex_unlock(&s_external_mutex);
    if (!found) return 0;

    if (start) *start = cue.start_seconds;
    if (end) *end = cue.end_seconds;
    snprintf(text, size, "%s", cue.text);
    clean_sample_str(text);
    return 1;
}

static int subtitle_external_nearest(double position, char *out, size_t size) {
    SubtitleSnapshot *snapshot = subtitle_snapshot_acquire();
    if (!snapshot) return 0;

    int best = -1;
    double min_diff = 1e9;
    for (int i = 0; i < snapshot->count; ++i) {
        double diff = fabs(snapshot->cues[i].start_seconds - position);
        if (diff < min_diff) {
            min_diff = diff;
            best = i;
        }
    }
    if (best >= 0)
        snprintf(out, size, "%s", snapshot->text + snapshot->cues[best].offset);
    subtitle_snapshot_release(snapshot);
    return 1;
}

int prospero_subtitle_get_cue_info(int is_secondary, int cue_index,
                                    double *start_sec, double *end_sec,
                                    char *text_out, size_t text_sz) {
    if (cue_index < 0 || !text_out || text_sz == 0) return 0;
    text_out[0] = 0;
    if (start_sec) *start_sec = 0.0;
    if (end_sec) *end_sec = 0.0;

    if (is_secondary) {
        if (!prospero_secondary_subtitle_active()) return 0;
        if (prospero_secondary_use_external) {
            return subtitle_external_info(cue_index, start_sec, end_sec, text_out, text_sz);
        }
        if (prospero_secondary_subtitle_stream_index >= 0) {
            pthread_mutex_lock(&prospero_sub_slot[1].ring_mutex);
            int cnt = *prospero_sub_slot[1].count;
            if (cnt > PROSPERO_EMBEDDED_SUBTITLE_MAX_CUES) cnt = PROSPERO_EMBEDDED_SUBTITLE_MAX_CUES;
            if (cnt > 0 && cue_index < cnt) {
                int idx = (prospero_sub_slot[1].head + cue_index) % PROSPERO_EMBEDDED_SUBTITLE_MAX_CUES;
                if (start_sec) *start_sec = prospero_sub_slot[1].cues[idx].start_seconds;
                if (end_sec) *end_sec = prospero_sub_slot[1].cues[idx].end_seconds;
                snprintf(text_out, text_sz, "%s", prospero_sub_slot[1].cues[idx].text);
                pthread_mutex_unlock(&prospero_sub_slot[1].ring_mutex);
                clean_sample_str(text_out);
                return 1;
            }
            pthread_mutex_unlock(&prospero_sub_slot[1].ring_mutex);
            pthread_mutex_lock(&s_sample_pool_mutex);
            if (cue_index < s_sample_cue_count[1]) {
                snprintf(text_out, text_sz, "%s", s_sample_cue_pool[1][cue_index]);
                pthread_mutex_unlock(&s_sample_pool_mutex);
                clean_sample_str(text_out);
                return 1;
            }
            pthread_mutex_unlock(&s_sample_pool_mutex);
            return 0;
        }
        return 0;
    }

    if (prospero_subtitle_use_external || prospero_embedded_subtitle_stream_index < 0) {
        return subtitle_external_info(cue_index, start_sec, end_sec, text_out, text_sz);
    }
    if (prospero_embedded_subtitle_stream_index >= 0) {
        pthread_mutex_lock(&prospero_sub_slot[0].ring_mutex);
        int cnt = *prospero_sub_slot[0].count;
        if (cnt > PROSPERO_EMBEDDED_SUBTITLE_MAX_CUES) cnt = PROSPERO_EMBEDDED_SUBTITLE_MAX_CUES;
        if (cnt > 0 && cue_index < cnt) {
            int idx = (prospero_sub_slot[0].head + cue_index) % PROSPERO_EMBEDDED_SUBTITLE_MAX_CUES;
            if (start_sec) *start_sec = prospero_sub_slot[0].cues[idx].start_seconds;
            if (end_sec) *end_sec = prospero_sub_slot[0].cues[idx].end_seconds;
            snprintf(text_out, text_sz, "%s", prospero_sub_slot[0].cues[idx].text);
            pthread_mutex_unlock(&prospero_sub_slot[0].ring_mutex);
            clean_sample_str(text_out);
            return 1;
        }
        pthread_mutex_unlock(&prospero_sub_slot[0].ring_mutex);
        pthread_mutex_lock(&s_sample_pool_mutex);
        if (cue_index < s_sample_cue_count[0]) {
            snprintf(text_out, text_sz, "%s", s_sample_cue_pool[0][cue_index]);
            pthread_mutex_unlock(&s_sample_pool_mutex);
            clean_sample_str(text_out);
            return 1;
        }
        pthread_mutex_unlock(&s_sample_pool_mutex);
        return 0;
    }
    return 0;
}

static unsigned int s_sub_rand_state = 0x12345678;
static int sub_random(int max) {
    if (max <= 1) return 0;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    s_sub_rand_state ^= (unsigned int)(ts.tv_nsec ^ (ts.tv_sec << 16));
    s_sub_rand_state = s_sub_rand_state * 1103515245 + 12345;
    return (int)((s_sub_rand_state >> 16) % (unsigned int)max);
}

static int score_cue_length(const char *str) {
    if (!str || !str[0]) return -1000;
    int len = (int)strlen(str);
    if (len < 6) return -1000;
    int target = 42;
    int dist = abs(len - target);
    if (len >= 28 && len <= 58) {
        return 200 - dist;
    } else if (len >= 16 && len <= 75) {
        return 100 - dist;
    } else {
        return 50 - dist;
    }
}

int prospero_subtitle_sample_random_cues(char *primary_out, size_t primary_sz,
                                         char *secondary_out, size_t secondary_sz)
{
    if (primary_out && primary_sz > 0) primary_out[0] = 0;
    if (secondary_out && secondary_sz > 0) secondary_out[0] = 0;

    int p_cnt = prospero_subtitle_get_cue_count(0);
    double cue_time = -1.0;
    int picked_p = -1;

    char cand[512] = {0};
    char best_p[512] = {0};
    int best_p_score = -9999;

    if (p_cnt > 0 && primary_out && primary_sz > 0) {
        for (int attempt = 0; attempt < 48; ++attempt) {
            int r = sub_random(p_cnt);
            double s = 0.0, e = 0.0;
            cand[0] = 0;
            if (prospero_subtitle_get_cue_info(0, r, &s, &e, cand, sizeof(cand)) && cand[0]) {
                clean_sample_str(cand);
                int sc = score_cue_length(cand);
                if (sc > best_p_score) {
                    best_p_score = sc;
                    snprintf(best_p, sizeof(best_p), "%s", cand);
                    cue_time = s;
                    picked_p = r;
                    if (sc >= 185) break; // Perfect medium length found!
                }
            }
        }
        if (best_p[0]) {
            snprintf(primary_out, primary_sz, "%s", best_p);
        }
    }

    if (secondary_out && secondary_sz > 0) {
        char best_s[512] = {0};
        int best_s_score = -9999;

        if (prospero_secondary_subtitle_active()) {
            int s_cnt = prospero_subtitle_get_cue_count(1);
            if (cue_time >= 0.0) {
                cand[0] = 0;
                prospero_secondary_subtitle_text_at(cue_time, cand, sizeof(cand));
                clean_sample_str(cand);
                int sc = score_cue_length(cand);
                if (sc >= 80) {
                    best_s_score = sc;
                    snprintf(best_s, sizeof(best_s), "%s", cand);
                }
            }
            if (best_s[0] == 0 && s_cnt > 0) {
                for (int attempt = 0; attempt < 48; ++attempt) {
                    int r2 = sub_random(s_cnt);
                    double s2 = 0.0, e2 = 0.0;
                    cand[0] = 0;
                    if (prospero_subtitle_get_cue_info(1, r2, &s2, &e2, cand, sizeof(cand)) && cand[0]) {
                        clean_sample_str(cand);
                        int sc = score_cue_length(cand);
                        if (sc > best_s_score) {
                            best_s_score = sc;
                            snprintf(best_s, sizeof(best_s), "%s", cand);
                            if (sc >= 185) break;
                        }
                    }
                }
            }
        }

        /* If secondary is still empty or secondary track has no cues, sample another distinct medium-length cue from primary */
        if (best_s[0] == 0 && p_cnt > 0) {
            for (int attempt = 0; attempt < 48; ++attempt) {
                int r2 = sub_random(p_cnt);
                if (r2 == picked_p && p_cnt > 1) continue;
                double s2 = 0.0, e2 = 0.0;
                cand[0] = 0;
                if (prospero_subtitle_get_cue_info(0, r2, &s2, &e2, cand, sizeof(cand)) && cand[0]) {
                    clean_sample_str(cand);
                    if (primary_out && strcmp(cand, primary_out) == 0 && p_cnt > 1) continue;
                    int sc = score_cue_length(cand);
                    if (sc > best_s_score) {
                        best_s_score = sc;
                        snprintf(best_s, sizeof(best_s), "%s", cand);
                        if (sc >= 185) break;
                    }
                }
            }
        }

        if (best_s[0]) {
            snprintf(secondary_out, secondary_sz, "%s", best_s);
        }
    }

    if (primary_out && primary_sz > 0) clean_sample_str(primary_out);
    if (secondary_out && secondary_sz > 0) clean_sample_str(secondary_out);

    return 1;
}

int prospero_subtitle_sample_cue_text_by_index(double clock_seconds, int cue_index,
                                               char *primary_out, size_t primary_sz,
                                               char *secondary_out, size_t secondary_sz)
{
    if (primary_out && primary_sz > 0) primary_out[0] = 0;
    if (secondary_out && secondary_sz > 0) secondary_out[0] = 0;

    double cue_time = clock_seconds;

    if (cue_index >= 0) {
        double start_sec = 0.0, end_sec = 0.0;
        if (prospero_subtitle_get_cue_info(0, cue_index, &start_sec, &end_sec, primary_out, primary_sz)) {
            cue_time = start_sec;
        } else if (prospero_subtitle_get_cue_info(1, cue_index, &start_sec, &end_sec, secondary_out, secondary_sz)) {
            cue_time = start_sec;
        }
    }

    if (cue_index < 0 || (primary_out && primary_out[0] == 0)) {
        /* 1. Active cues at clock_seconds */
        if (prospero_subtitle_enabled && primary_out && primary_sz > 0) {
            if (prospero_subtitle_use_external) {
                ProsperoSubtitleCue cue;
                if (prospero_subtitle_active_cue(clock_seconds, &cue))
                    snprintf(primary_out, primary_sz, "%s", cue.text);
            } else if (prospero_embedded_subtitle_stream_index >= 0) {
                prospero_embedded_subtitle_text_at(clock_seconds, primary_out, primary_sz);
            }
        }

        /* 2. Nearest cue in primary if still empty */
        if (prospero_subtitle_enabled && primary_out && primary_sz > 0 && primary_out[0] == 0) {
            if ((!prospero_subtitle_use_external ||
                 !subtitle_external_nearest(clock_seconds, primary_out, primary_sz)) &&
                prospero_embedded_subtitle_stream_index >= 0) {
                pthread_mutex_lock(&prospero_sub_slot[0].ring_mutex);
                int cnt = *prospero_sub_slot[0].count;
                int best = -1;
                double min_diff = 1e9;
                for (int i = 0; i < cnt && i < PROSPERO_EMBEDDED_SUBTITLE_MAX_CUES; ++i) {
                    if (!prospero_sub_slot[0].cues[i].text[0]) continue;
                    double diff = fabs(prospero_sub_slot[0].cues[i].start_seconds - clock_seconds);
                    if (diff < min_diff) {
                        min_diff = diff;
                        best = i;
                    }
                }
                if (best >= 0) {
                    snprintf(primary_out, primary_sz, "%s", prospero_sub_slot[0].cues[best].text);
                }
                pthread_mutex_unlock(&prospero_sub_slot[0].ring_mutex);
            }
        }
    }

    /* 3. Secondary cue sampled around cue_time */
    if (prospero_secondary_subtitle_active() && secondary_out && secondary_sz > 0 && secondary_out[0] == 0) {
        prospero_secondary_subtitle_text_at(cue_time, secondary_out, secondary_sz);
        if (secondary_out[0] == 0) {
            if ((!prospero_secondary_use_external ||
                 !subtitle_external_nearest(cue_time, secondary_out, secondary_sz)) &&
                prospero_secondary_subtitle_stream_index >= 0) {
                pthread_mutex_lock(&prospero_sub_slot[1].ring_mutex);
                int cnt = *prospero_sub_slot[1].count;
                int best = -1;
                double min_diff = 1e9;
                for (int i = 0; i < cnt && i < PROSPERO_EMBEDDED_SUBTITLE_MAX_CUES; ++i) {
                    if (!prospero_sub_slot[1].cues[i].text[0]) continue;
                    double diff = fabs(prospero_sub_slot[1].cues[i].start_seconds - cue_time);
                    if (diff < min_diff) {
                        min_diff = diff;
                        best = i;
                    }
                }
                if (best >= 0) {
                    snprintf(secondary_out, secondary_sz, "%s", prospero_sub_slot[1].cues[best].text);
                }
                pthread_mutex_unlock(&prospero_sub_slot[1].ring_mutex);
            }
        }
    }

    if (primary_out && primary_sz > 0) {
        clean_sample_str(primary_out);
    }
    if (secondary_out && secondary_sz > 0) {
        clean_sample_str(secondary_out);
    }

    return 1;
}

int prospero_subtitle_sample_cue_text(double clock_seconds,
                                      char *primary_out, size_t primary_sz,
                                      char *secondary_out, size_t secondary_sz)
{
    return prospero_subtitle_sample_cue_text_by_index(clock_seconds, -1,
                                                      primary_out, primary_sz,
                                                      secondary_out, secondary_sz);
}

/*
 * Make `track` the primary: -1 for the external SRT, or an embedded stream
 * index. In place, exactly as the secondary switches: the demuxer already
 * delivers every subtitle stream, and the decoder for the new track's codec
 * is opened under the slot's lock. (The picker used to only write the stream
 * index, which left the old track's decoder and cues behind - harmless for two
 * SubRip tracks, wrong the moment a file mixes ASS and SubRip.) The same
 * source cannot be both tracks, so a secondary that held it is dropped.
 */
int prospero_subtitle_select_primary(int track) {
    if (track == -1) {
        if (prospero_subtitle_count() <= 0) {
            return 0;
        }

        if (prospero_secondary_use_external) {
            prospero_secondary_drop();
        }

        prospero_subtitle_use_external = 1;
        prospero_subtitle_enabled = 1;

        return 1;
    }

    int picture =
        play_fmt &&
        track >= 0 &&
        track < (int)play_fmt->nb_streams &&
        play_fmt->streams[track] &&
        play_fmt->streams[track]->codecpar &&
        play_fmt->streams[track]->codecpar->codec_type ==
            AVMEDIA_TYPE_SUBTITLE &&
        prospero_embedded_subtitle_is_bitmap(
            play_fmt->streams[track]->codecpar->codec_id
        );

    if (
        !play_fmt ||
        (!picture && !prospero_secondary_stream_usable(track))
    ) {
        return 0;
    }

    if (track == prospero_secondary_subtitle_stream_index) {
        prospero_secondary_drop();
    }

    prospero_subtitle_use_external = 0;
    prospero_subtitle_enabled = 1;

    if (track == prospero_embedded_subtitle_stream_index) {
        return 1;
    }

    return prospero_sub_slot_start(
        SUB_PRIMARY,
        play_fmt,
        track,
        "EMBEDDED SUBTITLES"
    );
}

/* PROSPERO_SECONDARY_SUBTITLE_END */

/* PROSPERO_SUBTITLE_AUTOSYNC_START (#102) */

/* What the running/last run analysed: -1 the external SRT, >= 0 that
 * embedded stream. A result is only applied to the track it measured. */
static int prospero_subtitle_autosync_track = -1;

int prospero_subtitle_autosync_available(void)
{
    if (!prospero_subtitle_enabled ||
        !evo_subsync_path_supported(current_media_path))
        return 0;
    if (prospero_subtitle_use_external)
        return prospero_subtitle_count() > 0;

    int index = prospero_embedded_subtitle_stream_index;
    return play_fmt && index >= 0 && index < (int)play_fmt->nb_streams &&
           prospero_embedded_subtitle_supported(
               play_fmt->streams[index]->codecpar->codec_id);
}

int prospero_subtitle_autosync_running(void)
{
    return evo_subsync_running();
}

void prospero_subtitle_autosync_toggle(void)
{
    if (evo_subsync_running()) {
        evo_subsync_cancel();
        toast("AUTO-SYNC", "Cancelled");
        return;
    }
    if (!prospero_subtitle_autosync_available())
        return;

    if (!prospero_subtitle_use_external) {
        /* Embedded: the worker reads the track's cues from the file itself;
         * the ring the player keeps only holds what has streamed past. */
        prospero_subtitle_autosync_track = prospero_embedded_subtitle_stream_index;
        if (!evo_subsync_start(current_media_path, audio_stream_index,
                               prospero_subtitle_autosync_track, NULL, NULL, 0))
            toast("AUTO-SYNC", "Couldn't auto-sync - adjust manually");
        return;
    }

    prospero_subtitle_autosync_track = -1;
    SubtitleSnapshot *snapshot = subtitle_snapshot_acquire();
    if (!snapshot) return;
    int n = snapshot->count;
    double *starts = (double *)malloc(sizeof(double) * (size_t)n);
    double *ends = (double *)malloc(sizeof(double) * (size_t)n);
    int started = 0;
    if (starts && ends) {
        /* Auto-sync uses the final end time when media duration is unknown.
         * A long cue can outlast all the cues that start after it. */
        int last = n - 1;
        while (last > 0 && snapshot->cues[snapshot->by_start[last]].end_seconds <
                           snapshot->prefix_end[n - 1])
            --last;
        int next = 0;
        for (int i = 0; i < n; ++i) {
            const SubtitleEntry *cue = &snapshot->cues[snapshot->by_start[i]];
            int dest = i == last ? n - 1 : next++;
            starts[dest] = cue->start_seconds;
            ends[dest] = cue->end_seconds;
        }
        started = evo_subsync_start(current_media_path, audio_stream_index,
                                    -1, starts, ends, n);
    }
    subtitle_snapshot_release(snapshot);
    free(starts);
    free(ends);
    if (!started)
        toast("AUTO-SYNC", "Couldn't auto-sync - adjust manually");
}

void prospero_subtitle_autosync_pump(void)
{
    evo_subsync_result_t r;
    if (!evo_subsync_take_result(&r))
        return;
    if (r.status == EVO_SUBSYNC_CANCELLED)
        return;
    int current_track = prospero_subtitle_use_external
                      ? -1 : prospero_embedded_subtitle_stream_index;
    if (current_track != prospero_subtitle_autosync_track)
        return;                    /* the track changed under the run */
    if (r.status != EVO_SUBSYNC_OK ||
        (current_track < 0 && !prospero_subtitle_count())) {
        toast("AUTO-SYNC", "Couldn't auto-sync - adjust manually");
        return;
    }

    double ms = r.delay_s * 1000.0;
    int delay = (int)(ms + (ms >= 0.0 ? 0.5 : -0.5));
    if (delay < -PROSPERO_SUBTITLE_MAX_DELAY_MS) delay = -PROSPERO_SUBTITLE_MAX_DELAY_MS;
    if (delay > PROSPERO_SUBTITLE_MAX_DELAY_MS) delay = PROSPERO_SUBTITLE_MAX_DELAY_MS;
    prospero_subtitle_delay_ms = delay;
    if (current_track < 0)         /* ratios are measured for the SRT only */
        prospero_subtitle_time_scale = r.scale;

    char msg[96];
    const char *ratio = evo_subsync_ratio_label(r.scale);
    if (ratio)
        snprintf(msg, sizeof(msg), "%+.1f s, %s", delay / 1000.0, ratio);
    else if (delay > -100 && delay < 100)
        snprintf(msg, sizeof(msg), "Already in sync");
    else
        snprintf(msg, sizeof(msg), "Subtitles shifted %+.1f s", delay / 1000.0);
    toast("AUTO-SYNC", msg);
    controls_last_used_ms = now_ms();
}

const char *prospero_subtitle_autosync_detail(char *buf, size_t size)
{
    if (evo_subsync_running()) {
        snprintf(buf, size, "ANALYSING... %d%%", evo_subsync_progress());
    } else if (!evo_subsync_path_supported(current_media_path)) {
        snprintf(buf, size, "LOCAL FILES ONLY");
    } else if (!prospero_subtitle_autosync_available()) {
        snprintf(buf, size, "SELECT A TRACK");
    } else if (prospero_subtitle_use_external && prospero_subtitle_time_scale != 1.0 &&
               evo_subsync_ratio_label(prospero_subtitle_time_scale)) {
        snprintf(buf, size, "%s", evo_subsync_ratio_label(prospero_subtitle_time_scale));
    } else {
        snprintf(buf, size, "MATCH TO AUDIO");
    }
    return buf;
}

/* PROSPERO_SUBTITLE_AUTOSYNC_END */
