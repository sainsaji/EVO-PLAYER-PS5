/* Standalone integration test. Link host FFmpeg and stub only the device
 * endpoints. Feed synthetic media. The output contains valid frames only. */
#include "../projects/evoplayer/media/src/evo_audio_out.c"
#include <assert.h>
#include <stdio.h>

int screen = 2, player_paused, video_stream_index = -1;
int video_decode_ready, video_decode_done, audio_stream_index, evo_audio_channels;
volatile int pb_prebuffer_hold, pb_scrub_hold;
double video_clock_seconds, first_video_pts_seconds, resume_base_offset_seconds;
volatile int demux_audio_gap;
pp_playback g_pp_pb;
AVCodecContext *audio_ctx;
AVFormatContext *play_fmt;
static FILE *capture;
static int rejected;
static unsigned opens, closes;
/* Argument 3: "s16" makes the device refuse float ports. */
static int refuse_float;
static size_t width;
void toast(const char *title, const char *msg) { abort(); }
int sceAudioOutOpen(int user, int type, int index, unsigned len, unsigned rate, unsigned format)
{
    assert(len == AUDIO_BLOCK_SAMPLES && rate == 48000);
    assert(format == (unsigned)(evo_audio_channels == 8 ? 2 : 1) + 0u ||
           format == (unsigned)(evo_audio_channels == 8 ? 5 : 4));
    if (format >= 4 && refuse_float)
        return -1;
    width = format >= 4 ? sizeof(float) : sizeof(int16_t);
    return (int)++opens;
}
int sceAudioOutClose(int handle)
{
    assert(handle == 1);
    ++closes;
    return 0;
}
static unsigned char retry[sizeof(((evo_pcm_block *)0)->data)];

void evo_boot_log(const char *fmt, ...) { (void)fmt; }
double evo_media_start_seconds(void) { return 0; }
int evo_pt_is_active(void) { return 0; }
int evo_pt_sample_rate(void) { return 0; }
int evo_pt_grain_frames(void) { return 0; }
size_t evo_pt_grain_bytes(void) { return 0; }
int evo_pt_pop_grain(uint8_t *data, size_t n) { abort(); }
void evo_controller_speaker_feed(const float *p, size_t n, int ch, double time) {}
int evo_controller_speaker_is_phone_active(void) { return 0; }

int sceAudioOutOutput(int handle, const void *ptr)
{
    size_t bytes = width * evo_audio_channels * AUDIO_BLOCK_SAMPLES;
    if (ptr == emergency_pcm) {
        usleep(100);
        return 0;
    }
    if (!rejected) {
        memcpy(retry, ptr, bytes);
        rejected = 1;
        return -1;
    }
    if (rejected <= 3) {
        assert(!memcmp(retry, ptr, bytes) && audio_samples_played == 0);
        if (++rejected <= 3)
            return -1;
        assert(handle == 2);
    }
    unsigned n = audio_queue[evo_audio_queue_state_read_index(&g_audio_q)].frames;
    for (size_t i = n * evo_audio_channels * width; i < bytes; ++i)
        assert(((const uint8_t *)ptr)[i] == 0);
    assert(fwrite(ptr, evo_audio_channels * width, n, capture) == n);
    return 0;
}

int main(int argc, char **argv)
{
    assert(argc == 3 || argc == 4);
    refuse_float = argc == 4 && !strcmp(argv[3], "s16");
    capture = fopen(argv[2], "wb");
    assert(capture && avformat_open_input(&play_fmt, argv[1], NULL, NULL) == 0);
    assert(avformat_find_stream_info(play_fmt, NULL) >= 0);
    const AVCodec *decoder = NULL;
    audio_stream_index = av_find_best_stream(play_fmt, AVMEDIA_TYPE_AUDIO, -1, -1, &decoder, 0);
    assert(audio_stream_index >= 0 && decoder);
    audio_ctx = avcodec_alloc_context3(decoder);
    assert(audio_ctx && avcodec_parameters_to_context(audio_ctx, play_fmt->streams[audio_stream_index]->codecpar) == 0);
    assert(avcodec_open2(audio_ctx, decoder, NULL) == 0);
    evo_audio_channels = audio_ctx->ch_layout.nb_channels > 2 ? 8 : 2;
    audio_handle = evo_audio_port_open(evo_audio_channels);
    assert(audio_handle == 1);
    audio_thread_running = audio_decode_thread_running = 1;
    evo_audio_queue_reset();
    assert(pthread_create(&audio_thread, NULL, audio_output_thread, NULL) == 0);
    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    assert(pkt && frame);
    while (av_read_frame(play_fmt, pkt) >= 0) {
        if (pkt->stream_index == audio_stream_index)
            decode_packet(pkt, frame);
        av_packet_unref(pkt);
    }
    decode_packet(NULL, frame);
    drain_pcm();
    while (evo_audio_queue_count()) {
        assert(port_available());
        usleep(100);
    }
    /* A picture waits 1 s past the last sample. The clock stands still until
     * the track is known to be over, then reaches that picture and stops. */
    const long long media = audio_samples_played;
    const double end = audio_clock_seconds, block = AUDIO_BLOCK_SAMPLES / 48000.0;
    first_video_pts_seconds = 5.0;
    video_clock_seconds = 6.0 + end;
    video_stream_index = 0;
    usleep(20000);
    assert(audio_samples_played == media);
    audio_dry = 1;
    for (int i = 0; i < 1000 && audio_clock_seconds < end + 1.0 + block; ++i)
        usleep(1000);
    usleep(20000);
    assert(audio_clock_seconds >= end + 1.0 + block - 1e-6 &&
           audio_clock_seconds < end + 1.0 + 2 * block + 1e-6);
    audio_dry = 0;
    __atomic_store_n(&audio_thread_running, 0, __ATOMIC_RELEASE);
    pthread_join(audio_thread, NULL);
    assert(opens == 2 && closes == 1 && rejected == 4 && output_failures == 3);
    assert(media == audio_samples_decoded);
    printf("%s %d channels %lld media frames, retry exact, tail clean\n",
           decoder->name, evo_audio_channels, media);
    fclose(capture);
    av_packet_free(&pkt);
    av_frame_free(&frame);
    avcodec_free_context(&audio_ctx);
    avformat_close_input(&play_fmt);
    prospero_audio_resampler_destroy();
}
