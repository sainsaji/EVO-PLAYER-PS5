/*
 * tests/test_cov_subtitle.c - subtitles (media/src/evo_subtitle.c): external
 * SRT files (parse, clean-up, sidecar pick, delete), embedded text tracks
 * (track choice, SubRip / ASS / PGS cues, the secondary track), the picker's
 * sample lines and auto-sync.
 *
 * The product file is included so its statics are reachable. FFmpeg is not
 * linked on the host: the handful of calls evo_subtitle.c makes are faked
 * below (dictionary lookup, decoder open/close, subtitle decode), and the
 * headers come from the PS5 SDK through -idirafter (see run_tests.sh).
 */

#include <stdlib.h>

static size_t sb_fail_growth;
static void *sb_realloc(void *ptr, size_t size)
{
    if (sb_fail_growth && size == sb_fail_growth) return NULL;
    return realloc(ptr, size);
}

#define realloc sb_realloc
#include "../projects/evoplayer/media/src/evo_subtitle.c"
#undef realloc

#include "evo_langpref.h"
#include "evo_data_path.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;
extern char g_test_last_toast[256];

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

#define SB_DIR "/tmp/evo_cov_sub"

/* ---- player globals evo_subtitle.c reads (main.c owns them in the app) ---- */
int              screen;
int              player_paused;
double           video_clock_seconds;
AVFormatContext *play_fmt;
AVCodecContext  *audio_ctx;
double           requested_resume_seek_pos;
long long        controls_last_used_ms;
int              audio_stream_index = -1;
int              audio_handle;
volatile double  audio_clock_seconds;

static int    sb_start_rc = 1;
static int    sb_start_calls;
static char   sb_start_path[512];
static double sb_start_pos;

int start_video_playback_at(const char *path, double resume_seconds)
{
    sb_start_calls++;
    snprintf(sb_start_path, sizeof sb_start_path, "%s", path);
    sb_start_pos = resume_seconds;
    player_paused = 0;               /* a fresh open starts playing */
    return sb_start_rc;
}

/* ---- auto-sync worker (evo_subsync.c needs FFmpeg's audio decoders) ---- */
static int    ss_running, ss_progress, ss_start_rc = 1, ss_start_calls, ss_cancel_calls;
static int    ss_sub_stream, ss_cue_count;
static double ss_first_start, ss_last_start, ss_last_end;
static int    ss_have_result;
static evo_subsync_result_t ss_result;

int evo_subsync_start(const char *media_path, int audio_stream, int sub_stream,
                      const double *cue_start, const double *cue_end, int cue_count)
{
    (void)media_path; (void)audio_stream;
    ss_start_calls++;
    ss_sub_stream = sub_stream;
    ss_cue_count = cue_count;
    ss_first_start = cue_start && cue_count > 0 ? cue_start[0] : -1.0;
    ss_last_start = cue_start && cue_count > 0 ? cue_start[cue_count - 1] : -1.0;
    ss_last_end = cue_end && cue_count > 0 ? cue_end[cue_count - 1] : -1.0;
    if (ss_start_rc)
        ss_running = 1;
    return ss_start_rc;
}
void evo_subsync_cancel(void) { ss_cancel_calls++; ss_running = 0; }
int  evo_subsync_running(void) { return ss_running; }
double evo_media_start_seconds(void) { return 0.0; }
int  evo_subsync_progress(void) { return ss_progress; }
int  evo_subsync_take_result(evo_subsync_result_t *out)
{
    if (!ss_have_result)
        return 0;
    ss_have_result = 0;
    *out = ss_result;
    return 1;
}
int evo_subsync_path_supported(const char *media_path)
{
    return media_path && media_path[0] && !strstr(media_path, "://");
}
const char *evo_subsync_ratio_label(double scale)
{
    return (scale > 1.04 && scale < 1.05) ? "25->23.976 fps" : NULL;
}

/* ---- FFmpeg stand-ins ---- */
struct AVDictionary {
    int count;
    AVDictionaryEntry e[6];
    char store[6][2][64];
};

AVDictionaryEntry *av_dict_get(const AVDictionary *m, const char *key,
                               const AVDictionaryEntry *prev, int flags)
{
    if (!m || !key)
        return NULL;
    int i = prev ? (int)(prev - m->e) + 1 : 0;
    for (; i < m->count; i++) {
        const char *k = m->e[i].key;
        int hit = (flags & AV_DICT_IGNORE_SUFFIX) ? strncasecmp(k, key, strlen(key)) == 0
                                                  : strcasecmp(k, key) == 0;
        if (hit)
            return (AVDictionaryEntry *)&m->e[i];
    }
    return NULL;
}

static AVCodec sb_codec;
static int sb_no_decoder, sb_alloc_fail, sb_params_rc, sb_open_rc;
static int sb_free_calls, sb_flush_calls, sb_decode_rc, sb_got = 1, sb_subfree_calls;
static AVSubtitle sb_next;           /* what the next decode returns */

const AVCodec *avcodec_find_decoder(enum AVCodecID id)
{
    (void)id;
    return sb_no_decoder ? NULL : &sb_codec;
}
AVCodecContext *avcodec_alloc_context3(const AVCodec *codec)
{
    (void)codec;
    return sb_alloc_fail ? NULL : (AVCodecContext *)calloc(1, sizeof(AVCodecContext));
}
int avcodec_parameters_to_context(AVCodecContext *c, const AVCodecParameters *par)
{
    c->width = par->width;
    c->height = par->height;
    return sb_params_rc;
}
int avcodec_open2(AVCodecContext *c, const AVCodec *codec, AVDictionary **options)
{
    (void)c; (void)codec; (void)options;
    return sb_open_rc;
}
void avcodec_free_context(AVCodecContext **c)
{
    sb_free_calls++;
    free(*c);
    *c = NULL;
}
void avcodec_flush_buffers(AVCodecContext *c) { (void)c; sb_flush_calls++; }
const char *avcodec_get_name(enum AVCodecID id)
{
    switch (id) {
    case AV_CODEC_ID_SUBRIP: return "subrip";
    case AV_CODEC_ID_ASS: return "ass";
    case AV_CODEC_ID_HDMV_PGS_SUBTITLE: return "hdmv_pgs_subtitle";
    default: return "unknown";
    }
}
int avcodec_decode_subtitle2(AVCodecContext *c, AVSubtitle *sub, int *got, const AVPacket *pkt)
{
    (void)c; (void)pkt;
    *sub = sb_next;
    *got = sb_got;
    return sb_decode_rc;
}
void avsubtitle_free(AVSubtitle *sub) { sb_subfree_calls++; memset(sub, 0, sizeof *sub); }

/* ---- helpers ---- */
static void sb_dict_set(AVDictionary *d, const char *k, const char *v)
{
    int i = d->count++;
    snprintf(d->store[i][0], 64, "%s", k);
    snprintf(d->store[i][1], 64, "%s", v);
    d->e[i].key = d->store[i][0];
    d->e[i].value = d->store[i][1];
}

/* A stream: type, codec, language ("" none), title ("" none), disposition,
 * NUMBER_OF_FRAMES tag (NULL none). */
static AVStream *sb_stream(enum AVMediaType type, enum AVCodecID id, const char *lang,
                           const char *title, int disposition, const char *frames)
{
    AVStream *s = (AVStream *)calloc(1, sizeof *s);
    s->codecpar = (AVCodecParameters *)calloc(1, sizeof *s->codecpar);
    s->codecpar->codec_type = type;
    s->codecpar->codec_id = id;
    s->codecpar->width = 1920;
    s->codecpar->height = 1080;
    s->time_base = (AVRational){1, 1000};
    s->disposition = disposition;
    AVDictionary *d = (AVDictionary *)calloc(1, sizeof *d);
    if (lang[0]) sb_dict_set(d, "language", lang);
    if (title[0]) sb_dict_set(d, "title", title);
    if (frames) sb_dict_set(d, "NUMBER_OF_FRAMES-eng", frames);
    s->metadata = d;
    return s;
}

static AVFormatContext *sb_format(int n, AVStream **streams)
{
    AVFormatContext *f = (AVFormatContext *)calloc(1, sizeof *f);
    f->nb_streams = (unsigned)n;
    f->streams = (AVStream **)calloc((size_t)n, sizeof(AVStream *));
    for (int i = 0; i < n; i++) {
        f->streams[i] = streams[i];
        f->streams[i]->index = i;
    }
    return f;
}

static void sb_format_free(AVFormatContext *f)
{
    if (!f) return;
    for (unsigned i = 0; i < f->nb_streams; i++) {
        free(f->streams[i]->metadata);
        free(f->streams[i]->codecpar);
        free(f->streams[i]);
    }
    free(f->streams);
    free(f);
}

static void sb_write(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (f) { fputs(text, f); fclose(f); }
}

/* A SubRip packet on `stream` at `pts` ms lasting `dur` ms. */
static void sb_text_packet(int stream, int64_t pts, int64_t dur, const char *text)
{
    AVPacket p;
    memset(&p, 0, sizeof p);
    p.stream_index = stream;
    p.pts = pts;
    p.dts = pts;
    p.duration = dur;
    p.data = (uint8_t *)text;
    p.size = text ? (int)strlen(text) : 0;
    prospero_embedded_subtitle_decode_packet(&p);
}

static void sb_reset_state(void)
{
    prospero_embedded_subtitle_close();
    prospero_subtitle_clear();
    prospero_subtitle_use_external = 0;
    prospero_subtitle_enabled = 1;
    prospero_subtitle_requested_stream = -2;
    prospero_secondary_subtitle_requested = PROSPERO_SECONDARY_NONE;
    prospero_secondary_use_external = 0;
    sb_no_decoder = sb_alloc_fail = sb_params_rc = sb_open_rc = 0;
    sb_decode_rc = 0;
    sb_got = 1;
    memset(&sb_next, 0, sizeof sb_next);
    play_fmt = NULL;
    audio_stream_index = -1;
    evo_langpref_set_subtitle("");
    current_media_path[0] = 0;
    g_test_last_toast[0] = 0;
}

static const char *SB_SRT =
    "1\n"
    "00:00:01,000 --> 00:00:02,500\n"
    "<i>Hello</i> &amp; {\\an8}world\n"
    "\n"
    "2\n"
    "00:00:03.000 --> 00:00:04,000\n"
    "Line one\\Nnext\n"
    "second &lt;x&gt;&nbsp;y\n"
    "\n"
    "3\n"
    "bad timing line\n"
    "skip me\n"
    "\n"
    "00:00:05,000 --> 00:00:06,000\n"
    "\xE2\x80\x9CQuote\xE2\x80\x9D \xE2\x80\x93 it\xE2\x80\x99s\xE2\x80\xA6\n"
    "\n"
    "4\n"
    "00:00:07,000 --> 00:00:06,000\n"
    "backwards\n"
    "\n"
    "5\n"
    "00:00:08,000 --> 00:00:09,000\n"
    "<b></b>\n"
    "\n"
    "6\r\n"
    "00:00:10,000 --> 00:00:11,000\r\n"
    "\ttabbed\ttext caf\xC3\xA9 a\xC2\xA0" "b  \r\n";

static int sb_active_text(double position, const char *expected)
{
    ProsperoSubtitleCue cue;
    return prospero_subtitle_active_cue(position, &cue) && !strcmp(cue.text, expected);
}

