/*
 * rec_probe.c - minimal screen recorder through the PS5 capture service.
 *
 * The EVO app module cannot load libSceAvcap2 (0x80020002 from every path,
 * also after the jailbreak daemon's lift; docs/hardware/refresh-rate-modes.md),
 * so capture runs in a payload. This one records RECORD_SECS of the HDMI
 * output (resolution = the output mode) with the hardware H.264 encoder and
 * AAC audio, and logs every return code to /data/evo_rec_probe.log:
 *
 *   firmware must be 13.60 (unnamed entries are called by offset)
 *   user service + launcher init (without them sceAvcap2Initialize hangs)
 *   sceAvcap2Initialize -> GetVideoOutMode
 *   arbitrator: register(profile) -> request RUNNING -> wait for a channel
 *   OpenVideo -> GetVideoHeader (SPS/PPS) -> Start -> OpenAudio -> Start
 *   read loop -> Stop/Close audio -> Stop/Close video
 *   arbitrator STOP + unregister -> Terminate
 *
 * Output in /data/evo/recordings/: probe.h264 (Annex B, an access unit
 * delimiter per frame, SPS/PPS every second), probe.aac (ADTS) and
 * probe_pts.txt (console timestamps of each packet, for muxing).
 *
 * The call sequence and the option layout were learned from BVRE-PS5
 * (GPL-3.0); this is EVO's own code. Library code is execute-only: the
 * offsets below are only called, never read. Send it with EVO closed.
 */
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <ps5/kernel.h>

int sceKernelLoadStartModule(const char *name, size_t argc, const void *argv,
                             unsigned int flags, void *opt, int *res);

#define FW_1360             0x13600007u
#define LOG_PATH            "/data/evo_rec_probe.log"
#define PID_PATH            "/data/evo_rec_probe.pid"
#define OUT_DIR             "/data/evo/recordings"
#define RECORD_SECS         10
#define WATCHDOG_SECS       45

/* 13.60 libSceResourceArbitrator.sprx: unnamed entries, offsets from the base. */
#define RA_OFF_REGISTER     0xdb0
#define RA_OFF_UNREGISTER   0xee0
#define RA_OFF_REQUEST      0x10b0
#define RA_OFF_CHECKSTATE   0x1160
#define RA_OFF_CHANNEL      0x1840
/* 13.60 libSceAvcap2.sprx: GetVideoHeader has no name a payload can look up. */
#define AVCAP_OFF_GETHEADER 0x1450

/* Capture resolution codes and the arbitrator profile for each. */
#define RES_1080P           4u
#define RES_1440P           5u
#define RES_2160P           6u
#define OUTMODE_2160P       0x08u
#define OUTMODE_1440P       0x20u

/* Read results. */
#define AVCAP_NO_DATA       0x81950002u
#define AVCAP_OVERRUN       0x81950004u

#define VIDEO_BUF           0x200000u   /* the largest packet a read hands over */
#define FRAME_BUDGET        0x100000u   /* encoder's per-frame byte budget */
#define AUDIO_BUF           0x10000u
#define HEADER_BYTES        0x1a8u

static FILE *g_log;

#define LOG(...) do { fprintf(g_log, __VA_ARGS__); fputc('\n', g_log); fflush(g_log); } while (0)

static void put32(uint8_t *p, unsigned off, uint32_t v) { memcpy(p + off, &v, 4); }
static void put64(uint8_t *p, unsigned off, uint64_t v) { memcpy(p + off, &v, 8); }
static uint64_t get64(const uint8_t *p, unsigned off) { uint64_t v; memcpy(&v, p + off, 8); return v; }

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

/* ---------- libraries ---------- */

static uint32_t load_sys(const char *name)
{
    static const char *const roots[] = {
        "/system/common/lib/", "/system/priv/lib/", "/system_ex/common_ex/lib/",
    };
    uint32_t h = 0;
    if (kernel_dynlib_handle(-1, name, &h) == 0 && h)
        return h;
    for (unsigned i = 0; i < sizeof roots / sizeof roots[0]; ++i) {
        char path[128];
        int res = 0;
        snprintf(path, sizeof path, "%s%s", roots[i], name);
        int rc = sceKernelLoadStartModule(path, 0, NULL, 0, NULL, &res);
        if (kernel_dynlib_handle(-1, name, &h) == 0 && h)
            return h;
        LOG("load %s -> %#x (res=%#x)", path, (unsigned)rc, (unsigned)res);
    }
    LOG("%s: no handle", name);
    return 0;
}