static void sb_srt(void)
{
    TEST_START("Subtitles: SRT parse, tags, entities, punctuation");
    sb_reset_state();
    mkdir(SB_DIR, 0755);
    sb_write(SB_DIR "/a.srt", SB_SRT);

    int n = prospero_subtitle_load_external(SB_DIR "/a.srt");
    TEST_ASSERT(n == 4 && prospero_subtitle_count() == 4, "four usable cues");
    TEST_ASSERT(!strcmp(g_test_last_toast, "SUBTITLES|Loaded 4 cues"), "toast");
    TEST_ASSERT(!strcmp(prospero_subtitle_external_path(), SB_DIR "/a.srt"), "path kept");

    TEST_ASSERT(sb_active_text(1.5, "Hello & world"), "tags and &amp; removed");
    ProsperoSubtitleCue cue;
    TEST_ASSERT(!prospero_subtitle_active_cue(2.7, &cue), "gap between cues");
    TEST_ASSERT(sb_active_text(3.5, "Line one\nnext\nsecond <x> y"), "\\N, two lines, &lt; &gt; &nbsp;");
    TEST_ASSERT(sb_active_text(5.5, "\"Quote\" - it's..."), "curly quotes, dash, ellipsis folded");
    TEST_ASSERT(sb_active_text(10.5, "tabbed text caf\xC3\xA9 a b"), "tabs, CRLF, UTF-8 kept, NBSP");
    TEST_ASSERT(!prospero_subtitle_active_cue(8.5, &cue), "a cue that cleans to nothing is dropped");
    TEST_ASSERT(!prospero_subtitle_active_cue(100.0, &cue), "after the last cue");

    TEST_ASSERT(prospero_subtitle_load_file_quiet(SB_DIR "/missing.srt") == 0, "missing file");
    sb_write(SB_DIR "/empty.srt", "1\nno timing here\n\n");
    TEST_ASSERT(prospero_subtitle_load_file_quiet(SB_DIR "/empty.srt") == 0, "no cues");

    TEST_ASSERT(sb_active_text(1.5, "Hello & world"), "failed loads preserve the track");

    char t[32] = "  x \r\n";
    prospero_subtitle_trim(t);
    prospero_subtitle_trim(NULL);
    TEST_ASSERT(!strcmp(t, "x"), "trim");
    sb_reset_state();
    TEST_PASS();
}

static int sb_matches_linear(double position)
{
    SubtitleSnapshot *snapshot = subtitle_snapshot_acquire();
    if (!snapshot) return 0;
    const SubtitleEntry *best = NULL;
    for (int i = 0; i < snapshot->count; ++i) {
        const SubtitleEntry *cue = &snapshot->cues[i];
        if (cue->start_seconds <= position && position <= cue->end_seconds &&
            (!best || cue->start_seconds < best->start_seconds))
            best = cue;
    }
    ProsperoSubtitleCue actual;
    int found = prospero_subtitle_active_cue(position, &actual);
    int ok = best ? found && actual.start_seconds == best->start_seconds &&
                    actual.end_seconds == best->end_seconds &&
                    !strcmp(actual.text, snapshot->text + best->offset)
                  : !found;
    subtitle_snapshot_release(snapshot);
    return ok;
}

static void sb_srt_overlap(void)
{
    TEST_START("Subtitles: nested, tied and unsorted SRT cues");
    sb_reset_state();
    mkdir(SB_DIR, 0755);
    const char *path = SB_DIR "/overlap.srt";
    sb_write(path, "00:00:00,000 --> 00:00:10,000\nouter\n\n"
                   "00:00:02,000 --> 00:00:03,000\ninner\n\n"
                   "00:00:12,000 --> 00:00:14,000\nlater\n\n"
                   "00:00:18,000 --> 00:00:19,000\nfirst tie\n\n"
                   "00:00:14,000 --> 00:00:15,000\nadjacent\n\n"
                   "00:00:18,000 --> 00:00:20,000\nsecond tie\n");
    TEST_ASSERT(prospero_subtitle_load_file_quiet(path) == 6, "load overlaps");
    TEST_ASSERT(sb_active_text(5, "outer") && sb_active_text(14, "later") &&
                sb_active_text(19, "first tie") && sb_active_text(20, "second tie"),
                "earliest active cue, inclusive endpoints and stable ties");
    char text[64];
    TEST_ASSERT(subtitle_external_info(3, NULL, NULL, text, sizeof text) &&
                !strcmp(text, "first tie"), "picker keeps file order");
    for (int i = -1; i <= 42; ++i)
        TEST_ASSERT(sb_matches_linear(i * 0.5), "overlaps and gaps");

    sb_write(path, "00:00:06,000 --> 00:00:07,000\nlate\n\n"
                   "00:00:01,000 --> 00:00:02,000\nearly\n");
    TEST_ASSERT(prospero_subtitle_load_file_quiet(path) == 2, "shorter reload");
    for (int i = -1; i <= 42; ++i)
        TEST_ASSERT(sb_matches_linear(i * 0.5), "replacement index");
    sb_reset_state();
    TEST_PASS();
}

static unsigned sb_random(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state >> 8;
}

static void sb_srt_random(void)
{
    TEST_START("Subtitles: randomized SRT lookup vs linear scan");
    sb_reset_state();
    mkdir(SB_DIR, 0755);
    const char *path = SB_DIR "/random.srt";
    FILE *f = fopen(path, "wb");
    TEST_ASSERT(f, "create random SRT");
    uint32_t state = 42;
    for (int i = 0; i < 257; ++i) {
        int start = (int)(sb_random(&state) % 500);
        int end = start + (int)(sb_random(&state) % 12);
        fprintf(f, "00:%02d:%02d,000 --> 00:%02d:%02d,000\ncue %d\n\n",
                start / 60, start % 60, end / 60, end % 60, i);
    }
    TEST_ASSERT(!fclose(f) && prospero_subtitle_load_file_quiet(path) == 257, "load random SRT");
    for (int i = 0; i < 5000; ++i)
        TEST_ASSERT(sb_matches_linear((sb_random(&state) % 2080) * 0.25 - 4.0), "linear lookup");
    sb_reset_state();
    TEST_PASS();
}

static int sb_generate_srt(const char *path, int count)
{
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    /* Pad sequence numbers to exercise a nearly 8 MiB file at the cap. */
    int width = count == 32768 ? 205 : 1;
    for (int i = 0; i < count; ++i) {
        int h = i / 3600, m = i / 60 % 60, s = i % 60;
        fprintf(f, "%-*d\n%02d:%02d:%02d,000 --> %02d:%02d:%02d,500\nline %d\n\n",
                width, i + 1, h, m, s, h, m, s, i);
    }
    return fclose(f) == 0;
}

static void sb_long_srt(void)
{
    TEST_START("Subtitles: long SRT, failed growth, clear and reload");
    sb_reset_state();
    mkdir(SB_DIR, 0755);
    const char *path = SB_DIR "/long.srt";
    TEST_ASSERT(sb_generate_srt(path, 3500), "generate long SRT");
    TEST_ASSERT(prospero_subtitle_load_file_quiet(path) == 3500, "all cues");
    ProsperoSubtitleCue cue;
    TEST_ASSERT(prospero_subtitle_active_cue(3499.2, &cue) &&
                cue.start_seconds == 3499 && cue.end_seconds == 3499.5 &&
                !strcmp(cue.text, "line 3499"), "last cue");

    TEST_ASSERT(sb_generate_srt(SB_DIR "/growth.srt", 300), "generate replacement");
    sb_fail_growth = 256 * sizeof(SubtitleEntry);
    int loaded = prospero_subtitle_load_file_quiet(SB_DIR "/growth.srt");
    sb_fail_growth = 0;
    TEST_ASSERT(!loaded && prospero_subtitle_count() == 3500 &&
                sb_active_text(3499.2, "line 3499") &&
                !strcmp(prospero_subtitle_external_path(), path), "growth failure keeps old track");

    prospero_subtitle_clear();
    TEST_ASSERT(!prospero_subtitle_count() && !strcmp(cue.text, "line 3499"), "copy survives clear");
    TEST_ASSERT(prospero_subtitle_load_file_quiet(SB_DIR "/growth.srt") == 300 &&
                sb_active_text(299.2, "line 299") &&
                !prospero_subtitle_active_cue(3499.2, &cue), "shorter replacement");
    sb_reset_state();
    TEST_PASS();
}

static void sb_srt_cap(void)
{
    TEST_START("Subtitles: reject SRT above the sanity cap");
    sb_reset_state();
    mkdir(SB_DIR, 0755);
    const char *path = SB_DIR "/cap.srt";
    TEST_ASSERT(sb_generate_srt(path, 32768), "generate boundary SRT");
    TEST_ASSERT(prospero_subtitle_load_file_quiet(path) == 32768 &&
                sb_active_text(32767.2, "line 32767"), "exact cap accepted");
    FILE *f = fopen(path, "ab");
    TEST_ASSERT(f, "append cue");
    fprintf(f, "32769\n09:06:08,000 --> 09:06:08,500\nextra\n\n");
    fclose(f);
    TEST_ASSERT(!prospero_subtitle_load_file_quiet(path) &&
                prospero_subtitle_count() == 32768, "no partial success");
    sb_reset_state();
    TEST_PASS();
}

typedef struct {
    int ready;
    int stop;
    int failed;
} SbReader;

static void *sb_srt_reader(void *arg)
{
    SbReader *reader = arg;
    do {
        ProsperoSubtitleCue cue;
        if (prospero_subtitle_active_cue(1.2, &cue) &&
            (cue.start_seconds != 1.0 ||
             !((cue.end_seconds == 1.5 && !strcmp(cue.text, "line 1")) ||
               (cue.end_seconds == 2.5 && !strcmp(cue.text, "Hello & world")))))
            reader->failed = 1;
        char nearest[PROSPERO_SUBTITLE_TEXT_SIZE] = {0};
        if (subtitle_external_nearest(1.2, nearest, sizeof(nearest)) &&
            strcmp(nearest, "line 1") && strcmp(nearest, "Hello & world"))
            reader->failed = 1;
        int count = prospero_subtitle_count();
        if (count && count != 4 && count != 300) reader->failed = 1;
        __atomic_store_n(&reader->ready, 1, __ATOMIC_RELEASE);
    } while (!__atomic_load_n(&reader->stop, __ATOMIC_ACQUIRE));
    return NULL;
}

static void sb_srt_race(void)
{
    TEST_START("Subtitles: reader racing SRT reload and clear");
    sb_reset_state();
    mkdir(SB_DIR, 0755);
    sb_write(SB_DIR "/short.srt", SB_SRT);
    TEST_ASSERT(sb_generate_srt(SB_DIR "/race.srt", 300), "generate race SRT");
    TEST_ASSERT(prospero_subtitle_load_file_quiet(SB_DIR "/short.srt") == 4, "initial load");
    SbReader reader = {0};
    pthread_t thread;
    TEST_ASSERT(!pthread_create(&thread, NULL, sb_srt_reader, &reader), "reader thread");
    while (!__atomic_load_n(&reader.ready, __ATOMIC_ACQUIRE)) usleep(100);
    int ok = 1;
    for (int i = 0; i < 50 && ok; ++i) {
        ok = prospero_subtitle_load_file_quiet(SB_DIR "/race.srt") == 300;
        prospero_subtitle_clear();
        ok = ok && prospero_subtitle_load_file_quiet(SB_DIR "/short.srt") == 4;
    }
    __atomic_store_n(&reader.stop, 1, __ATOMIC_RELEASE);
    pthread_join(thread, NULL);
    TEST_ASSERT(ok && !reader.failed, "only complete snapshots observed");
    sb_reset_state();
    TEST_PASS();
}

static void sb_sidecar(void)
{
    TEST_START("Subtitles: sidecar subtitle picked for a movie");
    sb_reset_state();
    mkdir(SB_DIR, 0755);
    mkdir(SB_DIR "/m", 0755);
    const char *cue = "1\n00:00:01,000 --> 00:00:02,000\n%s\n";
    char body[128];
    snprintf(body, sizeof body, cue, "plain");   sb_write(SB_DIR "/m/Movie.srt", body);
    snprintf(body, sizeof body, cue, "english"); sb_write(SB_DIR "/m/Movie.en.srt", body);
    snprintf(body, sizeof body, cue, "french");  sb_write(SB_DIR "/m/Movie.fr.srt", body);
    snprintf(body, sizeof body, cue, "other");   sb_write(SB_DIR "/m/Moviegoer.srt", body);

    /* #313: the exact Movie.srt wins in Auto (rank 10 over .en's 5). */
    TEST_ASSERT(prospero_subtitle_load_for_media(SB_DIR "/m/Movie.mkv") == 1, "auto: loads one");
    TEST_ASSERT(sb_active_text(1.5, "plain"), "auto: Movie.srt");

    evo_langpref_set_subtitle("fra");
    TEST_ASSERT(!strcmp(evo_langpref_subtitle(), "fra"), "preference set");
    TEST_ASSERT(prospero_subtitle_load_for_media(SB_DIR "/m/Movie.mkv") == 1, "pref: loads one");
    /* #336: the preferred language beats the plain Movie.srt. */
    TEST_ASSERT(sb_active_text(1.5, "french"), "pref: Movie.fr.srt");

    mkdir(SB_DIR "/m2", 0755);
    snprintf(body, sizeof body, cue, "english"); sb_write(SB_DIR "/m2/Film.en.srt", body);
    snprintf(body, sizeof body, cue, "french");  sb_write(SB_DIR "/m2/Film.fr.srt", body);
    TEST_ASSERT(prospero_subtitle_load_for_media(SB_DIR "/m2/Film.mkv") == 1, "two languages");
    TEST_ASSERT(sb_active_text(1.5, "french"), "pref fra: Film.fr.srt");
    evo_langpref_set_subtitle("");
    TEST_ASSERT(prospero_subtitle_load_for_media(SB_DIR "/m2/Film.mkv") == 1 &&
                sb_active_text(1.5, "english"), "auto: .en beats other tags");

    mkdir(SB_DIR "/m3", 0755);
    snprintf(body, sizeof body, cue, "aliens"); sb_write(SB_DIR "/m3/Aliens.srt", body);
    /* #313: Aliens.srt belongs to another film, so Alien.mkv gets nothing. */
    TEST_ASSERT(prospero_subtitle_load_for_media(SB_DIR "/m3/Alien.mkv") == 0, "another film's SRT ignored");

    mkdir(SB_DIR "/m4", 0755);
    snprintf(body, sizeof body, cue, "show"); sb_write(SB_DIR "/m4/Show.srt", body);
    TEST_ASSERT(prospero_subtitle_load_for_media(SB_DIR "/m4/Show.mp4") == 1 &&
                sb_active_text(1.5, "show"), "only the exact sidecar: found by the fallback");
    TEST_ASSERT(prospero_subtitle_load_for_media(SB_DIR "/m4/None.mp4") == 0 &&
                prospero_subtitle_count() == 0 && !prospero_subtitle_external_path()[0], "no sidecar: cleared");
    TEST_ASSERT(prospero_subtitle_load_for_media("smb://host/share/x.mkv") == 0, "network path: nothing");
    TEST_ASSERT(prospero_subtitle_load_for_media(NULL) == 0, "no path");
    sb_reset_state();
    TEST_PASS();
}

static void sb_delete(void)
{
    TEST_START("Subtitles: unloading an external track leaves its file alone");
    sb_reset_state();
    prospero_subtitle_unload_external();          /* nothing loaded: no-op */
    TEST_ASSERT(prospero_subtitle_external_path()[0] == 0, "nothing loaded");
    const char *srt = "1\n00:00:01,000 --> 00:00:02,000\nx\n";

    mkdir(SB_DIR "/d", 0755);
    snprintf(current_media_path, 512, "%s", SB_DIR "/d/Film.mkv");
    sb_write(SB_DIR "/d/Film.en.srt", srt);
    TEST_ASSERT(prospero_subtitle_load_file_quiet(SB_DIR "/d/Film.en.srt") == 1, "sidecar loads");
    prospero_subtitle_use_external = 1;
    prospero_subtitle_unload_external();
    TEST_ASSERT(prospero_subtitle_count() == 0 && !prospero_subtitle_enabled &&
                !prospero_subtitle_use_external, "track off");
    TEST_ASSERT(prospero_subtitle_external_path()[0] == 0, "path cleared");
    TEST_ASSERT(access(SB_DIR "/d/Film.en.srt", F_OK) == 0, "file kept (deletion is the registry's job)");
    sb_reset_state();
    TEST_PASS();
}

static void sb_controls(void)
{
    TEST_START("Subtitles: delay, frame-rate scale, on/off");
    sb_reset_state();
    prospero_subtitle_nudge_delay(250);
    TEST_ASSERT(prospero_subtitle_delay_ms == 250 && !strcmp(g_test_last_toast, "SUB DELAY|+250 ms"), "+250");
    prospero_subtitle_nudge_delay(-250);
    TEST_ASSERT(!strcmp(g_test_last_toast, "SUB DELAY|0 ms (sync)"), "back to 0");
    prospero_subtitle_nudge_delay(-100000);
    TEST_ASSERT(prospero_subtitle_delay_ms == -PROSPERO_SUBTITLE_MAX_DELAY_MS, "clamped low");
    prospero_subtitle_nudge_delay(300000);
    TEST_ASSERT(prospero_subtitle_delay_ms == PROSPERO_SUBTITLE_MAX_DELAY_MS, "clamped high");

    prospero_secondary_nudge_delay(100);
    TEST_ASSERT(prospero_secondary_delay_ms == 100 && !strcmp(g_test_last_toast, "2ND SUB DELAY|+100 ms"), "2nd +100");
    prospero_secondary_nudge_delay(-100);
    TEST_ASSERT(!strcmp(g_test_last_toast, "2ND SUB DELAY|0 ms (sync)"), "2nd 0");
    prospero_secondary_nudge_delay(-999999);
    TEST_ASSERT(prospero_secondary_delay_ms == -PROSPERO_SUBTITLE_MAX_DELAY_MS, "2nd clamp low");
    prospero_secondary_nudge_delay(9999999);
    TEST_ASSERT(prospero_secondary_delay_ms == PROSPERO_SUBTITLE_MAX_DELAY_MS, "2nd clamp high");

    prospero_subtitle_delay_ms = 500;
    prospero_subtitle_time_scale = 2.0;
    prospero_subtitle_use_external = 1;
    TEST_ASSERT(prospero_subtitle_position(10.0) == 19.5, "SRT: scale then delay");
    prospero_subtitle_use_external = 0;
    TEST_ASSERT(prospero_subtitle_position(10.0) == 9.5, "embedded: no scale");
    TEST_ASSERT(prospero_subtitle_position(0.1) == 0.0, "never negative");

    int cancels = ss_cancel_calls;
    prospero_subtitle_clear();
    TEST_ASSERT(prospero_subtitle_delay_ms == 0 && prospero_subtitle_time_scale == 1.0 &&
                prospero_secondary_delay_ms == 0 && ss_cancel_calls == cancels + 1, "clear resets sync");

    prospero_subtitle_enabled = 1;
    prospero_subtitle_toggle();
    TEST_ASSERT(!prospero_subtitle_enabled && !strcmp(g_test_last_toast, "SUBTITLES|NO SUPPORTED TEXT TRACK"), "no track");
    mkdir(SB_DIR, 0755);
    sb_write(SB_DIR "/controls.srt", SB_SRT);
    TEST_ASSERT(prospero_subtitle_load_file_quiet(SB_DIR "/controls.srt") == 4, "load for toggle");
    prospero_subtitle_toggle();
    TEST_ASSERT(prospero_subtitle_enabled && !strcmp(g_test_last_toast, "SUBTITLES|ON"), "on");
    prospero_subtitle_toggle();
    TEST_ASSERT(!prospero_subtitle_enabled && !strcmp(g_test_last_toast, "SUBTITLES|OFF"), "off");
    sb_reset_state();
    TEST_PASS();
}