static void *sym(uint32_t h, const char *name)
{
    void *fn = (void *)kernel_dynlib_dlsym(-1, h, name);
    if (!fn)
        LOG("dlsym %s: missing", name);
    return fn;
}

/* ---------- housekeeping ---------- */

/* A probe from an earlier run still stuck in a capture call: killed only if
 * the pid in PID_PATH really has libSceAvcap2 loaded. */
static void kill_stale_probe(void)
{
    FILE *pf = fopen(PID_PATH, "r");
    int old = 0;
    if (pf) {
        if (fscanf(pf, "%d", &old) != 1)
            old = 0;
        fclose(pf);
    }
    uint32_t h = 0;
    if (old > 0 && old != getpid() && kernel_get_proc(old) &&
        kernel_dynlib_handle(old, "libSceAvcap2.sprx", &h) == 0 && h) {
        LOG("stale probe pid %d holds libSceAvcap2: kill rc=%d", old, kill(old, SIGKILL));
        usleep(500 * 1000);
    }
    pf = fopen(PID_PATH, "w");
    if (pf) {
        fprintf(pf, "%d\n", getpid());
        fclose(pf);
    }
}

static void *watchdog(void *arg)
{
    (void)arg;
    sleep(WATCHDOG_SECS);
    LOG("watchdog: still running after %d s, exiting", WATCHDOG_SECS);
    _exit(9);
    return NULL;
}

/* The capture library waits on these during Initialize. */
static void init_services(void)
{
    load_sys("libSceIpmi.sprx");
    uint32_t uh = load_sys("libSceUserService.sprx");
    uint32_t sh = load_sys("libSceSystemService.sprx");
    int (*user_init)(void *) = uh ? (int (*)(void *))sym(uh, "sceUserServiceInitialize") : NULL;
    int (*lnc_init)(void) = sh ? (int (*)(void))sym(sh, "sceLncUtilInitialize") : NULL;
    if (user_init)
        LOG("sceUserServiceInitialize rc=%#x", (unsigned)user_init(NULL));
    if (lnc_init)
        LOG("sceLncUtilInitialize rc=%#x", (unsigned)lnc_init());
}

/* ---------- capture options ---------- */

struct quality {
    uint32_t res;        /* RES_* */
    int profile;         /* arbitrator profile */
    uint32_t bitrate;    /* bits per second */
    uint32_t min_qp;     /* 0 = encoder default */
    uint32_t img_w, img_h, img_pitch;  /* overlay image buffer */
    uint64_t img_bytes;
};

/* "High" preset per HDMI output mode. */
static struct quality pick_quality(uint32_t out_mode)
{
    if (out_mode & OUTMODE_2160P)
        return (struct quality){ RES_2160P, 10, 50000000, 14, 768, 720, 768, 0xcc000 };
    if (out_mode & OUTMODE_1440P)
        return (struct quality){ RES_1440P, 11, 30000000, 0, 512, 464, 512, 0x58000 };
    return (struct quality){ RES_1080P, 14, 20000000, 0, 384, 320, 512, 0x3c000 };
}

/*
 * The video options block (0x2e8 bytes) is a run of small sub-records, each
 * opened by its size. Only the fields EVO sets are named; the rest stay as
 * the system's own client sends them.
 */