static void sb_choice(void)
{
    TEST_START("Subtitles: embedded track choice and stream facts");
    sb_reset_state();
    AVStream *s[6] = {
        sb_stream(AVMEDIA_TYPE_VIDEO, AV_CODEC_ID_HEVC, "", "", 0, NULL),
        sb_stream(AVMEDIA_TYPE_SUBTITLE, AV_CODEC_ID_SUBRIP, "eng", "", AV_DISPOSITION_DEFAULT, "2"),
        sb_stream(AVMEDIA_TYPE_SUBTITLE, AV_CODEC_ID_SUBRIP, "eng", "", 0, "800"),
        sb_stream(AVMEDIA_TYPE_SUBTITLE, AV_CODEC_ID_ASS, "fre", "Commentary", 0, NULL),
        sb_stream(AVMEDIA_TYPE_SUBTITLE, AV_CODEC_ID_DVD_SUBTITLE, "eng", "", 0, NULL),
        sb_stream(AVMEDIA_TYPE_SUBTITLE, AV_CODEC_ID_SUBRIP, "eng", "English SDH", AV_DISPOSITION_HEARING_IMPAIRED, "30"),
    };
    AVFormatContext *f = sb_format(6, s);

    TEST_ASSERT(prospero_subtitle_declared_cues(s[1]) == 2 && prospero_subtitle_declared_cues(s[2]) == 800, "cue counts");
    TEST_ASSERT(prospero_subtitle_declared_cues(s[3]) == -1 && prospero_subtitle_declared_cues(NULL) == -1, "untagged");
    sb_dict_set(s[0]->metadata, "NUMBER_OF_FRAMES", "-5");
    TEST_ASSERT(prospero_subtitle_declared_cues(s[0]) == -1, "negative count ignored");
    TEST_ASSERT(prospero_subtitle_stream_rank(s[2]) == 2 && prospero_subtitle_stream_rank(s[3]) == 0 &&
                prospero_subtitle_stream_rank(NULL) == 0, "rank");
    TEST_ASSERT(!prospero_subtitle_stream_is_forced(s[2]) && !prospero_subtitle_stream_is_forced(NULL), "not forced");
    TEST_ASSERT(prospero_embedded_subtitle_supported(AV_CODEC_ID_MOV_TEXT) &&
                !prospero_embedded_subtitle_supported(AV_CODEC_ID_HDMV_PGS_SUBTITLE) &&
                prospero_embedded_subtitle_is_bitmap(AV_CODEC_ID_HDMV_PGS_SUBTITLE), "codec kinds");

    TEST_ASSERT(prospero_embedded_subtitle_open(NULL) == 0, "no file");
    /* The default English track holds two cues: the 800-cue one wins. */
    TEST_ASSERT(prospero_embedded_subtitle_open(f) == 1 && prospero_embedded_subtitle_stream_index == 2,
                "full track over the near-empty default");
    TEST_ASSERT(!strcmp(g_test_last_toast, "EMBEDDED SUBTITLES|eng / subrip") && dbg_sub_cid == AV_CODEC_ID_SUBRIP, "toast");
    TEST_ASSERT(prospero_embedded_subtitle_ctx == NULL, "SubRip needs no decoder");

    prospero_subtitle_requested_stream = 3;
    TEST_ASSERT(prospero_embedded_subtitle_open(f) == 1 && prospero_embedded_subtitle_stream_index == 3 &&
                prospero_embedded_subtitle_ctx != NULL, "requested ASS track, decoder open");
    TEST_ASSERT(!strcmp(g_test_last_toast, "EMBEDDED SUBTITLES|fre / ass"), "ASS toast");
    prospero_subtitle_requested_stream = 4;     /* DVD pictures: not a track EVO shows */
    TEST_ASSERT(prospero_embedded_subtitle_open(f) == 1 && prospero_embedded_subtitle_stream_index == 2,
                "unsupported request falls back to the best");
    prospero_subtitle_requested_stream = 99;
    TEST_ASSERT(prospero_embedded_subtitle_open(f) == 1 && prospero_embedded_subtitle_stream_index == 2, "out of range");

    prospero_subtitle_requested_stream = 3;
    sb_no_decoder = 1;
    TEST_ASSERT(prospero_embedded_subtitle_open(f) == 0 && prospero_embedded_subtitle_stream_index == -1, "no decoder");
    TEST_ASSERT(!strcmp(g_test_last_toast, "SUBTITLES|TEXT DECODER NOT FOUND"), "told");
    sb_no_decoder = 0;
    int frees = sb_free_calls;
    sb_open_rc = -1;
    TEST_ASSERT(prospero_embedded_subtitle_open(f) == 0 && sb_free_calls == frees + 1 &&
                !strcmp(g_test_last_toast, "SUBTITLES|TEXT DECODER FAILED"), "open fails, context freed");
    sb_open_rc = 0;
    sb_params_rc = -1;
    TEST_ASSERT(prospero_embedded_subtitle_open(f) == 0, "parameters fail");
    sb_params_rc = 0;
    sb_alloc_fail = 1;
    TEST_ASSERT(prospero_embedded_subtitle_open(f) == 0, "allocation fails");
    sb_alloc_fail = 0;
    prospero_subtitle_requested_stream = -2;
    prospero_embedded_subtitle_close();
    sb_format_free(f);

    /* Forced English: wrong when the audio is Japanese, right when it is English. */
    AVStream *g[3] = {
        sb_stream(AVMEDIA_TYPE_AUDIO, AV_CODEC_ID_AAC, "jpn", "", 0, NULL),
        sb_stream(AVMEDIA_TYPE_SUBTITLE, AV_CODEC_ID_SUBRIP, "eng", "English (Forced)", AV_DISPOSITION_DEFAULT, NULL),
        sb_stream(AVMEDIA_TYPE_SUBTITLE, AV_CODEC_ID_SUBRIP, "eng", "", 0, NULL),
    };
    f = sb_format(3, g);
    play_fmt = f;
    audio_stream_index = 0;
    TEST_ASSERT(prospero_subtitle_stream_is_forced(g[1]), "forced by title");
    TEST_ASSERT(prospero_embedded_subtitle_open(f) == 1 && prospero_embedded_subtitle_stream_index == 2,
                "Japanese audio: full English track");
    ((AVDictionary *)g[0]->metadata)->count = 0;
    sb_dict_set(g[0]->metadata, "language", "eng");
    TEST_ASSERT(prospero_embedded_subtitle_open(f) == 1 && prospero_embedded_subtitle_stream_index == 1,
                "English audio: just the signs");
    prospero_embedded_subtitle_close();
    play_fmt = NULL;
    audio_stream_index = -1;
    sb_format_free(f);

    /* Picture tracks. */
    AVStream *p[2] = {
        sb_stream(AVMEDIA_TYPE_SUBTITLE, AV_CODEC_ID_HDMV_PGS_SUBTITLE, "fre", "", 0, NULL),
        sb_stream(AVMEDIA_TYPE_SUBTITLE, AV_CODEC_ID_HDMV_PGS_SUBTITLE, "eng", "", 0, NULL),
    };
    f = sb_format(2, p);
    TEST_ASSERT(prospero_embedded_subtitle_open(f) == 1 && prospero_embedded_subtitle_stream_index == 1,
                "only pictures: the English one");
    prospero_embedded_subtitle_close();
    sb_format_free(f);

    AVStream *q[2] = {
        sb_stream(AVMEDIA_TYPE_SUBTITLE, AV_CODEC_ID_SUBRIP, "spa", "", 0, NULL),
        sb_stream(AVMEDIA_TYPE_SUBTITLE, AV_CODEC_ID_HDMV_PGS_SUBTITLE, "eng", "", 0, NULL),
    };
    f = sb_format(2, q);
    TEST_ASSERT(prospero_embedded_subtitle_open(f) == 1 && prospero_embedded_subtitle_stream_index == 1,
                "English pictures beat Spanish text");
    q[1]->disposition = AV_DISPOSITION_FORCED;
    TEST_ASSERT(prospero_embedded_subtitle_open(f) == 1 && prospero_embedded_subtitle_stream_index == 0,
                "but not forced pictures");
    prospero_embedded_subtitle_close();
    sb_format_free(f);
    sb_reset_state();
    TEST_PASS();
}

/* Shared by the cue tests: video, SubRip eng, ASS fre, PGS eng. */
static AVFormatContext *sb_film(void)
{
    AVStream *s[4] = {
        sb_stream(AVMEDIA_TYPE_VIDEO, AV_CODEC_ID_HEVC, "", "", 0, NULL),
        sb_stream(AVMEDIA_TYPE_SUBTITLE, AV_CODEC_ID_SUBRIP, "eng", "", 0, NULL),
        sb_stream(AVMEDIA_TYPE_SUBTITLE, AV_CODEC_ID_ASS, "fre", "", 0, NULL),
        sb_stream(AVMEDIA_TYPE_SUBTITLE, AV_CODEC_ID_HDMV_PGS_SUBTITLE, "eng", "", 0, NULL),
    };
    return sb_format(4, s);
}

static void sb_cues(void)
{
    TEST_START("Subtitles: embedded cues, primary and secondary");
    sb_reset_state();
    AVFormatContext *f = sb_film();
    play_fmt = f;
    snprintf(current_media_path, 512, "%s", "/mnt/usb0/film.mkv");
    TEST_ASSERT(prospero_embedded_subtitle_open(f) == 1 && prospero_embedded_subtitle_stream_index == 1, "SubRip primary");

    int added = dbg_sub_added, blank = dbg_sub_blank;
    sb_text_packet(1, 5000, 2000, "<i>Hi</i> there");
    char out[256];
    TEST_ASSERT(prospero_embedded_subtitle_text_at(6.0, out, sizeof out) && !strcmp(out, "Hi there"), "cue shown");
    TEST_ASSERT(!prospero_embedded_subtitle_text_at(8.0, out, sizeof out) && !out[0], "after it");
    TEST_ASSERT(dbg_sub_added == added + 1, "counted");
    {
        AVPacket p;
        memset(&p, 0, sizeof p);
        p.stream_index = 1;
        p.pts = AV_NOPTS_VALUE;
        p.dts = 10000;
        p.data = (uint8_t *)"{\\b1}Bold";
        p.size = 9;
        prospero_embedded_subtitle_decode_packet(&p);
    }
    TEST_ASSERT(prospero_embedded_subtitle_text_at(14.5, out, sizeof out) && !strcmp(out, "Bold"),
                "dts used, five seconds when no duration");
    sb_text_packet(1, 20000, 1000, "<i></i>");
    TEST_ASSERT(dbg_sub_blank == blank + 1, "blank counted");
    sb_text_packet(1, 21000, 1000, NULL);
    sb_text_packet(2, 6000, 1000, "not ours");
    sb_text_packet(1, 6000, 3000, "later");
    TEST_ASSERT(prospero_embedded_subtitle_text_at(6.5, out, sizeof out) && !strcmp(out, "later"),
                "overlap: the later cue");
    prospero_embedded_subtitle_decode_packet(NULL);
    TEST_ASSERT(!prospero_embedded_subtitle_text_at(1.0, NULL, 0), "no buffer");
    TEST_ASSERT(prospero_subtitle_wants_stream(1) && !prospero_subtitle_wants_stream(2) &&
                !prospero_subtitle_wants_stream(-1), "demux keeps the primary only");

    /* Secondary: refusals first. */
    TEST_ASSERT(!prospero_secondary_subtitle_select(-1) && !strcmp(g_test_last_toast, "SECONDARY SUBTITLES|NO EXTERNAL SRT"), "no SRT");
    TEST_ASSERT(!prospero_secondary_subtitle_select(1) && !strcmp(g_test_last_toast, "SECONDARY SUBTITLES|THAT IS THE PRIMARY TRACK"), "primary");
    TEST_ASSERT(!prospero_secondary_subtitle_select(0) && !strcmp(g_test_last_toast, "SECONDARY SUBTITLES|NOT A TEXT TRACK"), "video");
    TEST_ASSERT(!prospero_secondary_subtitle_select(3), "pictures are never the secondary");

    TEST_ASSERT(prospero_secondary_subtitle_select(2) && prospero_secondary_subtitle_active() &&
                prospero_secondary_subtitle_requested == 2, "ASS secondary");
    TEST_ASSERT(prospero_subtitle_wants_stream(2), "demux now keeps it");

    sb_next.num_rects = 1;
    AVSubtitleRect r1;
    memset(&r1, 0, sizeof r1);
    r1.type = SUBTITLE_ASS;
    r1.ass = "0,0,Default,,0,0,0,,Bonjour\\Nmonde";
    AVSubtitleRect *rects[2] = {&r1, NULL};
    sb_next.rects = rects;
    sb_next.pts = AV_NOPTS_VALUE;
    sb_next.start_display_time = 0;
    sb_next.end_display_time = 2000;
    sb_text_packet(2, 30000, 0, "x");
    TEST_ASSERT(prospero_secondary_subtitle_text_at(31.0, out, sizeof out) && !strcmp(out, "Bonjour\nmonde"), "ASS payload");
    prospero_secondary_nudge_delay(1000);
    TEST_ASSERT(prospero_secondary_subtitle_text_at(32.5, out, sizeof out), "secondary delay applies");
    prospero_secondary_delay_ms = 0;

    r1.ass = "Dialogue: 0,0:00:01.00,0:00:02.00,Default,,0,0,0,,Old style";
    sb_next.pts = 40 * (int64_t)AV_TIME_BASE;
    sb_next.end_display_time = 0;                /* no end: packet length */
    sb_text_packet(2, 99000, 1500, "x");
    TEST_ASSERT(prospero_secondary_subtitle_text_at(41.0, out, sizeof out) && !strcmp(out, "Old style"),
                "Dialogue: line, decoder pts, packet length");
    r1.ass = NULL;
    r1.text = "Plain text rect";
    sb_next.pts = AV_NOPTS_VALUE;
    sb_next.end_display_time = 500000;           /* over two minutes: packet length */
    sb_next.num_rects = 2;
    sb_text_packet(2, 50000, 1000, "x");
    TEST_ASSERT(prospero_secondary_subtitle_text_at(50.5, out, sizeof out) && !strcmp(out, "Plain text rect"),
                "text rect, null rect skipped");
    TEST_ASSERT(!prospero_secondary_subtitle_text_at(51.5, out, sizeof out), "ended with the packet");
    int subfree = sb_subfree_calls;
    sb_decode_rc = -1;
    sb_text_packet(2, 60000, 1000, "x");
    sb_decode_rc = 0;
    sb_got = 0;
    sb_text_packet(2, 61000, 1000, "x");
    sb_got = 1;
    TEST_ASSERT(sb_subfree_calls == subfree + 2 && !prospero_secondary_subtitle_text_at(60.5, out, sizeof out),
                "decode failures add nothing");
    TEST_ASSERT(!prospero_secondary_subtitle_text_at(1.0, NULL, 0), "no buffer");
    memset(&sb_next, 0, sizeof sb_next);

    /* Re-open of the same file keeps the secondary; another file drops it. */
    TEST_ASSERT(prospero_secondary_subtitle_open(f) == 1 && prospero_secondary_subtitle_stream_index == 2, "kept");
    TEST_ASSERT(prospero_secondary_subtitle_open(NULL) == 0, "no file");
    snprintf(current_media_path, 512, "%s", "/mnt/usb0/other.mkv");
    TEST_ASSERT(prospero_secondary_subtitle_open(f) == 0 &&
                prospero_secondary_subtitle_requested == PROSPERO_SECONDARY_NONE, "other film");
    snprintf(current_media_path, 512, "%s", "/mnt/usb0/film.mkv");
    TEST_ASSERT(prospero_secondary_subtitle_select(2), "again");
    prospero_secondary_subtitle_requested = 1;    /* the primary's own track */
    TEST_ASSERT(prospero_secondary_subtitle_open(f) == 0, "never the primary's track");

    /* The SRT as the secondary. */
    mkdir(SB_DIR, 0755);
    sb_write(SB_DIR "/sec.srt", "1\n00:00:01,000 --> 00:00:03,000\nsrt line\n");
    TEST_ASSERT(prospero_subtitle_load_file_quiet(SB_DIR "/sec.srt") == 1, "SRT");
    TEST_ASSERT(prospero_secondary_subtitle_select(-1) && prospero_secondary_use_external &&
                !strcmp(g_test_last_toast, "SECONDARY SUBTITLES|EXTERNAL SRT"), "SRT as secondary");
    prospero_subtitle_time_scale = 2.0;
    TEST_ASSERT(prospero_secondary_subtitle_text_at(1.0, out, sizeof out) && !strcmp(out, "srt line"),
                "the SRT's frame-rate ratio follows it");
    prospero_subtitle_time_scale = 1.0;
    prospero_secondary_subtitle_requested = -1;
    TEST_ASSERT(prospero_secondary_subtitle_open(f) == 1 && prospero_secondary_use_external, "re-open keeps the SRT");
    prospero_subtitle_use_external = 1;
    TEST_ASSERT(!prospero_secondary_subtitle_active(), "one SRT cannot be both");
    TEST_ASSERT(!prospero_secondary_subtitle_select(-1) &&
                !strcmp(g_test_last_toast, "SECONDARY SUBTITLES|THE SRT IS THE PRIMARY TRACK"), "refused");
    TEST_ASSERT(prospero_secondary_subtitle_open(f) == 0, "re-open: SRT is primary");
    prospero_subtitle_use_external = 0;

    TEST_ASSERT(prospero_secondary_subtitle_select(PROSPERO_SECONDARY_NONE) && !prospero_secondary_subtitle_active() &&
                !strcmp(g_test_last_toast, "SECONDARY SUBTITLES|OFF"), "off");
    play_fmt = NULL;
    TEST_ASSERT(!prospero_secondary_subtitle_select(2), "nothing playing");
    play_fmt = f;

    /* A seek empties both rings and flushes the secondary decoder. */
    TEST_ASSERT(prospero_secondary_subtitle_select(2), "secondary back");
    int flushes = sb_flush_calls;
    prospero_embedded_subtitle_reset();
    TEST_ASSERT(sb_flush_calls == flushes + 1 && !prospero_embedded_subtitle_text_at(6.5, out, sizeof out), "seek");
    prospero_embedded_subtitle_close();
    TEST_ASSERT(prospero_embedded_subtitle_stream_index == -1 && prospero_secondary_subtitle_stream_index == -1 &&
                !prospero_secondary_use_external, "closed");
    sb_format_free(f);
    sb_reset_state();
    TEST_PASS();
}

static void sb_switch(void)
{
    TEST_START("Subtitles: switch primary track in place");
    sb_reset_state();
    AVFormatContext *f = sb_film();
    play_fmt = f;
    snprintf(current_media_path, 512, "%s", "/mnt/usb0/film.mkv");
    prospero_embedded_subtitle_open(f);

    TEST_ASSERT(!prospero_subtitle_select_primary(-1), "no SRT to switch to");
    TEST_ASSERT(!prospero_subtitle_select_primary(0) && !prospero_subtitle_select_primary(9), "not a subtitle");
    TEST_ASSERT(prospero_subtitle_select_primary(1) && prospero_embedded_subtitle_stream_index == 1, "same track");
    TEST_ASSERT(prospero_secondary_subtitle_select(2), "ASS secondary");
    TEST_ASSERT(prospero_subtitle_select_primary(2) && prospero_embedded_subtitle_stream_index == 2 &&
                prospero_secondary_subtitle_stream_index == -1 &&
                prospero_secondary_subtitle_requested == PROSPERO_SECONDARY_NONE, "takes the secondary's track");
    TEST_ASSERT(prospero_subtitle_select_primary(3) && prospero_embedded_subtitle_stream_index == 3, "pictures");

    mkdir(SB_DIR, 0755);
    sb_write(SB_DIR "/p.srt", "1\n00:00:01,000 --> 00:00:03,000\nsrt\n");
    prospero_subtitle_load_file_quiet(SB_DIR "/p.srt");
    TEST_ASSERT(prospero_secondary_subtitle_select(-1), "SRT secondary");
    TEST_ASSERT(prospero_subtitle_select_primary(-1) && prospero_subtitle_use_external &&
                !prospero_secondary_use_external, "SRT moves to primary");
    play_fmt = NULL;
    TEST_ASSERT(!prospero_subtitle_select_primary(1), "nothing playing");
    play_fmt = f;

    /* The re-open path the D-pad cycler uses. */
    int calls = sb_start_calls;
    current_media_path[0] = 0;
    prospero_subtitle_apply_track(1);
    TEST_ASSERT(sb_start_calls == calls, "nothing open: nothing done");
    snprintf(current_media_path, 512, "%s", "/mnt/usb0/film.mkv");
    resume_base_offset_seconds = 100.0;
    audio_ctx = (AVCodecContext *)f;             /* any non-NULL: audio is playing */
    audio_handle = 1;
    audio_clock_seconds = 20.0;
    player_paused = 1;
    prospero_secondary_subtitle_requested = 1;
    prospero_subtitle_apply_track(1);
    TEST_ASSERT(sb_start_calls == calls + 1 && sb_start_pos == 120.0 &&
                !strcmp(sb_start_path, "/mnt/usb0/film.mkv"), "re-opened at the audio clock");
    TEST_ASSERT(player_paused == 1 && prospero_subtitle_requested_stream == 1 &&
                prospero_secondary_subtitle_requested == PROSPERO_SECONDARY_NONE &&
                !strcmp(g_test_last_toast, "SUBTITLES|eng / subrip"), "paused kept, label");
    audio_ctx = NULL;
    resume_base_offset_seconds = -50.0;
    video_clock_seconds = 10.0;
    prospero_subtitle_apply_track(-1);
    TEST_ASSERT(sb_start_pos == 0.0 && !strcmp(g_test_last_toast, "SUBTITLES|EXTERNAL SRT"), "video clock, not negative");
    prospero_subtitle_apply_track(42);
    TEST_ASSERT(!strcmp(g_test_last_toast, "SUBTITLES|EMBEDDED TEXT"), "unknown stream label");
    sb_start_rc = 0;
    prospero_subtitle_apply_track(2);
    TEST_ASSERT(prospero_subtitle_requested_stream == -2 &&
                !strcmp(g_test_last_toast, "SUBTITLES|TRACK CHANGE FAILED"), "failed re-open");
    sb_start_rc = 1;
    resume_base_offset_seconds = 0.0;
    prospero_embedded_subtitle_close();
    sb_format_free(f);
    sb_reset_state();
    TEST_PASS();
}

static uint32_t sb_px(const ProsperoSubtitleImage *im, int x, int y) { return im->pixels[y * im->w + x]; }

static void sb_pgs(void)
{
    TEST_START("Subtitles: PGS pictures composed and timed");
    sb_reset_state();
    AVFormatContext *f = sb_film();
    play_fmt = f;
    prospero_subtitle_requested_stream = 3;
    TEST_ASSERT(prospero_embedded_subtitle_open(f) == 1 && prospero_embedded_subtitle_stream_index == 3, "PGS primary");

    uint32_t pal[4] = {0x00000000u, 0xFF112233u, 0x80AABBCCu, 0xFFFFFFFFu};
    uint8_t a[8] = {1, 1, 2, 2, 3, 3, 1, 1};     /* 4x2 */
    uint8_t b[2] = {2, 3};                       /* 2x1 */
    AVSubtitleRect r1, r2, bad;
    memset(&r1, 0, sizeof r1);
    memset(&r2, 0, sizeof r2);
    memset(&bad, 0, sizeof bad);
    r1.type = r2.type = bad.type = SUBTITLE_BITMAP;
    r1.x = 100; r1.y = 900; r1.w = 4; r1.h = 2; r1.nb_colors = 4;
    r1.data[0] = a; r1.data[1] = (uint8_t *)pal; r1.linesize[0] = 4;
    r2.x = 110; r2.y = 905; r2.w = 2; r2.h = 1; r2.nb_colors = 0;
    r2.data[0] = b; r2.data[1] = (uint8_t *)pal; r2.linesize[0] = 2;
    bad.w = 0;
    AVSubtitleRect *rects[3] = {&r1, &bad, &r2};
    sb_next.rects = rects;
    sb_next.num_rects = 3;
    sb_next.pts = AV_NOPTS_VALUE;
    sb_next.end_display_time = 3000;
    sb_text_packet(3, 10000, 0, "pgs");

    ProsperoSubtitleImage im;
    TEST_ASSERT(prospero_embedded_subtitle_image_at(11.0, &im) == 1, "picture shown");
    TEST_ASSERT(im.x == 100 && im.y == 900 && im.w == 12 && im.h == 6 &&
                im.canvas_w == 1920 && im.canvas_h == 1080, "box over both rects");
    TEST_ASSERT(sb_px(&im, 0, 0) == 0xFF332211u && sb_px(&im, 2, 0) == 0x80CCBBAAu &&
                sb_px(&im, 0, 1) == 0xFFFFFFFFu, "palette turned to 0xAABBGGRR");
    TEST_ASSERT(sb_px(&im, 10, 5) == 0x80CCBBAAu && sb_px(&im, 11, 5) == 0xFFFFFFFFu &&
                sb_px(&im, 6, 3) == 0, "second rect placed, gap transparent");
    TEST_ASSERT(prospero_embedded_subtitle_image_at(11.5, &im) == 1 && im.w == 12, "same cue again");
    TEST_ASSERT(prospero_embedded_subtitle_image_at(14.0, &im) == 0, "ended");
    TEST_ASSERT(!prospero_embedded_subtitle_image_at(11.0, NULL), "no output");

    /* An empty display set clears the screen early. */
    sb_next.end_display_time = 60000;
    sb_text_packet(3, 20000, 0, "pgs");
    sb_next.num_rects = 0;
    sb_text_packet(3, 22000, 0, "pgs");
    TEST_ASSERT(prospero_embedded_subtitle_image_at(21.0, &im) == 1, "second picture up");
    TEST_ASSERT(prospero_embedded_subtitle_image_at(23.0, &im) == 0, "cleared at 22 s");

    /* Only bad rects: also a clear. Too large a box: dropped. */
    AVSubtitleRect *onlybad[1] = {&bad};
    sb_next.rects = onlybad;
    sb_next.num_rects = 1;
    sb_text_packet(3, 24000, 0, "pgs");
    AVSubtitleRect huge = r1;
    huge.x = 0; huge.y = 0; huge.w = 1; huge.h = 1;
    AVSubtitleRect far = r1;
    far.x = 5000; far.y = 3000; far.w = 1; far.h = 1;
    AVSubtitleRect *big[2] = {&huge, &far};
    sb_next.rects = big;
    sb_next.num_rects = 2;
    sb_text_packet(3, 25000, 0, "pgs");
    TEST_ASSERT(prospero_embedded_subtitle_image_at(25.5, &im) == 0, "box over 4096x2160 dropped");

    /* 200 pictures: the ring holds 192, shown pictures go first. */
    sb_next.rects = rects;
    sb_next.num_rects = 1;
    sb_next.end_display_time = 500;
    for (int i = 0; i < 200; i++)
        sb_text_packet(3, 100000 + i * 1000, 0, "pgs");
    TEST_ASSERT(prospero_embedded_subtitle_image_at(100.2, &im) == 0, "oldest dropped");
    TEST_ASSERT(prospero_embedded_subtitle_image_at(299.2, &im) == 1, "newest kept");
    for (int i = 0; i < 5; i++)
        sb_text_packet(3, 400000 + i * 1000, 0, "pgs");   /* pictures already shown go first */
    TEST_ASSERT(prospero_embedded_subtitle_image_at(400.2, &im) == 1, "new picture in");
    memset(&sb_next, 0, sizeof sb_next);
    prospero_embedded_subtitle_close();
    sb_format_free(f);
    sb_reset_state();
    TEST_PASS();
}