#define VOPT_BYTES 0x2e8u
static void video_options(uint8_t *p, const struct quality *q, uint32_t out_mode, uint32_t fps)
{
    memset(p, 0, VOPT_BYTES);
    put64(p, 0x000, VOPT_BYTES);
    /* stream: kind, resolution, encoder, codec (0 = H.264), profile */
    put64(p, 0x008, 0x28);
    put32(p, 0x014, 2);
    put32(p, 0x018, q->res);
    put32(p, 0x01c, 1);
    put32(p, 0x024, 0);
    put32(p, 0x028, (uint32_t)q->profile);
    /* buffering: the largest packet a read returns */
    put64(p, 0x030, 0x58);
    put64(p, 0x038, 0x18);
    p[0x040] = 1;
    put32(p, 0x044, 1);
    put32(p, 0x048, 1);
    put32(p, 0x04c, VIDEO_BUF);
    put64(p, 0x050, 0x10);
    p[0x058] = 1;
    put32(p, 0x05c, 9);
    put64(p, 0x060, 0x18);
    p[0x068] = 1;
    /* frame rate */
    put64(p, 0x088, 0x30);
    put32(p, 0x094, fps);
    /* rate control: bitrate, budget, initial buffer (one frame's bits), QP range */
    put64(p, 0x0b8, 0xe8);
    put64(p, 0x0c0, 0x20);
    put32(p, 0x0c8, q->bitrate);
    put32(p, 0x0cc, q->bitrate);
    put32(p, 0x0d0, (uint32_t)((uint64_t)q->bitrate * 1001 / ((uint64_t)fps * 1000)));
    if (q->min_qp)
        put32(p, 0x0d4, q->min_qp);
    put32(p, 0x0d8, 0x33);
    put64(p, 0x0e0, 0x20);
    put64(p, 0x100, 0x20);
    p[0x108] = 1;
    put32(p, 0x10c, FRAME_BUDGET);
    /* GOP: keyframe interval 25 at this fps */
    put64(p, 0x120, 0x18);
    p[0x128] = 1;
    put32(p, 0x12c, 25);
    put32(p, 0x130, fps);
    put64(p, 0x188, 0x10);
    p[0x190] = 1;
    put32(p, 0x194, 1);
    put64(p, 0x1a0, 0x50);
    put32(p, 0x1a8, 0);
    /* overlay image buffer, scaled with the resolution */
    put64(p, 0x1f0, 0xf8);
    put64(p, 0x1f8, 0x28);
    put32(p, 0x20c, q->img_w);
    put32(p, 0x210, q->img_h);
    put32(p, 0x214, q->img_pitch);
    put64(p, 0x218, q->img_bytes);
    /* colour coefficients: all "default" */
    put64(p, 0x220, 0x88);
    memset(p + 0x228, 0xff, 0x80);
    /* output mode as GetVideoOutMode reported it */
    put32(p, 0x2a8, out_mode);
    put32(p, 0x2ac, 2);
    put64(p, 0x2b0, 0x10);
    put32(p, 0x2b8, 1);
    p[0x2bc] = 1;
    put64(p, 0x2c0, 0x10);
    p[0x2c8] = 1;
    put32(p, 0x2cc, 110);
}

/* AAC-LC 48 kHz stereo */
#define AOPT_BYTES 56u
static void audio_options(uint8_t *p)
{
    memset(p, 0, AOPT_BYTES);
    put64(p, 0x00, AOPT_BYTES);
    put64(p, 0x08, 24);
    put32(p, 0x14, 2);
    put32(p, 0x18, 1);
    put32(p, 0x1c, 0xffffffffu);
    put32(p, 0x28, 128000);
}

/* SPS and PPS from the video header: each a 64-bit length (at 0x10, 0x98)
 * followed by up to 128 bytes (at 0x18, 0xa0). Annex B start codes added. */
static size_t parameter_sets(uint8_t *out, const uint8_t *hdr)
{
    static const unsigned len_at[2] = { 0x10, 0x98 }, body_at[2] = { 0x18, 0xa0 };
    size_t n = 0;
    for (int i = 0; i < 2; ++i) {
        uint64_t len = get64(hdr, len_at[i]);
        if (len == 0 || len > 128)
            return 0;
        static const uint8_t sc[4] = { 0, 0, 0, 1 };
        memcpy(out + n, sc, 4);
        memcpy(out + n + 4, hdr + body_at[i], len);
        n += 4 + len;
    }
    return n;
}

/* ADTS header for one AAC-LC frame, 48 kHz (index 3), 2 channels. */
static void adts_header(uint8_t *h, size_t payload)
{
    size_t len = payload + 7;
    h[0] = 0xff;
    h[1] = 0xf1;                                   /* MPEG-4, no CRC */
    h[2] = (uint8_t)((1 << 6) | (3 << 2) | 0);     /* LC, 48 kHz, ch bit 2 = 0 */
    h[3] = (uint8_t)((2 << 6) | ((len >> 11) & 3)); /* ch = 2 */
    h[4] = (uint8_t)(len >> 3);
    h[5] = (uint8_t)(((len & 7) << 5) | 0x1f);
    h[6] = 0xfc;
}

/* ---------- arbitrator ---------- */

struct arbitrator {
    int (*reg)(int, void (*)(int, int, void *), void *);
    int (*unreg)(int);
    int (*request)(int, const char *, void *, int);
    int (*check)(int, const char *);
    int (*channel)(int, int *, int *);
};