static void sb_samples(void)
{
    TEST_START("Subtitles: picker cue list and sample lines");
    sb_reset_state();
    char p[256], s[256];
    double st = -1, en = -1;
    TEST_ASSERT(prospero_subtitle_get_cue_count(0) == 0 && prospero_subtitle_get_cue_count(1) == 0, "nothing");
    TEST_ASSERT(!prospero_subtitle_get_cue_info(0, 0, &st, &en, p, sizeof p) && st == 0.0, "no cue");
    TEST_ASSERT(!prospero_subtitle_get_cue_info(0, -1, NULL, NULL, p, sizeof p) &&
                !prospero_subtitle_get_cue_info(0, 0, NULL, NULL, NULL, 0), "bad args");
    prospero_subtitle_sample_random_cues(p, sizeof p, s, sizeof s);
    TEST_ASSERT(!p[0] && !s[0], "no samples");

    mkdir(SB_DIR, 0755);
    sb_write(SB_DIR "/s.srt",
             "1\n00:00:01,000 --> 00:00:02,000\nShort\n\n"
             "2\n00:00:05,000 --> 00:00:07,000\nThis line is a good medium length one\nwith a second row\n\n"
             "3\n00:00:20,000 --> 00:00:21,000\nAnother sentence of a decent length here.\n");
    TEST_ASSERT(prospero_subtitle_load_file_quiet(SB_DIR "/s.srt") == 3, "SRT");
    TEST_ASSERT(prospero_subtitle_get_cue_count(0) == 3, "SRT count (not the selected track yet)");
    prospero_subtitle_use_external = 1;
    TEST_ASSERT(prospero_subtitle_get_cue_count(0) == 3, "SRT count");
    TEST_ASSERT(prospero_subtitle_get_cue_info(0, 1, &st, &en, p, sizeof p) && st == 5.0 && en == 7.0 &&
                !strcmp(p, "This line is a good medium length one with a second row"), "one line for the picker");
    TEST_ASSERT(!prospero_subtitle_get_cue_info(0, 3, &st, &en, p, sizeof p), "past the end");

    prospero_subtitle_sample_cue_text(6.0, p, sizeof p, s, sizeof s);
    TEST_ASSERT(!strcmp(p, "This line is a good medium length one with a second row") && !s[0], "active cue");
    prospero_subtitle_sample_cue_text(15.0, p, sizeof p, s, sizeof s);
    TEST_ASSERT(!strcmp(p, "Another sentence of a decent length here."), "nearest cue");
    prospero_subtitle_sample_cue_text_by_index(0.0, 0, p, sizeof p, s, sizeof s);
    TEST_ASSERT(!strcmp(p, "Short"), "by index");

    prospero_subtitle_sample_random_cues(p, sizeof p, s, sizeof s);
    TEST_ASSERT(p[0] && s[0] && strcmp(p, s) != 0, "two different lines");
    TEST_ASSERT(strcmp(p, "Short") != 0, "a short line is not picked");

    /* SRT as the secondary, embedded SubRip as the primary. */
    AVFormatContext *f = sb_film();
    play_fmt = f;
    snprintf(current_media_path, 512, "%s", "/mnt/usb0/samples.mkv");
    prospero_subtitle_use_external = 0;
    prospero_embedded_subtitle_open(f);
    TEST_ASSERT(prospero_subtitle_get_cue_count(0) == 0, "embedded: nothing decoded yet");
    TEST_ASSERT(!prospero_subtitle_get_cue_info(0, 0, &st, &en, p, sizeof p), "no info");
    sb_text_packet(1, 5000, 2000, "Embedded line one is fine length");
    sb_text_packet(1, 9000, 2000, "Embedded line two\\Nwraps here");
    TEST_ASSERT(prospero_subtitle_get_cue_count(0) == 2, "ring count");
    TEST_ASSERT(prospero_subtitle_get_cue_info(0, 1, &st, &en, p, sizeof p) && st == 9.0 &&
                !strcmp(p, "Embedded line two wraps here"), "ring cue");
    TEST_ASSERT(prospero_secondary_subtitle_select(-1), "SRT secondary");
    TEST_ASSERT(prospero_subtitle_get_cue_count(1) == 3, "secondary SRT count");
    TEST_ASSERT(prospero_subtitle_get_cue_info(1, 2, &st, &en, s, sizeof s) && st == 20.0, "secondary SRT cue");
    TEST_ASSERT(!prospero_subtitle_get_cue_info(1, 7, &st, &en, s, sizeof s), "secondary past end");

    prospero_subtitle_sample_cue_text(5.5, p, sizeof p, s, sizeof s);
    TEST_ASSERT(!strcmp(p, "Embedded line one is fine length") &&
                !strcmp(s, "This line is a good medium length one with a second row"), "both tracks at 5.5 s");
    prospero_subtitle_sample_cue_text(30.0, p, sizeof p, s, sizeof s);
    TEST_ASSERT(!strcmp(p, "Embedded line two wraps here") &&
                !strcmp(s, "Another sentence of a decent length here."), "nearest on both");
    prospero_subtitle_sample_cue_text_by_index(0.0, 1, p, sizeof p, s, sizeof s);
    TEST_ASSERT(!strcmp(p, "Embedded line two wraps here"), "primary by index");
    prospero_subtitle_sample_random_cues(p, sizeof p, s, sizeof s);
    TEST_ASSERT(p[0] && s[0], "random with a secondary");

    /* Embedded secondary. */
    TEST_ASSERT(prospero_secondary_subtitle_select(2), "ASS secondary");
    TEST_ASSERT(prospero_subtitle_get_cue_count(1) == 0, "secondary: nothing decoded");
    TEST_ASSERT(!prospero_subtitle_get_cue_info(1, 0, &st, &en, s, sizeof s), "secondary: no info");
    AVSubtitleRect r;
    memset(&r, 0, sizeof r);
    r.text = "Deuxieme ligne assez longue pour etre choisie";
    AVSubtitleRect *rects[1] = {&r};
    sb_next.rects = rects;
    sb_next.num_rects = 1;
    sb_next.pts = AV_NOPTS_VALUE;
    sb_next.end_display_time = 1000;
    sb_text_packet(2, 50000, 0, "x");
    TEST_ASSERT(prospero_subtitle_get_cue_count(1) == 1, "secondary ring count");
    TEST_ASSERT(prospero_subtitle_get_cue_info(1, 0, &st, &en, s, sizeof s) && st == 50.0, "secondary ring cue");
    prospero_subtitle_sample_cue_text(80.0, p, sizeof p, s, sizeof s);
    TEST_ASSERT(!strcmp(s, "Deuxieme ligne assez longue pour etre choisie"), "nearest secondary cue");
    prospero_subtitle_sample_random_cues(p, sizeof p, s, sizeof s);
    TEST_ASSERT(!strcmp(s, "Deuxieme ligne assez longue pour etre choisie"), "random secondary");

    /* After a seek the rings are empty; the picker still has the sample pool. */
    prospero_embedded_subtitle_reset();
    TEST_ASSERT(prospero_subtitle_get_cue_count(0) == 2 && prospero_subtitle_get_cue_count(1) == 1, "pool counts");
    TEST_ASSERT(prospero_subtitle_get_cue_info(0, 0, &st, &en, p, sizeof p) &&
                !strcmp(p, "Embedded line one is fine length"), "pool cue");
    TEST_ASSERT(prospero_subtitle_get_cue_info(1, 0, &st, &en, s, sizeof s) &&
                !strcmp(s, "Deuxieme ligne assez longue pour etre choisie"), "pool secondary cue");
    TEST_ASSERT(!prospero_subtitle_get_cue_info(0, 9, &st, &en, p, sizeof p) &&
                !prospero_subtitle_get_cue_info(1, 9, &st, &en, s, sizeof s), "past the pool");
    snprintf(current_media_path, 512, "%s", "/mnt/usb0/next-film.mkv");
    TEST_ASSERT(prospero_subtitle_get_cue_count(0) == 0, "another film empties the pool");
    memset(&sb_next, 0, sizeof sb_next);

    /* More than the ring holds: the oldest goes. */
    char line[64];
    for (int i = 0; i < 1030; i++) {
        snprintf(line, sizeof line, "cue number %d", i);
        sb_text_packet(1, 1000000 + i * 1000, 500, line);
    }
    TEST_ASSERT(prospero_subtitle_get_cue_count(0) == 1024, "ring full");
    TEST_ASSERT(prospero_subtitle_get_cue_info(0, 0, &st, &en, p, sizeof p) && !strcmp(p, "cue number 6"),
                "oldest six dropped");
    prospero_embedded_subtitle_close();
    sb_format_free(f);
    sb_reset_state();
    TEST_PASS();
}