static void ra_callback(int id, int state, void *info)
{
    LOG("arbitrator callback id=%d state=%d info=%p", id, state, info);
}

static int ra_bind(struct arbitrator *ra)
{
    uint32_t rh = load_sys("libSceResourceArbitrator.sprx");
    uintptr_t base = rh ? (uintptr_t)kernel_dynlib_mapbase_addr(-1, rh) : 0;
    if (!base || (base & 0x3fff) != 0) {
        LOG("arbitrator base %#lx not trusted", (unsigned long)base);
        return -1;
    }
    ra->reg = (int (*)(int, void (*)(int, int, void *), void *))(base + RA_OFF_REGISTER);
    ra->unreg = (int (*)(int))(base + RA_OFF_UNREGISTER);
    ra->request = (int (*)(int, const char *, void *, int))(base + RA_OFF_REQUEST);
    ra->check = (int (*)(int, const char *))(base + RA_OFF_CHECKSTATE);
    ra->channel = (int (*)(int, int *, int *))(base + RA_OFF_CHANNEL);
    return 0;
}

/* Register and get a channel. Returns 0 on success; on failure everything
 * taken is given back. */
static int ra_acquire(const struct arbitrator *ra, int profile)
{
    int rc = ra->reg(profile, ra_callback, NULL);
    LOG("arbitrator register(%d) rc=%#x", profile, (unsigned)rc);
    if (rc < 0)
        return -1;
    rc = ra->request(profile, "RUNNING", NULL, getpid());
    LOG("arbitrator request RUNNING rc=%#x", (unsigned)rc);
    int ch = -1, mode = 0;
    for (int i = 0; rc >= 0 && i < 40 && ch < 0; ++i) {
        if (ra->channel(profile, &ch, &mode) < 0)
            break;
        if (ch < 0)
            usleep(50 * 1000);
    }
    LOG("arbitrator channel=%d mode=%d", ch, mode);
    if (ch >= 0)
        return 0;
    LOG("arbitrator STOP rc=%#x", (unsigned)ra->request(profile, "STOP", NULL, getpid()));
    LOG("arbitrator unregister rc=%#x", (unsigned)ra->unreg(profile));
    return -1;
}

static void ra_release(const struct arbitrator *ra, int profile)
{
    LOG("arbitrator STOP rc=%#x", (unsigned)ra->request(profile, "STOP", NULL, getpid()));
    LOG("arbitrator unregister rc=%#x", (unsigned)ra->unreg(profile));
}

/* ---------- capture ---------- */

struct avcap {
    int (*init)(void);
    int (*term)(void);
    int (*out_mode)(uint32_t *);
    int (*open_video)(int64_t *, void *, int);
    int (*open_audio)(int64_t *, void *, int);
    int (*start)(int64_t);
    int (*stop)(int64_t);
    int (*close)(int64_t);
    int (*read_video)(int64_t, void *, size_t, void *, int);
    int (*read_audio)(int64_t, void *, size_t, void *, int);
    int (*get_header)(int64_t, void *);
};

static int avcap_bind(struct avcap *a)
{
    uint32_t h = load_sys("libSceAvcap2.sprx");
    if (!h)
        return -1;
    uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(-1, h);
    a->init = (int (*)(void))sym(h, "sceAvcap2Initialize");
    a->term = (int (*)(void))sym(h, "sceAvcap2Terminate");
    a->out_mode = (int (*)(uint32_t *))sym(h, "sceAvcap2GetVideoOutMode");
    a->open_video = (int (*)(int64_t *, void *, int))sym(h, "sceAvcap2OpenVideo");
    a->open_audio = (int (*)(int64_t *, void *, int))sym(h, "sceAvcap2OpenAudio");
    a->start = (int (*)(int64_t))sym(h, "sceAvcap2Start");
    a->stop = (int (*)(int64_t))sym(h, "sceAvcap2Stop");
    a->close = (int (*)(int64_t))sym(h, "sceAvcap2Close");
    a->read_video = (int (*)(int64_t, void *, size_t, void *, int))sym(h, "sceAvcap2ReadVideo");
    a->read_audio = (int (*)(int64_t, void *, size_t, void *, int))sym(h, "sceAvcap2ReadAudio");
    a->get_header = base && (base & 0x3fff) == 0
        ? (int (*)(int64_t, void *))(base + AVCAP_OFF_GETHEADER) : NULL;
    LOG("libSceAvcap2 handle=%#x base=%#lx", h, (unsigned long)base);
    return a->init && a->term && a->out_mode && a->open_video && a->open_audio &&
           a->start && a->stop && a->close && a->read_video && a->read_audio &&
           a->get_header ? 0 : -1;
}