static void sb_autosync(void)
{
    TEST_START("Subtitles: auto-sync start, result, labels");
    sb_reset_state();
    char d[64];
    snprintf(current_media_path, 512, "%s", "http://host/film.mkv");
    TEST_ASSERT(!prospero_subtitle_autosync_available(), "network file");
    TEST_ASSERT(!strcmp(prospero_subtitle_autosync_detail(d, sizeof d), "LOCAL FILES ONLY"), "detail");

    snprintf(current_media_path, 512, "%s", "/mnt/usb0/film.mkv");
    TEST_ASSERT(!strcmp(prospero_subtitle_autosync_detail(d, sizeof d), "SELECT A TRACK"), "no track");
    mkdir(SB_DIR, 0755);
    sb_write(SB_DIR "/as.srt", "00:00:06,000 --> 00:00:10,000\nb\n\n"
                               "00:00:08,000 --> 00:00:09,000\nc\n\n"
                               "00:00:04,000 --> 00:00:05,000\na\n");
    prospero_subtitle_load_file_quiet(SB_DIR "/as.srt");
    prospero_subtitle_use_external = 1;
    TEST_ASSERT(prospero_subtitle_autosync_available(), "SRT on a local file");
    TEST_ASSERT(!strcmp(prospero_subtitle_autosync_detail(d, sizeof d), "MATCH TO AUDIO"), "ready");

    ss_start_rc = 0;
    prospero_subtitle_autosync_toggle();
    TEST_ASSERT(!strcmp(g_test_last_toast, "AUTO-SYNC|Couldn't auto-sync - adjust manually"), "start refused");
    ss_start_rc = 1;
    prospero_subtitle_autosync_toggle();
    TEST_ASSERT(ss_running && ss_sub_stream == -1 && ss_cue_count == 3 && ss_first_start == 4.0 &&
                ss_last_start == 6.0 && ss_last_end == 10.0, "worker gets latest-ending pair last");
    TEST_ASSERT(prospero_subtitle_autosync_running(), "running");
    ss_progress = 42;
    TEST_ASSERT(!strcmp(prospero_subtitle_autosync_detail(d, sizeof d), "ANALYSING... 42%"), "progress");
    prospero_subtitle_autosync_toggle();
    TEST_ASSERT(!ss_running && !strcmp(g_test_last_toast, "AUTO-SYNC|Cancelled"), "cancel");

    prospero_subtitle_autosync_pump();           /* no result */
    ss_have_result = 1;
    ss_result.status = EVO_SUBSYNC_OK;
    ss_result.delay_s = 1.2345;
    ss_result.scale = 25.0 / 23.976;
    prospero_subtitle_autosync_pump();
    TEST_ASSERT(prospero_subtitle_delay_ms == 1235 && prospero_subtitle_time_scale == ss_result.scale &&
                !strcmp(g_test_last_toast, "AUTO-SYNC|+1.2 s, 25->23.976 fps"), "delay and ratio");
    TEST_ASSERT(!strcmp(prospero_subtitle_autosync_detail(d, sizeof d), "25->23.976 fps"), "ratio shown");
    ss_have_result = 1;
    ss_result.delay_s = 0.05;
    ss_result.scale = 1.0;
    prospero_subtitle_autosync_pump();
    TEST_ASSERT(!strcmp(g_test_last_toast, "AUTO-SYNC|Already in sync"), "in sync");
    ss_have_result = 1;
    ss_result.delay_s = -3.0;
    prospero_subtitle_autosync_pump();
    TEST_ASSERT(prospero_subtitle_delay_ms == -3000 &&
                !strcmp(g_test_last_toast, "AUTO-SYNC|Subtitles shifted -3.0 s"), "shift");
    ss_have_result = 1;
    ss_result.delay_s = 500.0;
    prospero_subtitle_autosync_pump();
    TEST_ASSERT(prospero_subtitle_delay_ms == PROSPERO_SUBTITLE_MAX_DELAY_MS, "clamped");
    ss_have_result = 1;
    ss_result.delay_s = -500.0;
    prospero_subtitle_autosync_pump();
    TEST_ASSERT(prospero_subtitle_delay_ms == -PROSPERO_SUBTITLE_MAX_DELAY_MS, "clamped low");
    ss_have_result = 1;
    ss_result.status = EVO_SUBSYNC_LOW_CONF;
    prospero_subtitle_autosync_pump();
    TEST_ASSERT(!strcmp(g_test_last_toast, "AUTO-SYNC|Couldn't auto-sync - adjust manually"), "low confidence");
    g_test_last_toast[0] = 0;
    ss_have_result = 1;
    ss_result.status = EVO_SUBSYNC_CANCELLED;
    prospero_subtitle_autosync_pump();
    TEST_ASSERT(!g_test_last_toast[0], "cancelled: silent");

    /* Embedded track: the worker reads the cues itself; no ratio applied. */
    AVFormatContext *f = sb_film();
    play_fmt = f;
    prospero_subtitle_use_external = 0;
    prospero_embedded_subtitle_open(f);
    ss_have_result = 1;
    ss_result.status = EVO_SUBSYNC_OK;
    g_test_last_toast[0] = 0;
    prospero_subtitle_autosync_pump();
    TEST_ASSERT(!g_test_last_toast[0], "the track changed under the run: ignored");
    TEST_ASSERT(prospero_subtitle_autosync_available(), "embedded text track");
    prospero_subtitle_autosync_toggle();
    TEST_ASSERT(ss_sub_stream == 1 && ss_cue_count == 0, "worker gets the stream");
    ss_running = 0;
    ss_have_result = 1;
    ss_result.status = EVO_SUBSYNC_OK;
    ss_result.delay_s = 2.0;
    ss_result.scale = 25.0 / 23.976;
    prospero_subtitle_time_scale = 1.0;
    prospero_subtitle_autosync_pump();
    TEST_ASSERT(prospero_subtitle_delay_ms == 2000 && prospero_subtitle_time_scale == 1.0, "delay only");
    ss_start_rc = 0;
    prospero_subtitle_autosync_toggle();
    TEST_ASSERT(!strcmp(g_test_last_toast, "AUTO-SYNC|Couldn't auto-sync - adjust manually"), "embedded refused");
    ss_start_rc = 1;
    prospero_subtitle_enabled = 0;
    TEST_ASSERT(!prospero_subtitle_autosync_available(), "subtitles off");
    int starts = ss_start_calls;
    prospero_subtitle_autosync_toggle();
    TEST_ASSERT(ss_start_calls == starts, "nothing to sync");
    prospero_embedded_subtitle_close();
    sb_format_free(f);
    memset(&ss_result, 0, sizeof ss_result);
    sb_reset_state();
    TEST_PASS();
}

/* Strict UTF-8 check for the tests' "valid input stays valid" assertions. */
static int sb_utf8_valid(const char *text)
{
    const unsigned char *p = (const unsigned char *)text;
    while (*p) {
        unsigned int cp;
        int extra;
        if (*p < 0x80) {
            p++;
            continue;
        } else if (*p >= 0xC2 && *p <= 0xDF) {
            extra = 1;
            cp = *p & 0x1Fu;
        } else if (*p >= 0xE0 && *p <= 0xEF) {
            extra = 2;
            cp = *p & 0x0Fu;
        } else if (*p >= 0xF0 && *p <= 0xF4) {
            extra = 3;
            cp = *p & 0x07u;
        } else {
            return 0;
        }
        p++;
        for (int i = 0; i < extra; i++) {
            if ((*p & 0xC0) != 0x80)
                return 0;
            cp = (cp << 6) | (unsigned int)(*p & 0x3F);
            p++;
        }
        if ((extra == 1 && cp < 0x80) ||
            (extra == 2 && cp < 0x800) ||
            (extra == 3 && (cp < 0x10000 || cp > 0x10FFFF)) ||
            (cp >= 0xD800 && cp <= 0xDFFF))
            return 0;
    }
    return 1;
}

/* #389: '<' as text, ASS drawings, \h. */
static void sb_clean_markup(void)
{
    TEST_START("Subtitles: '<' as text, ASS drawings and \\h (#389)");
    char out[512];
    prospero_subtitle_clean_line("I <3 you, Marge.", out, sizeof out);
    TEST_ASSERT(!strcmp(out, "I <3 you, Marge."), "'<' before a digit is text");
    prospero_subtitle_clean_line("2 < 3 is true\\Nsecond line", out, sizeof out);
    TEST_ASSERT(!strcmp(out, "2 < 3 is true\nsecond line"), "'<' before a space is text");
    prospero_subtitle_clean_line("<i>Hello</i> <font color=\"#fff\">there</font>", out, sizeof out);
    TEST_ASSERT(!strcmp(out, "Hello there"), "tags still removed");
    prospero_subtitle_clean_line("a <b", out, sizeof out);
    TEST_ASSERT(!strcmp(out, "a <b"), "no closing '>': text");
    prospero_subtitle_clean_line("{\\p1}m 0 0 l 1920 0 1920 120 0 120{\\p0}Caption", out, sizeof out);
    TEST_ASSERT(!strcmp(out, "Caption"), "drawing dropped, text after \\p0 kept");
    prospero_subtitle_clean_line("{\\pos(10,20)\\b1}Bold", out, sizeof out);
    TEST_ASSERT(!strcmp(out, "Bold"), "\\pos is no drawing");
    prospero_subtitle_clean_line("10\\hkm", out, sizeof out);
    TEST_ASSERT(!strcmp(out, "10 km"), "\\h is a space");
    prospero_subtitle_clean_line("a {not closed", out, sizeof out);
    TEST_ASSERT(!strcmp(out, "a {not closed"), "unclosed brace is text");
    TEST_PASS();
}