struct stats {
    int frames, packets, overruns, errors;
    size_t video_bytes, audio_bytes, max_frame;
    uint64_t max_read_us;
};

/* Reads until RECORD_SECS have passed. Returns 0 if any video came. */
static int record(const struct avcap *a, int64_t vh, int64_t ah, const uint8_t *ps, size_t ps_len,
                  FILE *fv, FILE *fa, FILE *ft, struct stats *st)
{
    static const uint8_t aud[6] = { 0, 0, 0, 1, 9, 0xf0 };  /* access unit delimiter */
    uint8_t *vbuf = malloc(VIDEO_BUF);
    uint8_t *abuf = malloc(AUDIO_BUF);
    if (!vbuf || !abuf) {
        free(vbuf);
        free(abuf);
        return -1;
    }
    uint64_t began = now_us(), last_video = began;
    uint32_t last_err = 0;
    while (now_us() - began < (uint64_t)RECORD_SECS * 1000000u) {
        int progress = 0;
        for (int k = 0; k < 8; ++k) {
            uint64_t meta[2] = { 16, 0 };
            int n = a->read_audio(ah, abuf, AUDIO_BUF, meta, 1);
            if (n > 0) {
                uint8_t h[7];
                adts_header(h, (size_t)n);
                fwrite(h, 1, 7, fa);
                fwrite(abuf, 1, (size_t)n, fa);
                fprintf(ft, "a %llu %d\n", (unsigned long long)meta[1], n);
                st->packets++;
                st->audio_bytes += (size_t)n;
                progress = 1;
                continue;
            }
            if ((uint32_t)n == AVCAP_OVERRUN)
                st->overruns++;
            else if (n < 0 && (uint32_t)n != AVCAP_NO_DATA && (uint32_t)n != last_err) {
                last_err = (uint32_t)n;
                LOG("audio read %#x", (unsigned)n);
                st->errors++;
            }
            break;
        }
        uint8_t meta[0x70];
        memset(meta, 0, sizeof meta);
        put64(meta, 0, sizeof meta);
        uint64_t t0 = now_us();
        int n = a->read_video(vh, vbuf, VIDEO_BUF, meta, 1);
        uint64_t took = now_us() - t0;
        if (took > st->max_read_us)
            st->max_read_us = took;
        if (n > 0 && (uint32_t)n <= VIDEO_BUF) {
            fwrite(aud, 1, sizeof aud, fv);
            if (st->frames % 60 == 0)
                fwrite(ps, 1, ps_len, fv);
            fwrite(vbuf, 1, (size_t)n, fv);
            fprintf(ft, "v %llu %llu %d\n", (unsigned long long)get64(meta, 8),
                    (unsigned long long)get64(meta, 16), n);
            if (st->frames < 3)
                LOG("video %d pts=%llu dts=%llu bytes=%d", st->frames,
                    (unsigned long long)get64(meta, 8), (unsigned long long)get64(meta, 16), n);
            st->frames++;
            st->video_bytes += (size_t)n;
            if ((size_t)n > st->max_frame)
                st->max_frame = (size_t)n;
            last_video = now_us();
            progress = 1;
        } else if ((uint32_t)n == AVCAP_OVERRUN) {
            st->overruns++;
        } else if (n < 0 && (uint32_t)n != AVCAP_NO_DATA && (uint32_t)n != last_err) {
            last_err = (uint32_t)n;
            LOG("video read %#x", (unsigned)n);
            st->errors++;
        }
        if (now_us() - last_video > 3000000u) {
            LOG("no video for 3 s, stopping");
            break;
        }
        if (!progress)
            usleep(500);
    }
    free(vbuf);
    free(abuf);
    return st->frames > 0 ? 0 : -1;
}