static void sb_utf8_limits(void)
{
    TEST_START("Subtitles: UTF-8-safe byte limits");
    sb_reset_state();

    TEST_ASSERT(subtitle_utf8_char_length("A", 4) == 1 &&
                subtitle_utf8_char_length("\xC3\xA9", 4) == 2 &&
                subtitle_utf8_char_length("\xE2\x82\xAC", 4) == 3 &&
                subtitle_utf8_char_length("\xF0\x9F\x98\x80", 4) == 4,
                "UTF-8 character widths");
    TEST_ASSERT(subtitle_utf8_char_length("\xC3\xA9", 1) == 0 &&
                subtitle_utf8_char_length("", 4) == 0,
                "a character over the room is refused");
    TEST_ASSERT(subtitle_utf8_char_length("\xFF", 4) == 1 &&
                subtitle_utf8_char_length("\x80", 4) == 1 &&
                subtitle_utf8_char_length("\xE2\x82", 4) == 1 &&
                subtitle_utf8_char_length("\xE0\x80\x80", 4) == 1 &&
                subtitle_utf8_char_length("\xED\xA0\x80", 4) == 1 &&
                subtitle_utf8_char_length("\xF4\x90\x80\x80", 4) == 1,
                "malformed bytes advance one byte");

    const char *mb[3] = {"\xC3\xA9", "\xE2\x82\xAC", "\xF0\x9F\x98\x80"};
    const size_t mblen[3] = {2, 3, 4};
    char in[1200];
    char out[PROSPERO_SUBTITLE_TEXT_SIZE];
    char line[1024];

    /* 511-byte cue text limit: 2-, 3- and 4-byte characters at the edge. */
    for (int k = 0; k < 3; k++) {
        size_t fit = 511 - mblen[k];
        for (size_t n = fit; n <= fit + 1; n++) {
            memset(in, 'a', n);
            memcpy(in + n, mb[k], mblen[k]);
            in[n + mblen[k]] = 'Z';
            in[n + mblen[k] + 1] = 0;
            prospero_subtitle_clean_line(in, out, sizeof out);
            size_t want = n + mblen[k] <= 511 ? n + mblen[k] : n;
            TEST_ASSERT(strlen(out) == want,
                        "clean stops at a character that does not fit");
            TEST_ASSERT(sb_utf8_valid(out), "clean output stays valid UTF-8");
            if (n + mblen[k] <= 511) {
                TEST_ASSERT(memcmp(out + n, mb[k], mblen[k]) == 0 &&
                            out[want] == 0,
                            "multibyte character fits exactly");
            } else {
                TEST_ASSERT(out[want] == 0 && out[want - 1] == 'a',
                            "no ASCII spliced after a dropped character");
            }
        }
    }
    memset(in, 'a', 511);
    in[511] = 'Z';
    in[512] = 0;
    prospero_subtitle_clean_line(in, out, sizeof out);
    TEST_ASSERT(strlen(out) == 511 && out[511] == 0, "511 ASCII bytes fit");

    memset(in, 'a', 509);
    memcpy(in + 509, "\xE2\x80\xA6", 3);
    in[512] = 'Z';
    in[513] = 0;
    prospero_subtitle_clean_line(in, out, sizeof out);
    TEST_ASSERT(strlen(out) == 509 && sb_utf8_valid(out) && out[509] == 0,
                "ellipsis that does not fit stops the line");

    strcpy(in, "ok\xE2\x82");
    prospero_subtitle_clean_line(in, out, sizeof out);
    TEST_ASSERT(!strncmp(out, "ok", 2) && strlen(out) == 4,
                "malformed tail makes progress");
    memset(in, 'a', 510);
    in[510] = (char)0xE2;
    in[511] = 0;
    prospero_subtitle_clean_line(in, out, sizeof out);
    TEST_ASSERT(strlen(out) == 511 && out[511] == 0,
                "malformed byte at the limit is copied safely");

    /* 512-byte multiline join: newline only when a character follows it. */
    char dst[PROSPERO_SUBTITLE_TEXT_SIZE];
    for (int k = 0; k < 3; k++) {
        size_t fit = 511 - 1 - mblen[k];
        memset(dst, 'a', fit);
        dst[fit] = 0;
        prospero_subtitle_append_text(dst, sizeof dst, mb[k]);
        TEST_ASSERT(strlen(dst) == 511 && sb_utf8_valid(dst),
                    "newline and whole character fit");
        TEST_ASSERT(dst[fit] == '\n' &&
                    memcmp(dst + fit + 1, mb[k], mblen[k]) == 0,
                    "multiline join keeps the character");

        memset(dst, 'a', fit + 1);
        dst[fit + 1] = 0;
        prospero_subtitle_append_text(dst, sizeof dst, mb[k]);
        TEST_ASSERT(strlen(dst) == fit + 1 && dst[fit] == 'a',
                    "no newline when no complete character fits after it");
    }
    dst[0] = 0;
    prospero_subtitle_append_text(dst, sizeof dst, "line \xC3\xA9");
    prospero_subtitle_append_text(dst, sizeof dst, "\xE2\x82\xAC more");
    TEST_ASSERT(!strcmp(dst, "line \xC3\xA9\n\xE2\x82\xAC more") &&
                sb_utf8_valid(dst), "multiline UTF-8 join");

    memset(in, 'a', 507);
    memcpy(in + 507, mb[2], 4);
    in[511] = 'Z';
    in[512] = 0;
    dst[0] = 0;
    prospero_subtitle_append_text(dst, sizeof dst, in);
    TEST_ASSERT(strlen(dst) == 511 && memcmp(dst + 507, mb[2], 4) == 0 &&
                sb_utf8_valid(dst), "append fills to 511 with a whole character");
    memset(in, 'a', 508);
    memcpy(in + 508, mb[2], 4);
    in[512] = 'Z';
    in[513] = 0;
    dst[0] = 0;
    prospero_subtitle_append_text(dst, sizeof dst, in);
    TEST_ASSERT(strlen(dst) == 508 && dst[508] == 0 && sb_utf8_valid(dst),
                "append stops before a character that does not fit");

    /* 1023-byte line limit: 2-, 3- and 4-byte characters at the edge. */
    char text[2048];
    SubtitleText src;
    src.text = text;
    for (int k = 0; k < 3; k++) {
        size_t exact = 1023 - mblen[k];
        for (size_t n = exact; n <= exact + 1; n++) {
            memset(text, 'a', n);
            size_t pos = n;
            memcpy(text + pos, mb[k], mblen[k]);
            pos += mblen[k];
            text[pos++] = 'Z';
            text[pos++] = '\n';
            memcpy(text + pos, "next\n", 6);
            src.pos = 0;

            TEST_ASSERT(subtitle_text_gets(line, sizeof line, &src) != NULL,
                        "gets line");
            size_t want = n + mblen[k] <= 1023 ? n + mblen[k] : n;
            TEST_ASSERT(strlen(line) == want,
                        "gets returns the longest prefix that fits");
            TEST_ASSERT(sb_utf8_valid(line), "gets output stays valid UTF-8");
            if (n + mblen[k] <= 1023) {
                TEST_ASSERT(memcmp(line + n, mb[k], mblen[k]) == 0,
                            "multibyte character fits at the line limit");
            } else {
                TEST_ASSERT(line[want - 1] == 'a',
                            "gets stops before a straddling character");
            }
            TEST_ASSERT(!strcmp(text + src.pos, "next\n"),
                        "gets drains the rest of the physical line");
            TEST_ASSERT(subtitle_text_gets(line, sizeof line, &src) != NULL &&
                        !strcmp(line, "next\n"), "next physical line starts cleanly");
            TEST_ASSERT(subtitle_text_gets(line, sizeof line, &src) == NULL,
                        "end of text");
        }
    }

    {
        const char *tiny_src = "\xE2\x82\xAC" "tail\nnext\n";
        memcpy(text, tiny_src, strlen(tiny_src) + 1);
        src.pos = 0;
        char tiny[2];
        TEST_ASSERT(subtitle_text_gets(tiny, sizeof tiny, &src) == tiny &&
                    tiny[0] == 0,
                    "a first character that cannot fit gives an empty line");
        TEST_ASSERT(!strcmp(text + src.pos, "next\n"),
                    "and the long line is still drained");
        TEST_ASSERT(subtitle_text_gets(line, sizeof line, &src) != NULL &&
                    !strcmp(line, "next\n"), "the following line is read");
    }

    memset(text, 0xFF, 1100);
    text[1100] = '\n';
    memcpy(text + 1101, "after\n", 7);
    src.pos = 0;
    TEST_ASSERT(subtitle_text_gets(line, sizeof line, &src) != NULL &&
                strlen(line) == 1023,
                "malformed long line still yields the byte limit");
    TEST_ASSERT(!strcmp(text + src.pos, "after\n"),
                "malformed tail is drained");
    TEST_ASSERT(subtitle_text_gets(line, sizeof line, &src) != NULL &&
                !strcmp(line, "after\n"), "next line after malformed tail");

    memcpy(text, "ok\n\xE2\x82", 6);
    src.pos = 0;
    TEST_ASSERT(subtitle_text_gets(line, sizeof line, &src) != NULL &&
                !strcmp(line, "ok\n"), "line before malformed tail");
    TEST_ASSERT(subtitle_text_gets(line, sizeof line, &src) != NULL &&
                !strcmp(line, "\xE2\x82"),
                "malformed tail read without overrun");
    TEST_ASSERT(subtitle_text_gets(line, sizeof line, &src) == NULL,
                "malformed tail reaches end");

    /* A long CRLF line drains cleanly, and a split CR is not returned. */
    memset(text, 'a', 1022);
    memcpy(text + 1022, "\r\nnext\r\n", 9);
    src.pos = 0;
    TEST_ASSERT(subtitle_text_gets(line, sizeof line, &src) != NULL &&
                strlen(line) == 1022 && line[1022] == 0,
                "CR split from its LF is trimmed");
    TEST_ASSERT(!strcmp(text + src.pos, "next\r\n"), "CRLF tail consumed");
    TEST_ASSERT(subtitle_text_gets(line, sizeof line, &src) != NULL &&
                !strcmp(line, "next\r\n"), "next CRLF line intact");

    memset(text, 'b', 1100);
    memcpy(text + 1100, "\r\nnext\r\n", 9);
    src.pos = 0;
    TEST_ASSERT(subtitle_text_gets(line, sizeof line, &src) != NULL &&
                strlen(line) == 1023 && line[1022] == 'b',
                "long CRLF line truncates at the byte limit");
    TEST_ASSERT(!strcmp(text + src.pos, "next\r\n") &&
                subtitle_text_gets(line, sizeof line, &src) != NULL &&
                !strcmp(line, "next\r\n"),
                "next line after long CRLF is intact");

    memset(text, 'c', 1021);
    memcpy(text + 1021, "\r\n", 3);
    src.pos = 0;
    TEST_ASSERT(subtitle_text_gets(line, sizeof line, &src) != NULL &&
                strlen(line) == 1023 && line[1021] == '\r' &&
                line[1022] == '\n', "CRLF that fits is kept");

    /* Full parse: a long CRLF line must not produce a fake second line, and
     * the cue after it keeps its own timing. */
    mkdir(SB_DIR, 0755);
    FILE *f = fopen(SB_DIR "/utf8.srt", "wb");
    TEST_ASSERT(f != NULL, "write UTF-8 SRT");
    fputs("1\r\n00:00:01,000 --> 00:00:02,000\r\n", f);
    for (int i = 0; i < 508; i++)
        fputc('a', f);
    fputs("\xE2\x82\xAC" "Z", f);
    for (int i = 0; i < 600; i++)
        fputc('b', f);
    fputs("\r\n\r\n2\r\n00:00:05,000 --> 00:00:07,000\r\n", f);
    fputs("second \xF0\x9F\x98\x80 cue\r\n", f);
    fclose(f);

    TEST_ASSERT(prospero_subtitle_load_file_quiet(SB_DIR "/utf8.srt") == 2,
                "two cues loaded");
    ProsperoSubtitleCue cue_buf;
    const ProsperoSubtitleCue *cue =
        prospero_subtitle_active_cue(1.5, &cue_buf) ? &cue_buf : NULL;
    TEST_ASSERT(cue && cue->start_seconds == 1.0 && cue->end_seconds == 2.0,
                "long line cue timing");
    TEST_ASSERT(cue && strlen(cue->text) == 511 && sb_utf8_valid(cue->text) &&
                memcmp(cue->text + 508, "\xE2\x82\xAC", 3) == 0,
                "long CRLF line keeps a whole final character");
    TEST_ASSERT(cue && !strchr(cue->text, '\n') && !strchr(cue->text, 'b'),
                "long line tail does not become another line");
    cue = prospero_subtitle_active_cue(6.0, &cue_buf) ? &cue_buf : NULL;
    TEST_ASSERT(cue && cue->start_seconds == 5.0 && cue->end_seconds == 7.0 &&
                !strcmp(cue->text, "second \xF0\x9F\x98\x80 cue"),
                "next cue timing and text unchanged");

    f = fopen(SB_DIR "/utf8join.srt", "wb");
    TEST_ASSERT(f != NULL, "write join SRT");
    fputs("1\n00:00:01,000 --> 00:00:02,000\n"
          "line caf\xC3\xA9\n"
          "\xE2\x82\xAC more\n"
          "\xF0\x9F\x98\x80 end\n", f);
    fclose(f);
    TEST_ASSERT(prospero_subtitle_load_file_quiet(SB_DIR "/utf8join.srt") == 1,
                "join SRT loaded");
    cue = prospero_subtitle_active_cue(1.5, &cue_buf) ? &cue_buf : NULL;
    TEST_ASSERT(cue &&
                !strcmp(cue->text, "line caf\xC3\xA9\n\xE2\x82\xAC more\n"
                                   "\xF0\x9F\x98\x80 end") &&
                sb_utf8_valid(cue->text),
                "multiline joins keep whole UTF-8 characters");

    f = fopen(SB_DIR "/utf8bad.srt", "wb");
    TEST_ASSERT(f != NULL, "write malformed SRT");
    fputs("\xEF\xBB\xBF" "1\r\n00:00:01,000 --> 00:00:02,000\r\n"
          "bad \xE2\x82\r\n\r\n"
          "2\r\n00:00:03,000 --> 00:00:04,000\r\n"
          "ok\r\n", f);
    fclose(f);
    TEST_ASSERT(prospero_subtitle_load_file_quiet(SB_DIR "/utf8bad.srt") == 2,
                "malformed line still advances to the next cue");
    cue = prospero_subtitle_active_cue(3.5, &cue_buf) ? &cue_buf : NULL;
    TEST_ASSERT(cue && cue->start_seconds == 3.0 && cue->end_seconds == 4.0 &&
                !strcmp(cue->text, "ok"), "next cue after a malformed tail");

    sb_reset_state();
    TEST_PASS();
}

void test_cov_subtitle(void)
{
    printf("\n[subtitles]\n");
    sb_srt();
    sb_srt_overlap();
    sb_srt_random();
    sb_long_srt();
    sb_srt_cap();
    sb_srt_race();
    sb_sidecar();
    sb_delete();
    sb_controls();
    sb_choice();
    sb_cues();
    sb_switch();
    sb_pgs();
    sb_samples();
    sb_autosync();
    sb_utf8_limits();
    sb_clean_markup();
}