static int session(const struct avcap *a, uint32_t out_mode)
{
    struct quality q = pick_quality(out_mode);
    LOG("quality res=%u profile=%d bitrate=%u min_qp=%u", q.res, q.profile, q.bitrate, q.min_qp);
    struct arbitrator ra;
    if (ra_bind(&ra) != 0 || ra_acquire(&ra, q.profile) != 0)
        return -1;

    int result = -1;
    static uint8_t vopt[VOPT_BYTES];
    video_options(vopt, &q, out_mode, 60);
    int64_t vh = 0;
    int rc = a->open_video(&vh, vopt, 0);
    LOG("OpenVideo rc=%#x handle=%#llx", (unsigned)rc, (unsigned long long)vh);
    if (rc >= 0 && vh) {
        static uint8_t hdr[HEADER_BYTES];
        static uint8_t ps[2 * (4 + 128)];
        memset(hdr, 0, sizeof hdr);
        put64(hdr, 0, HEADER_BYTES);
        rc = a->get_header(vh, hdr);
        size_t ps_len = rc >= 0 ? parameter_sets(ps, hdr) : 0;
        LOG("GetVideoHeader rc=%#x parameter sets=%zu bytes", (unsigned)rc, ps_len);
        rc = ps_len ? a->start(vh) : -1;
        LOG("Start video rc=%#x", (unsigned)rc);
        if (rc >= 0) {
            static uint8_t aopt[AOPT_BYTES];
            audio_options(aopt);
            int64_t ah = 0;
            int arc = a->open_audio(&ah, aopt, 0);
            LOG("OpenAudio rc=%#x handle=%#llx", (unsigned)arc, (unsigned long long)ah);
            int astarted = 0;
            if (arc >= 0 && ah) {
                arc = a->start(ah);
                astarted = arc >= 0;
                LOG("Start audio rc=%#x", (unsigned)arc);
            }
            if (astarted) {
                mkdir("/data/evo", 0777);
                mkdir(OUT_DIR, 0777);
                FILE *fv = fopen(OUT_DIR "/probe.h264", "wb");
                FILE *fa = fopen(OUT_DIR "/probe.aac", "wb");
                FILE *ft = fopen(OUT_DIR "/probe_pts.txt", "w");
                if (fv && fa && ft) {
                    struct stats st = { 0 };
                    uint64_t t0 = now_us();
                    result = record(a, vh, ah, ps, ps_len, fv, fa, ft, &st);
                    LOG("recorded %llu ms: frames=%d (%.2f fps) audio_packets=%d video=%zu B "
                        "audio=%zu B max_frame=%zu B max_read=%llu us overruns=%d errors=%d",
                        (unsigned long long)((now_us() - t0) / 1000), st.frames,
                        st.frames * 1e6 / (double)(now_us() - t0), st.packets, st.video_bytes,
                        st.audio_bytes, st.max_frame, (unsigned long long)st.max_read_us,
                        st.overruns, st.errors);
                } else {
                    LOG("cannot open output files in " OUT_DIR);
                }
                if (fv) fclose(fv);
                if (fa) fclose(fa);
                if (ft) fclose(ft);
                LOG("Stop audio rc=%#x", (unsigned)a->stop(ah));
            }
            if (ah)
                LOG("Close audio rc=%#x", (unsigned)a->close(ah));
            LOG("Stop video rc=%#x", (unsigned)a->stop(vh));
        }
        LOG("Close video rc=%#x", (unsigned)a->close(vh));
    }
    ra_release(&ra, q.profile);
    return result;
}

int main(void)
{
    g_log = fopen(LOG_PATH, "w");
    if (!g_log)
        return 1;
    uint32_t fw = kernel_get_fw_version();
    LOG("fw=%08x pid=%d", fw, getpid());
    if (fw != FW_1360) {
        LOG("not 13.60, stopping");
        fclose(g_log);
        return 2;
    }
    kill_stale_probe();
    pthread_t wd;
    pthread_create(&wd, NULL, watchdog, NULL);
    init_services();

    struct avcap a;
    memset(&a, 0, sizeof a);
    if (avcap_bind(&a) != 0) {
        LOG("capture library incomplete, stopping");
        fclose(g_log);
        return 3;
    }
    int rc = a.init();
    LOG("sceAvcap2Initialize rc=%#x", (unsigned)rc);
    int result = -1;
    if (rc >= 0) {
        uint32_t mode = 0;
        rc = a.out_mode(&mode);
        LOG("GetVideoOutMode rc=%#x mode=%#x", (unsigned)rc, mode);
        if (rc >= 0)
            result = session(&a, mode);
        LOG("sceAvcap2Terminate rc=%#x", (unsigned)a.term());
    }
    LOG(result == 0 ? "done: recorded" : "done: FAILED");
    fclose(g_log);
    return result == 0 ? 0 : 4;
}
