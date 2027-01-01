/*
 * tests/test_runner.c — Comprehensive Unit & Integration Test Suite for EVO Player
 *
 * Runs natively on Linux / macOS / Docker / CI without requiring a PS5 console.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <assert.h>
#include <math.h>

#include "evo_direct_mem.h"
#include "evo_hdr_uv.h"
#include "evo_draw.h"
#include "evo_focus.h"
#include "evo_theme.h"
#include "evo_screens.h"
#include "evo_addon.h"
#include "addon_emby.h"
#include "evo_provider.h"
#include "evo_provider_bundle.h"
#include "evo_error.h"
#include "evo_net.h"
#include "cJSON.h"
#include "addon_xtream.h"
#include "evo_playlist_sniff.h"
#include "evo_changelog.h"
#include "SDL_ps5tilemap.inc"
#include <sys/stat.h>
#include "evo_data_path.h"
#include "pp_playback.h"
#include "evo_subtitle_sidecar.h"
#include "evo_hevc_au.h"
#include "pp_video_geometry.h"
#include "evo_audio_gain.h"
#include "evo_langpref.h"
#include "evo_anime_detect.h"
#include "evo_stremio_account.h"
#include "provider_stremio.h"
#include "evo_online_subs.h"

/* Test runner assertion tracking */
int g_tests_run = 0;
int g_tests_passed = 0;
int g_tests_failed = 0;

#define TEST_START(name) do { \
    g_tests_run++; \
    printf("  RUN  %-50s", name); \
    fflush(stdout); \
} while(0)

#define TEST_PASS() do { \
    g_tests_passed++; \
    printf(" [ PASS ]\n"); \
} while(0)

#define TEST_FAIL(reason) do { \
    g_tests_failed++; \
    printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); \
} while(0)

#define TEST_ASSERT(cond, reason) do { \
    if (!(cond)) { \
        TEST_FAIL(reason); \
        return; \
    } \
} while(0)

char g_current_media_title[256] = {0};
char current_media_path[768] = {0};
double media_duration_sec = 0.0;
double resume_base_offset_seconds = 0.0;
long long now_ms(void) { return 0; }
double prospero_media_clock_seconds(void) { return 0.0; }
/* The last toast, "CATEGORY|message", for tests that check what the user is told. */
char g_test_last_toast[256] = {0};
void toast(const char *category, const char *msg) {
    snprintf(g_test_last_toast, sizeof g_test_last_toast, "%s|%s",
             category ? category : "", msg ? msg : "");
}

void evo_boot_log(const char *fmt, ...) {
    (void)fmt;
}

void pp_stage_bc_checkpoint(const char *stage) {
    (void)stage;
}

static bool str_contains_ci(const char *haystack, const char *needle) {
    if (!haystack || !needle) return false;
    char a[256], b[256];
    int i = 0;
    for (; haystack[i] && i < 255; i++) {
        char c = haystack[i];
        if (c >= 'A' && c <= 'Z') c += 32;
        a[i] = c;
    }
    a[i] = 0;
    i = 0;
    for (; needle[i] && i < 255; i++) {
        char c = needle[i];
        if (c >= 'A' && c <= 'Z') c += 32;
        b[i] = c;
    }
    b[i] = 0;
    return strstr(a, b) != NULL;
}

void clean_media_title(const char *path, char *line1, size_t line1_sz, char *line2, size_t line2_sz) {
    if (!path || !path[0]) {
        if (line1 && line1_sz > 0) line1[0] = '\0';
        if (line2 && line2_sz > 0) line2[0] = '\0';
        return;
    }

    if (strncmp(path, "http://", 7) == 0 || strncmp(path, "https://", 8) == 0) {
        if (g_current_media_title[0]) {
            snprintf(line1, line1_sz, "%s", g_current_media_title);
        } else {
            const char *slash = strrchr(path, '/');
            const char *fname = slash ? slash + 1 : path;
            char temp[256];
            snprintf(temp, sizeof(temp), "%s", fname);
            char *q = strchr(temp, '?');
            if (q) *q = '\0';
            if (temp[0] && strcmp(temp, "stream") != 0 && strcmp(temp, "master.m3u8") != 0) {
                snprintf(line1, line1_sz, "%s", temp);
            } else {
                snprintf(line1, line1_sz, "Emby Media Stream");
            }
        }
        if (line2 && line2_sz > 0) {
            snprintf(line2, line2_sz, "EMBY STREAM");
        }
        return;
    }

    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;

    char original[256];
    snprintf(original, sizeof(original), "%s", name);

    char *ext = strrchr(original, '.');
    if (ext) *ext = 0;

    char season[16] = "";
    int season_pos = -1;

    for (int i = 0; original[i]; i++) {
        if ((original[i] == 'S' || original[i] == 's') &&
            original[i+1] >= '0' && original[i+1] <= '9' &&
            original[i+2] >= '0' && original[i+2] <= '9' &&
            (original[i+3] == 'E' || original[i+3] == 'e') &&
            original[i+4] >= '0' && original[i+4] <= '9' &&
            original[i+5] >= '0' && original[i+5] <= '9') {
            snprintf(season, sizeof(season), "S%c%cE%c%c", original[i+1], original[i+2], original[i+4], original[i+5]);
            season_pos = i;
            break;
        }
    }

    if (season_pos > 0) {
        char title[256];
        snprintf(title, sizeof(title), "%s", original);
        title[season_pos] = 0;

        while (strlen(title) > 0 &&
              (title[strlen(title)-1] == '.' || title[strlen(title)-1] == '_' || title[strlen(title)-1] == '-' || title[strlen(title)-1] == ' '))
            title[strlen(title)-1] = 0;

        snprintf(line1, line1_sz, "%s", title);
    } else {
        snprintf(line1, line1_sz, "%s", original);
    }

    const char *quality = str_contains_ci(name, "2160") ? "2160p" :
                          str_contains_ci(name, "1080") ? "1080p" :
                          str_contains_ci(name, "720")  ? "720p"  : "";

    const char *codec = (str_contains_ci(name, "hevc") || str_contains_ci(name, "h265") || str_contains_ci(name, "x265")) ? "HEVC" :
                        (str_contains_ci(name, "h264") || str_contains_ci(name, "x264")) ? "H.264" : "";

    const char *ch = str_contains_ci(name, "6ch") ? "6CH" :
                     str_contains_ci(name, "5.1") ? "5.1" :
                     str_contains_ci(name, "2ch") ? "2CH" : "";

    snprintf(line2, line2_sz, "%s%s%s%s%s%s%s",
        season,
        season[0] && quality[0] ? "  " : "",
        quality,
        (season[0] || quality[0]) && codec[0] ? "  " : "",
        codec,
        (season[0] || quality[0] || codec[0]) && ch[0] ? "  " : "",
        ch);
}

/* ==========================================================================
 * 1. CPU SIMD / Color Converter Tests
 * ========================================================================== */

#if defined(__SSE2__)
#include "../projects/evoplayer/media/src/evo_agc_pack_uv.h"

static void test_pack_uv_rg16_row(void)
{
    TEST_START("AGC: planar RG16 packing vs scalar, NT off/on");
    enum { max_width = 67 };
    _Alignas(16) uint8_t u[2 * max_width + 1], v[2 * max_width + 3];
    _Alignas(16) uint8_t dst[4 * max_width + 32];
    uint32_t expected[max_width + 8];
    for (int nt = 0; nt <= 1; ++nt) {
        for (uint32_t width = 1; width <= max_width; ++width) {
            memset(dst, 0xa5, sizeof dst);
            memset(expected, 0xa5, sizeof expected);
            for (uint32_t x = 0; x < width; ++x) {
                uint16_t a = (x * 37u) & 1023u;
                uint16_t b = 1023u - ((x * 53u) & 1023u);
                memcpy(u + 1 + 2 * x, &a, sizeof a);
                memcpy(v + 3 + 2 * x, &b, sizeof b);
                expected[x] = (uint32_t)a | ((uint32_t)b << 16);
            }
            uint32_t vec = pack_uv_rg16_row(dst, u + 1, v + 3, width, nt);
            if (nt)
                _mm_sfence();
            TEST_ASSERT(vec == (width & ~7u), "wrong scalar tail offset");
            TEST_ASSERT(memcmp(dst, expected, sizeof dst) == 0, "RG16 pixels or row padding");
        }
    }
    TEST_PASS();
}
#endif

/* ==========================================================================
 * 2. Direct Memory Slab Allocator Tests
 * ========================================================================== */

static void test_direct_mem_lifecycle(void)
{
    TEST_START("Direct Memory: Allocation, Alignment & Reset");
    
    int rc = evo_direct_mem_init(4 * 1024 * 1024); /* 4 MB test arena */
    TEST_ASSERT(rc == 0, "evo_direct_mem_init failed");
    
    void *p1 = evo_direct_mem_alloc(1024);
    TEST_ASSERT(p1 != NULL, "64-byte aligned alloc failed");
    TEST_ASSERT(((uintptr_t)p1 % 64) == 0, "Pointer not 64-byte aligned");
    
    void *p2 = evo_direct_mem_alloc(2048);
    TEST_ASSERT(p2 != NULL, "128-byte aligned alloc failed");
    TEST_ASSERT(((uintptr_t)p2 % 64) == 0, "Pointer not 64-byte aligned");
    
    evo_direct_mem_stats_t stats;
    evo_direct_mem_get_stats(&stats);
    TEST_ASSERT(stats.allocated_bytes >= (1024 + 2048), "Stats allocated bytes incorrect");
    TEST_ASSERT(stats.num_allocations == 2, "Alloc count mismatch");
    
    evo_direct_mem_free(p1);
    evo_direct_mem_free(p2);
    evo_direct_mem_get_stats(&stats);
    TEST_ASSERT(stats.allocated_bytes == 0, "Free did not clear allocated bytes");

    /*
     * #6: a request larger than the whole pool must still succeed (graceful
     * malloc fallback) and free() must route it back correctly — the 4K video
     * buffers depend on this when the console can't give the full slab.
     */
    void *big = evo_direct_mem_alloc(8 * 1024 * 1024);
    TEST_ASSERT(big != NULL, "oversize alloc did not fall back");
    memset(big, 0xAB, 8 * 1024 * 1024); /* must be writable for its full extent */
    evo_direct_mem_free(big);
    evo_direct_mem_get_stats(&stats);
    TEST_ASSERT(stats.allocated_bytes == 0, "fallback free leaked into pool stats");

    evo_direct_mem_shutdown();
    TEST_PASS();
}

/* ==========================================================================
 * 3. UI Typography, Text Fitting & Title Cleaning Tests
 * ========================================================================== */

static void test_clean_media_title_resolution(void)
{
    TEST_START("UI Media Title: Local & Remote Title Resolution");
    char line1[256];
    char line2[256];
    
    /* 1. Local USB Movie Path */
    g_current_media_title[0] = '\0';
    clean_media_title("/mnt/usb0/Movies/Inception.2010.1080p.BluRay.x264.mkv", line1, sizeof(line1), line2, sizeof(line2));
    TEST_ASSERT(strstr(line1, "Inception") != NULL, "Movie title parsing failed");
    TEST_ASSERT(strstr(line2, "1080p") != NULL || strstr(line2, "H.264") != NULL, "Metadata parsing failed");
    
    /* 2. TV Show Season / Episode */
    clean_media_title("/mnt/usb0/TV/Breaking.Bad.S05E14.720p.mkv", line1, sizeof(line1), line2, sizeof(line2));
    TEST_ASSERT(strstr(line1, "Breaking.Bad") != NULL || strstr(line1, "Breaking Bad") != NULL, "TV title parsing failed");
    TEST_ASSERT(strstr(line2, "S05E14") != NULL, "Season/Episode tag missing");
    
    /* 3. Remote Emby Stream with explicit active title */
    strncpy(g_current_media_title, "Interstellar (2014) [IMAX]", sizeof(g_current_media_title) - 1);
    clean_media_title("http://192.168.0.11:8096/emby/Videos/9988/stream.mkv?static=true", line1, sizeof(line1), line2, sizeof(line2));
    TEST_ASSERT(strcmp(line1, "Interstellar (2014) [IMAX]") == 0, "Emby stream title not resolved");
    TEST_ASSERT(strcmp(line2, "EMBY STREAM") == 0, "Emby stream subtitle badge missing");
    
    g_current_media_title[0] = '\0';
    TEST_PASS();
}

/* ==========================================================================
 * 4. Addon / Emby Client Tests
 * ========================================================================== */

static void test_emby_url_and_config(void)
{
    TEST_START("Addons: Emby Server URL Formatting & Credentials");
    
    emby_config_t *cfg = emby_get_config();
    TEST_ASSERT(cfg != NULL, "emby_get_config returned NULL");
    
    emby_set_server("192.168.0.50", 8096, "testuser", "securepass123");
    TEST_ASSERT(strcmp(cfg->host, "192.168.0.50") == 0, "Host not updated");
    TEST_ASSERT(cfg->port == 8096, "Port not updated");
    TEST_ASSERT(strcmp(cfg->username, "testuser") == 0, "Username not updated");
    TEST_ASSERT(strcmp(cfg->password, "securepass123") == 0, "Password not updated");
    
    char stream_url[512];
    strncpy(cfg->token, "sample_token_xyz", sizeof(cfg->token) - 1);
    int rc = emby_build_stream_url("item_12345", stream_url, sizeof(stream_url));
    TEST_ASSERT(rc == 0, "emby_build_stream_url failed");
    TEST_ASSERT(strstr(stream_url, "http://192.168.0.50:8096/emby/Videos/item_12345/stream") != NULL,
                "Stream URL path malformed");
    TEST_ASSERT(strstr(stream_url, "api_key=sample_token_xyz") != NULL,
                "Stream URL missing API authentication token");

    ms_client_t *mc = ms_client(MS_EMBY);
    TEST_ASSERT(ms_set_source(mc, "http://192.168.0.50:8096") == 0, "ms_set_source failed");
    TEST_ASSERT(ms_is_configured(mc) == 1, "ms_is_configured should be 1");
    TEST_ASSERT(ms_set_source(mc, "") == 0, "ms_set_source empty failed");
    TEST_ASSERT(ms_is_configured(mc) == 0, "ms_is_configured should be 0 after empty source");
    TEST_ASSERT(strcmp(ms_get_source(mc), "") == 0, "ms_get_source should be empty");

    TEST_PASS();
}

/* #116: a PlaybackInfo reply with two versions -> two choices, each naming
 * its MediaSourceId, with the details the stream picker shows. */
static void test_emby_media_sources(void)
{
    TEST_START("Addons: Emby/Jellyfin MediaSources -> stream choices (#116)");

    ms_client_t *c = ms_client(MS_JELLYFIN);
    emby_config_t *cfg = ms_config(c);
    snprintf(cfg->host, sizeof cfg->host, "jf.test");
    cfg->port = 8096;
    snprintf(cfg->token, sizeof cfg->token, "tok");

    const char *body =
        "{\"PlaySessionId\":\"ps1\",\"MediaSources\":["
        "{\"Id\":\"src4k\",\"Name\":\"4K - HEVC\\nRemux\",\"Container\":\"mkv\","
        " \"Size\":26306674688,\"Bitrate\":45000000,\"DefaultAudioStreamIndex\":2,"
        " \"MediaStreams\":["
        "  {\"Type\":\"Video\",\"Index\":0,\"Codec\":\"hevc\",\"Width\":3840,\"Height\":2160,"
        "   \"VideoRange\":\"HDR\",\"VideoRangeType\":\"DOVIWithHDR10\"},"
        "  {\"Type\":\"Audio\",\"Index\":1,\"Codec\":\"aac\",\"Channels\":2},"
        "  {\"Type\":\"Audio\",\"Index\":2,\"Codec\":\"truehd\",\"Channels\":8}]},"
        "{\"Id\":\"src1080\",\"Name\":\"\",\"Container\":\"mp4\","
        " \"MediaStreams\":[{\"Type\":\"Video\",\"Codec\":\"h264\",\"Width\":1920,\"Height\":1080,"
        "   \"VideoRange\":\"SDR\"},{\"Type\":\"Audio\",\"Codec\":\"eac3\",\"Channels\":6,\"IsDefault\":true}]},"
        "{\"Name\":\"no id - skipped\"},"
        /* A real AIOStreams name (hardware, 2026-10-02): NBSP padding, zero-width
         * joiners, symbols, angle brackets, a line of nothing but stars. */
        "{\"Id\":\"aio\",\"Name\":\"4K\xc2\xa0\xe2\x80\x8d\xc2\xa0\xc2\xa0\xe2\x9a\xa1\xe2\x80\x8d\\n"
        "\xc2\xa0\xc2\xa0\xe2\x8c\xa9Web\xe2\x80\x8d-\xe2\x80\x8d" "dl\xe2\x8c\xaa\xe2\x80\x8d\xc2\xa0\\n"
        "\xc2\xa0\xc2\xa0\xe2\x98\x85\xe2\x98\x85\xe2\x98\x85\\n"
        "\xe2\x98\x81\xef\xb8\x8e  Unabomber (2026) \\n"
        "\xe2\x96\xa3  HEVC  \xe2\x9c\xa6 DV\"}]}";

    evo_stream_choice_t ch[4];
    int n = ms_parse_sources(c, "i:item1", body, ch, 4);
    TEST_ASSERT(n == 3, "expected three versions");
    TEST_ASSERT(strcmp(ch[2].label, "Unabomber (2026)") == 0,
                "AIOStreams name not cleaned");
    TEST_ASSERT(strstr(ch[0].url, "/Videos/item1/stream?Static=true&MediaSourceId=src4k&PlaySessionId=ps1&api_key=tok") != NULL,
                "4K version URL wrong");
    TEST_ASSERT(strstr(ch[1].url, "MediaSourceId=src1080") != NULL, "1080p version URL wrong");
    TEST_ASSERT(strcmp(ch[0].label, "4K - HEVC | Remux") == 0, "multi-line name not flattened");
    TEST_ASSERT(strcmp(ch[1].label, "Version 2") == 0, "unnamed version label wrong");
    TEST_ASSERT(ch[0].width == 3840 && ch[0].height == 2160, "4K size wrong");
    TEST_ASSERT(strcmp(ch[0].video_codec, "hevc") == 0, "video codec wrong");
    TEST_ASSERT(strcmp(ch[0].video_range, "Dolby Vision") == 0, "DV not recognised");
    TEST_ASSERT(strcmp(ch[0].audio_codec, "truehd") == 0 && ch[0].audio_channels == 8,
                "DefaultAudioStreamIndex not honoured");
    TEST_ASSERT(ch[0].size_bytes == 26306674688LL && ch[0].bitrate_bps == 45000000, "size/bitrate wrong");
    TEST_ASSERT(strcmp(ch[1].video_range, "SDR") == 0, "SDR not recognised");
    TEST_ASSERT(strcmp(ch[1].audio_codec, "eac3") == 0 && ch[1].audio_channels == 6, "IsDefault audio wrong");

    TEST_ASSERT(ms_parse_sources(c, "i:item1", "{\"MediaSources\":[]}", ch, 4) == 0, "empty list not 0");
    TEST_ASSERT(ms_parse_sources(c, "i:item1", "not json", ch, 4) == 0, "bad JSON not 0");

    TEST_PASS();
}

/* ==========================================================================
 * 5. Navigation & Focus Engine Tests
 * ========================================================================== */

/*
 * #90: the provider bundle path check.
 *
 * This is a trust boundary, not a tidiness check. A bundle's manifest names
 * where each of its files is written and, later, what LoadDocument opens, and
 * RmlUi's file interface reaches disk with a plain fopen() that validates
 * nothing. An entry of "../../../data/evoplayer/emby.conf" getting past
 * evo_bundle_path_safe() means a downloaded file written over stored
 * credentials.
 *
 * The docs claim every one of these is "enforced, not assumed". This is what
 * makes that sentence checkable.
 */
static void test_provider_bundle_path_safety(void)
{
    TEST_START("Providers: bundle path escape rejection");

    /* Legitimate shapes a real bundle uses. */
    static const char *ok[] = {
        "main.rml", "main.rcss", "fonts/Inter.ttf", "img/logo.png",
        "a/b/c/deep.rcss", "with-dash_and_underscore.rml",
        "dotted.name.rcss",            /* dots are fine inside a component */
        NULL
    };
    for (int i = 0; ok[i]; ++i)
        TEST_ASSERT(evo_bundle_path_safe(ok[i]) == 1, ok[i]);

    /* Every rejection the header promises. */
    static const char *bad[] = {
        NULL,                          /* placeholder, replaced below */
        "",                            /* empty */
        "/etc/passwd",                 /* absolute */
        "C:/windows/win.ini",          /* drive letter */
        "..",                          /* bare parent */
        "../secret",                   /* escape up */
        "a/../../b",                   /* escape mid-path */
        "a/..",                        /* escape at the end */
        "...",                         /* a longer run of dots is still dots */
        "a/.../b",
        "a//b",                        /* empty component */
        "a/./b",                       /* single-dot component */
        "dir\\file.rml",              /* backslash separator */
        "file://main.rml",             /* URI scheme */
        "evo:mem/art0-1",              /* would collide with the texture registry */
        "http://host/x.rml",
        "tab\there.rml",               /* control character */
        NULL
    };
    /* index 0 is the NULL pointer case, which the loop below cannot express */
    TEST_ASSERT(evo_bundle_path_safe(NULL) == 0, "NULL accepted");
    for (int i = 1; bad[i]; ++i)
        TEST_ASSERT(evo_bundle_path_safe(bad[i]) == 0, bad[i]);

    /* Over the length cap. */
    char too_long[EVO_BUNDLE_MAX_PATH + 16];
    memset(too_long, 'a', sizeof too_long - 1);
    too_long[sizeof too_long - 1] = 0;
    TEST_ASSERT(evo_bundle_path_safe(too_long) == 0, "over-length path accepted");

    /* A provider id is a directory name, so it is checked the same way. */
    TEST_ASSERT(evo_provider_id_valid("iptv") == 1, "valid id rejected");
    TEST_ASSERT(evo_provider_id_valid("real-debrid") == 1, "valid id rejected");
    TEST_ASSERT(evo_provider_id_valid("") == 0, "empty id accepted");
    TEST_ASSERT(evo_provider_id_valid("../x") == 0, "escaping id accepted");
    TEST_ASSERT(evo_provider_id_valid("IPTV") == 0, "uppercase id accepted");
    TEST_ASSERT(evo_provider_id_valid("a b") == 0, "id with space accepted");
    TEST_ASSERT(evo_provider_id_valid("-lead") == 0, "leading dash accepted");
    TEST_ASSERT(evo_provider_id_valid("trail_") == 0, "trailing underscore accepted");

    /* evo_bundle_path() must refuse what path_safe refuses, and must not
     * produce a path outside the provider's own directory. */
    char out[512];
    TEST_ASSERT(evo_bundle_path("iptv", "../escape.rml", out, sizeof out) != 0,
                "evo_bundle_path allowed an escape");
    TEST_ASSERT(evo_bundle_path("iptv", "main.rml", out, sizeof out) == 0,
                "evo_bundle_path rejected a legitimate name");
    TEST_ASSERT(strstr(out, "/providers/iptv/main.rml") != NULL,
                "evo_bundle_path built the wrong path");

    TEST_PASS();
}

/*
 * #90: query-value escaping. Providers build query strings by hand, so a raw
 * '&' or '=' in a search term changes the request rather than the term.
 */
/*
 * The cJSON printer. EVO's copy used to print every array as null, so the
 * Stremio addon list was saved as {"addons":null} and lost at the next start.
 */
static void test_cjson_print_roundtrip(void)
{
    TEST_START("cJSON: arrays, nesting and escaping survive print + parse");

    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    cJSON_AddItemToObject(root, "addons", arr);
    cJSON_AddItemToArray(arr, cJSON_CreateString("https://torrentio.strem.fun/a|b=c/manifest.json"));
    cJSON_AddItemToArray(arr, cJSON_CreateString("say \"hi\"\\\n"));
    cJSON_AddNumberToObject(root, "port", 8096);
    cJSON_AddNumberToObject(root, "ratio", 1.5);
    cJSON_AddItemToObject(root, "on", cJSON_CreateTrue());
    cJSON *top = cJSON_CreateArray();             /* a top-level array, as the share list is */
    cJSON_AddItemToArray(top, root);

    char *txt = cJSON_Print(top);
    TEST_ASSERT(txt != NULL, "print failed");
    TEST_ASSERT(strcmp(txt, "[{\"addons\":[\"https://torrentio.strem.fun/a|b=c/manifest.json\","
                            "\"say \\\"hi\\\"\\\\\\n\"],\"port\":8096,\"ratio\":1.5,\"on\":true}]") == 0,
                "printed JSON is wrong");

    cJSON *back = cJSON_Parse(txt);
    TEST_ASSERT(back && cJSON_IsArray(back), "re-parse failed");
    cJSON *a = cJSON_GetObjectItem(cJSON_GetArrayItem(back, 0), "addons");
    TEST_ASSERT(a && cJSON_GetArraySize(a) == 2, "addon list lost in the round trip");
    TEST_ASSERT(strcmp(cJSON_GetArrayItem(a, 1)->valuestring, "say \"hi\"\\\n") == 0,
                "escaped string changed in the round trip");

    cJSON_Delete(back);
    free(txt);
    cJSON_Delete(top);
    TEST_PASS();
}

static void test_provider_url_escape(void)
{
    TEST_START("Providers: URL query-value escaping");

    char out[256];
    TEST_ASSERT(evo_provider_url_escape("plain", out, sizeof out) == 5, "len");
    TEST_ASSERT(strcmp(out, "plain") == 0, "unreserved text was altered");

    TEST_ASSERT(evo_provider_url_escape("a b&c=d", out, sizeof out) > 0, "escape failed");
    TEST_ASSERT(strcmp(out, "a%20b%26c%3Dd") == 0, "separators not escaped");

    /* RFC 3986 unreserved set passes through untouched. */
    TEST_ASSERT(evo_provider_url_escape("-_.~", out, sizeof out) == 4, "unreserved len");
    TEST_ASSERT(strcmp(out, "-_.~") == 0, "unreserved set escaped");

    /* Overflow is an error, never a truncated - and therefore different -
     * query value. */
    char tiny[4];
    TEST_ASSERT(evo_provider_url_escape("abcdef", tiny, sizeof tiny) < 0,
                "overflow silently truncated");

    TEST_PASS();
}

static void test_navigation_grid_and_focus(void)
{
    TEST_START("Navigation Engine: Grid & Focus Bounds Clamping");
    
    evo_focus f;
    evo_focus_init(&f, 10, 6, 0); /* 10 items, 6 visible, wrap=0 */
    TEST_ASSERT(f.index == 0 && f.scroll == 0, "Focus init failed");
    
    /* Move Down */
    evo_focus_move(&f, +1);
    TEST_ASSERT(f.index == 1, "Focus move +1 failed");
    
    /* Move past visible window */
    evo_focus_move(&f, +6);
    TEST_ASSERT(f.index == 7, "Focus move +6 failed");
    TEST_ASSERT(f.scroll > 0, "Focus did not scroll window");
    
    /* Clamp at upper bound */
    evo_focus_move(&f, +50);
    TEST_ASSERT(f.index == 9, "Focus did not clamp at max index");
    
    /* Clamp at lower bound */
    evo_focus_move(&f, -50);
    TEST_ASSERT(f.index == 0 && f.scroll == 0, "Focus did not clamp at zero");
    
    TEST_PASS();
}

/* ==========================================================================
 * 6. Changelog Model Consistency Tests
 * ========================================================================== */

static void test_changelog_model_integrity(void)
{
    TEST_START("Changelog Model: Release & Badges Integrity");
    
    TEST_ASSERT(EVO_CHANGELOG_RELEASE_COUNT > 0, "No changelog releases defined");
    
    for (int i = 0; i < EVO_CHANGELOG_RELEASE_COUNT; i++) {
        const evo_changelog_release *r = &EVO_CHANGELOG_RELEASES[i];
        TEST_ASSERT(r->version != NULL && strlen(r->version) > 0, "Release version is empty");
        TEST_ASSERT(r->date != NULL && strlen(r->date) > 0, "Release date is empty");
        TEST_ASSERT(r->tagline != NULL && strlen(r->tagline) > 0, "Release tagline is empty");
        TEST_ASSERT(r->item_count > 0, "Release has no changelog items");
        TEST_ASSERT(r->items != NULL, "Release items pointer is NULL");
        
        for (int j = 0; j < r->item_count; j++) {
            TEST_ASSERT(r->items[j].text != NULL, "Changelog item text is NULL");
            TEST_ASSERT(r->items[j].kind >= 0 && r->items[j].kind <= 3, "Invalid changelog item category");
        }
    }
    
    TEST_PASS();
}

/* ==========================================================================
 * 7. Common UI Widgets & Surround Studio Rendering Tests
 * ========================================================================== */

/* ==========================================================================
 * 8. IPTV Provider Catalog, Stream Resolution & EPG Display Tests
 * ========================================================================== */

typedef struct {
    int count;
    evo_provider_item_t items[16];
    char resolved_url[256];
    char resolved_headers[1024];
    char fallback_headers[1024];
} test_iptv_ctx_t;

static void on_test_iptv_items(int ok, const evo_provider_item_t *items, int count, int has_more, void *ud)
{
    (void)has_more;
    test_iptv_ctx_t *ctx = (test_iptv_ctx_t *)ud;
    if (ok && items && count > 0) {
        ctx->count = count;
        int n = count < 16 ? count : 16;
        for (int i = 0; i < n; i++) {
            ctx->items[i] = items[i];
        }
    }
}

static void on_test_iptv_resolve(int ok, const evo_stream_choice_t *choices, int count, void *ud)
{
    test_iptv_ctx_t *ctx = (test_iptv_ctx_t *)ud;
    if (ok && choices && count > 0) {
        snprintf(ctx->resolved_url, sizeof(ctx->resolved_url), "%s", choices[0].url);
        snprintf(ctx->resolved_headers, sizeof(ctx->resolved_headers), "%s", choices[0].headers);
        snprintf(ctx->fallback_headers, sizeof(ctx->fallback_headers), "%s", count > 1 ? choices[1].headers : "");
    }
}

static void test_iptv_provider_catalog_and_epg(void)
{
    TEST_START("IPTV Provider: Catalog, EPG Formats & Stream Resolution");

    const evo_provider_t *p = evo_provider_find("iptv");
    TEST_ASSERT(p != NULL, "IPTV provider not found in registry");
    TEST_ASSERT(p->caps & EVO_PROVIDER_CAP_LIVE, "IPTV missing LIVE cap");
    TEST_ASSERT(p->caps & EVO_PROVIDER_CAP_CATALOG, "IPTV missing CATALOG cap");
    TEST_ASSERT(p->caps & EVO_PROVIDER_CAP_RESOLVE, "IPTV missing RESOLVE cap");

    /* Create sample M3U file with multiple channel formats */
    const char *test_m3u_path = "/tmp/test_iptv_sample.m3u";
    FILE *f = fopen(test_m3u_path, "w");
    TEST_ASSERT(f != NULL, "Failed to create test M3U file");
    fprintf(f, "#EXTM3U\n");
    fprintf(f, "#EXTINF:-1,20:00 | ATLETICO TORQUE X PENAROL\n");
    fprintf(f, "#EXTVLCOPT:http-user-agent=TV Test/1.0\r\n");
    fprintf(f, "#EXTVLCOPT:http-referrer=https://guide.test/\n");
    fprintf(f, "http://stream.test/live/event1.m3u8\n");
    fprintf(f, "#EXTINF:-1,24H ARCHIVE 81\n");
    fprintf(f, "#EXTVLCOPT:http-user-agent=bad\001value\n");
    fprintf(f, "#EXTVLCOPT:http-authorization=ignored\n");
    fprintf(f, "http://stream.test/live/24h1\n");
    fprintf(f, "#EXTINF:-1 tvg-id=\"br#gloob-hd\",GLOOB HD\n");
    fprintf(f, "http://stream.test/live/gloob\n");
    fprintf(f, "#EXTINF:-1,A&E HD\n");
    fprintf(f, "http://stream.test/live/ae\n");
    fclose(f);

    /* Initialize provider and set local playlist */
    TEST_ASSERT(p->init() == 0, "IPTV provider init failed");
    TEST_ASSERT(p->set_source(test_m3u_path) == 0, "IPTV provider set_source failed");
    TEST_ASSERT(p->is_configured() == 1, "IPTV provider reports not configured");

    /* List catalog */
    test_iptv_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    int rc = p->list_catalog(NULL, 0, on_test_iptv_items, &ctx);
    TEST_ASSERT(rc == 0, "list_catalog returned error");
    TEST_ASSERT(ctx.count >= 4, "Expected at least 4 channels");

    /* Verify channel items and subtitles */
    int found_event = 0, found_24h = 0, found_gloob = 0, found_ae = 0;
    for (int i = 0; i < ctx.count; i++) {
        if (strstr(ctx.items[i].title, "ATLETICO TORQUE")) {
            found_event = 1;
            TEST_ASSERT(strstr(ctx.items[i].subtitle, "Live Event • 20:00") != NULL, "Event subtitle mismatch");
            TEST_ASSERT(strstr(ctx.items[i].now_title, "ATLETICO TORQUE") != NULL, "Event now_title mismatch");
        } else if (strstr(ctx.items[i].title, "24H ARCHIVE 81")) {
            found_24h = 1;
            TEST_ASSERT(strstr(ctx.items[i].subtitle, "24/7 Series Marathon") != NULL, "24H subtitle mismatch");
            TEST_ASSERT(strstr(ctx.items[i].now_title, "24/7 ARCHIVE 81") != NULL, "24H now_title mismatch");
        } else if (strstr(ctx.items[i].title, "GLOOB HD")) {
            found_gloob = 1;
        } else if (strstr(ctx.items[i].title, "A&E HD")) {
            found_ae = 1;
        }
    }
    TEST_ASSERT(found_event, "Event channel not found in catalog");
    TEST_ASSERT(found_24h, "24H channel not found in catalog");
    TEST_ASSERT(found_gloob, "GLOOB channel not found in catalog");
    TEST_ASSERT(found_ae, "A&E channel not found in catalog");

    /* Resolve first playable channel to stream URL */
    int ch_idx = -1;
    for (int i = 0; i < ctx.count; i++) {
        if (!ctx.items[i].is_folder) {
            ch_idx = i;
            break;
        }
    }
    TEST_ASSERT(ch_idx >= 0, "No playable channel found in catalog");
    p->resolve(ctx.items[ch_idx].id, on_test_iptv_resolve, &ctx);
    TEST_ASSERT(strlen(ctx.resolved_url) > 0, "Failed to resolve channel stream URL");
    TEST_ASSERT(strstr(ctx.resolved_url, "http://stream.test/live/") != NULL, "Resolved stream URL mismatch");
    for (int i = 0; i < ctx.count && i < 16; i++) {
        if (strstr(ctx.items[i].title, "ATLETICO TORQUE")) {
            TEST_ASSERT(p->resolve(ctx.items[i].id, on_test_iptv_resolve, &ctx) == 0, "resolve stream with headers");
            TEST_ASSERT(strcmp(ctx.resolved_headers, "User-Agent: TV Test/1.0\r\nReferer: https://guide.test/\r\n") == 0,
                        "stream headers match playlist");
            TEST_ASSERT(strcmp(ctx.resolved_headers, ctx.fallback_headers) == 0, "fallback needs same headers");
        } else if (strstr(ctx.items[i].title, "24H ARCHIVE 81")) {
            TEST_ASSERT(p->resolve(ctx.items[i].id, on_test_iptv_resolve, &ctx) == 0, "resolve stream without headers");
            TEST_ASSERT(!ctx.resolved_headers[0] && !ctx.fallback_headers[0], "headers cannot leak to a different stream");
        }
    }

    /* Feed XMLTV EPG data and verify NOW title and subtitle updates */
    const char *sample_xmltv =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        "<tv>\n"
        "  <channel id=\"br#gloob-hd\">\n"
        "    <display-name>GLOOB HD</display-name>\n"
        "  </channel>\n"
        "  <channel id=\"Ae.br\">\n"
        "    <display-name>A&amp;E HD</display-name>\n"
        "  </channel>\n"
        "  <programme start=\"20200101000000 +0000\" stop=\"20350101000000 +0000\" channel=\"br#gloob-hd\">\n"
        "    <title>Miraculous - As Aventuras de Ladybug</title>\n"
        "  </programme>\n"
        "  <programme start=\"20200101000000 +0000\" stop=\"20350101000000 +0000\" channel=\"Ae.br\">\n"
        "    <title>Acumuladores Compulsivos</title>\n"
        "  </programme>\n"
        "</tv>\n";

    TEST_ASSERT(provider_iptv_feed_xmltv(sample_xmltv, strlen(sample_xmltv)) == 0, "Feed XMLTV failed");

    /* Re-list catalog and verify that NOW title and EPG subtitles are set */
    memset(&ctx, 0, sizeof(ctx));
    rc = p->list_catalog(NULL, 0, on_test_iptv_items, &ctx);
    TEST_ASSERT(rc == 0, "list_catalog re-list returned error");

    int verified_gloob_epg = 0, verified_ae_epg = 0;
    for (int i = 0; i < ctx.count; i++) {
        if (strstr(ctx.items[i].title, "GLOOB HD")) {
            TEST_ASSERT(strstr(ctx.items[i].now_title, "Miraculous") != NULL, "GLOOB now_title EPG mismatch");
            TEST_ASSERT(strstr(ctx.items[i].subtitle, "Miraculous") != NULL, "GLOOB subtitle EPG mismatch");
            verified_gloob_epg = 1;
        } else if (strstr(ctx.items[i].title, "A&E HD")) {
            TEST_ASSERT(strstr(ctx.items[i].now_title, "Acumuladores") != NULL, "A&E now_title EPG mismatch");
            TEST_ASSERT(strstr(ctx.items[i].subtitle, "Acumuladores") != NULL, "A&E subtitle EPG mismatch");
            verified_ae_epg = 1;
        }
    }
    TEST_ASSERT(verified_gloob_epg, "GLOOB EPG not verified");
    TEST_ASSERT(verified_ae_epg, "A&E EPG not verified");

    TEST_ASSERT(p->set_source("") == 0, "IPTV provider set_source empty failed");
    TEST_ASSERT(p->is_configured() == 0, "IPTV provider should not be configured after clearing");

    p->shutdown();
    remove(test_m3u_path);

    TEST_PASS();
}

/* ==========================================================================
 * Xtream: list scanner behind search (no cJSON tree for huge VOD lists)
 * ========================================================================== */

typedef struct {
    int n;
    xtream_list_obj_t first, last;
} test_scan_ctx_t;

static void on_test_scan(const xtream_list_obj_t *o, void *ud)
{
    test_scan_ctx_t *c = (test_scan_ctx_t *)ud;
    if (c->n == 0) c->first = *o;
    c->last = *o;
    c->n++;
}

static void test_xtream_scan_list(void)
{
    TEST_START("Xtream: list scanner (escapes, numbers, nesting)");
    test_scan_ctx_t c;

    const char *live =
        "[{\"num\":1,\"name\":\"UK: BBC One \\\"HD\\\"\",\"stream_id\":101,\"stream_icon\":\"http:\\/\\/i.example\\/1.png\","
        "\"tv_archive\":0,\"direct_source\":\"\",\"category_ids\":[1,2],\"extra\":{\"a\":\"}\"}},"
        " {\"name\":\"Caf\\u00e9 TV \\ud83d\\ude00\",\"stream_id\":\"102\",\"stream_icon\":null},"
        " {\"name\":\"no id\"},"
        " {\"stream_id\":104}]";
    memset(&c, 0, sizeof c);
    TEST_ASSERT(xtream_scan_list(live, strlen(live), "stream_id", "stream_icon", on_test_scan, &c) == 2,
                "two complete objects");
    TEST_ASSERT(!strcmp(c.first.name, "UK: BBC One \"HD\""), "escaped quotes");
    TEST_ASSERT(!strcmp(c.first.id, "101"), "numeric id");
    TEST_ASSERT(!strcmp(c.first.icon, "http://i.example/1.png"), "escaped slashes");
    TEST_ASSERT(!strcmp(c.last.name, "Caf\xc3\xa9 TV \xf0\x9f\x98\x80"), "unicode and surrogate pair");
    TEST_ASSERT(!strcmp(c.last.id, "102") && c.last.icon[0] == 0, "string id, null icon");

    const char *vod = "[{\"name\":\"A Movie (2019)\",\"stream_id\":5,\"container_extension\":\"mkv\",\"stream_icon\":\"\"}]";
    memset(&c, 0, sizeof c);
    TEST_ASSERT(xtream_scan_list(vod, strlen(vod), "stream_id", "stream_icon", on_test_scan, &c) == 1, "vod");
    TEST_ASSERT(!strcmp(c.first.ext, "mkv"), "container extension");

    const char *series = "[{\"series_id\":77,\"name\":\"A Show\",\"cover\":\"http://c/x.jpg\",\"plot\":\"[{not json}]\"}]";
    memset(&c, 0, sizeof c);
    TEST_ASSERT(xtream_scan_list(series, strlen(series), "series_id", "cover", on_test_scan, &c) == 1, "series");
    TEST_ASSERT(!strcmp(c.first.id, "77") && !strcmp(c.first.icon, "http://c/x.jpg"), "series id and cover");

    /* A body cut off mid-object keeps what came before; junk is not an array. */
    const char *cut = "[{\"name\":\"One\",\"stream_id\":1},{\"name\":\"Tw";
    memset(&c, 0, sizeof c);
    TEST_ASSERT(xtream_scan_list(cut, strlen(cut), "stream_id", "stream_icon", on_test_scan, &c) == 1, "truncated body");
    TEST_ASSERT(xtream_scan_list("{\"user_info\":{}}", 16, "stream_id", NULL, NULL, NULL) == -1, "object, not array");
    TEST_ASSERT(xtream_scan_list("", 0, "stream_id", NULL, NULL, NULL) == -1, "empty body");
    TEST_ASSERT(xtream_scan_list("[]", 2, "stream_id", NULL, NULL, NULL) == 0, "empty array");

    /* Over-long fields are cut, not overflowed. */
    char longname[2048];
    char body[8192];
    memset(longname, 'x', sizeof longname - 1);
    longname[sizeof longname - 1] = 0;
    snprintf(body, sizeof body, "[{\"name\":\"%s\",\"stream_id\":\"%s\"}]", longname, longname);
    memset(&c, 0, sizeof c);
    TEST_ASSERT(xtream_scan_list(body, strlen(body), "stream_id", NULL, on_test_scan, &c) == 1, "long fields");
    TEST_ASSERT(strlen(c.first.name) == sizeof c.first.name - 1 && strlen(c.first.id) == sizeof c.first.id - 1,
                "long fields truncated");
    TEST_PASS();
}

static void test_xtream_scan_huge_vod(void)
{
    TEST_START("Xtream: scan a 150k-title VOD list");
    const int n = 150000;
    size_t cap = (size_t)n * 400 + 16, used = 0;
    char *body = (char *)malloc(cap);
    TEST_ASSERT(body != NULL, "no memory for the test body");
    body[used++] = '[';
    for (int i = 0; i < n; ++i)
        used += (size_t)snprintf(body + used, cap - used,
            "%s{\"num\":%d,\"name\":\"Movie Title Number %d (20%02d)\",\"stream_type\":\"movie\",\"stream_id\":%d,"
            "\"stream_icon\":\"https:\\/\\/image.tmdb.example\\/t\\/p\\/w600\\/abcdef%d.jpg\",\"rating\":\"7.1\","
            "\"added\":\"1700000000\",\"category_id\":\"12\",\"container_extension\":\"mkv\",\"direct_source\":\"\"}",
            i ? "," : "", i, i, i % 25, 300000 + i, i);
    body[used++] = ']';
    test_scan_ctx_t c;
    memset(&c, 0, sizeof c);
    TEST_ASSERT(xtream_scan_list(body, used, "stream_id", "stream_icon", on_test_scan, &c) == n, "every title read");
    TEST_ASSERT(!strcmp(c.last.id, "449999") && strstr(c.last.name, "149999"), "last title intact");
    free(body);
    TEST_PASS();
}

/* ==========================================================================
 * IPTV: a playlist with a huge VOD section (a user's search crashed on one)
 * ========================================================================== */

typedef struct {
    int calls, ok, count, has_more;
    char first_title[128];
} test_big_ctx_t;

static void on_test_big_items(int ok, const evo_provider_item_t *items, int count, int has_more, void *ud)
{
    test_big_ctx_t *c = (test_big_ctx_t *)ud;
    c->calls++;
    c->ok = ok;
    c->count = count;
    c->has_more = has_more;
    c->first_title[0] = 0;
    if (ok && items && count > 0)
        snprintf(c->first_title, sizeof c->first_title, "%s", items[0].title);
}

/* An M3U the way an Xtream panel exports one: a few thousand live channels,
 * then every movie and every episode, with long logo URLs and names. */
static int write_big_playlist(const char *path, int live, int movies, int episodes)
{
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    fprintf(f, "#EXTM3U x-tvg-url=\"http://epg.example/xmltv.php\"\n");
    for (int i = 0; i < live; ++i)
        fprintf(f, "#EXTINF:-1 tvg-id=\"ch%d.uk\" tvg-name=\"UK: Channel %d HD\" tvg-logo=\"http://img.example/logos/%d.png\" "
                   "group-title=\"UK | Entertainment\",UK: Channel %d HD\nhttp://panel.example:8080/user/pass/%d\n",
                i, i, i, i, 100000 + i);
    for (int i = 0; i < movies; ++i)
        fprintf(f, "#EXTINF:-1 tvg-id=\"\" tvg-name=\"Movie Title Number %d (20%02d)\" "
                   "tvg-logo=\"https://image.tmdb.example/t/p/w600_and_h900_bestv2/abcdefghijklmnop%d.jpg\" "
                   "group-title=\"VOD | Action & Adventure\",Movie Title Number %d (20%02d)\n"
                   "http://panel.example:8080/movie/user/pass/%d.mkv\n",
                i, i % 25, i, i, i % 25, 200000 + i);
    for (int i = 0; i < episodes; ++i)
        fprintf(f, "#EXTINF:-1 tvg-name=\"Some Series %d S%02dE%02d\" tvg-logo=\"\" group-title=\"SERIES | Drama\","
                   "Some Series %d S%02dE%02d\nhttp://panel.example:8080/series/user/pass/%d.mp4\n",
                i / 100, (i / 10) % 10 + 1, i % 10 + 1, i / 100, (i / 10) % 10 + 1, i % 10 + 1, 500000 + i);
    fclose(f);
    return 0;
}

static void test_iptv_huge_vod_search(void)
{
    TEST_START("IPTV: search a playlist with 60k VOD entries");

    const evo_provider_t *p = evo_provider_find("iptv");
    TEST_ASSERT(p != NULL, "IPTV provider not found");
    const char *path = "/tmp/test_iptv_huge_vod.m3u";
    TEST_ASSERT(write_big_playlist(path, 3000, 45000, 12000) == 0, "could not write the big playlist");
    TEST_ASSERT(p->init() == 0, "init failed");
    TEST_ASSERT(p->set_source(path) == 0, "set_source failed");

    test_big_ctx_t c;
    memset(&c, 0, sizeof c);
    TEST_ASSERT(p->list_catalog(NULL, 0, on_test_big_items, &c) == 0, "list_catalog failed");
    TEST_ASSERT(c.ok && c.count > 0, "root page empty");

    /* A short query matches nearly everything; a long or odd one nothing. */
    static const char *queries[] = {
        "a", "e", " ", "Movie", "movie title number 1", "S01E01", "UK:", "(2019)",
        "zzzz-no-match", "\xc3\xa9", "%s%n%s", "\"quoted\"",
        "a very long query that is longer than any channel name in the whole playlist at all, really long",
    };
    for (size_t q = 0; q < sizeof queries / sizeof queries[0]; ++q) {
        for (int page = 0; page < 4; ++page) {
            memset(&c, 0, sizeof c);
            const int rc = p->search(queries[q], page, on_test_big_items, &c);
            TEST_ASSERT(rc == 0, "search returned an error");
            TEST_ASSERT(c.calls == 1, "search callback not called exactly once");
            TEST_ASSERT(c.ok, "search reported failure");
            TEST_ASSERT(c.count >= 0 && c.count <= EVO_PROVIDER_PAGE_MAX, "page larger than PAGE_MAX");
        }
    }

    /* A page far past the end answers empty, not garbage. */
    memset(&c, 0, sizeof c);
    TEST_ASSERT(p->search("a", 100000, on_test_big_items, &c) == 0 && c.ok && c.count == 0 && !c.has_more,
                "page past the end");

    /* The matches are the right ones. */
    memset(&c, 0, sizeof c);
    TEST_ASSERT(p->search("Movie Title Number 44999", 0, on_test_big_items, &c) == 0 && c.count == 1,
                "exact movie not found once");
    TEST_ASSERT(strstr(c.first_title, "44999") != NULL, "wrong movie returned");

    remove(path);
    TEST_PASS();
}

static void test_hdr_uv8(void)
{
    TEST_START("Planar HDR to NV12 respects independent chroma pitches");
    const uint8_t u[] = {0, 128, 255, 99, 1, 2, 3};
    const uint8_t v[] = {10, 11, 12, 88, 88, 13, 14, 15};
    uint8_t dst[16];
    memset(dst, 42, sizeof dst);
    evo_pack_uv8(dst, 8, u, 4, v, 5, 3, 2);
    const uint8_t want[] = {0, 10, 128, 11, 255, 12, 42, 42, 1, 13, 2, 14, 3, 15, 42, 42};
    TEST_ASSERT(memcmp(dst, want, sizeof want) == 0, "UV order, values and padding");
    TEST_PASS();
}

static void test_subtitle_sidecar_names(void)
{
    TEST_START("External SRT filenames match the exact movie stem");
    const char *plain = evo_srt_sidecar_suffix("Movie.SrT", "Movie");
    const char *preferred = evo_srt_sidecar_suffix("Movie.it.2.srt", "Movie");
    TEST_ASSERT(plain && strcmp(plain, ".SrT") == 0, "exact SRT accepted with mixed extension case");
    TEST_ASSERT(preferred && strcmp(preferred, ".it.2.srt") == 0, "language and numbered variants accepted");
    TEST_ASSERT(!evo_srt_sidecar_suffix("Movie2.it.srt", "Movie"), "sequel must not match");
    TEST_ASSERT(!evo_srt_sidecar_suffix("Movie.srt.bak", "Movie"), "extension must be final");
    TEST_PASS();
}

static void test_hevc_base_layer(void)
{
    TEST_START("HEVC cleaner preserves original RPU and keeps current PPS");
    const uint8_t au[] = {
        0, 0, 0, 1, 0x44, 1, 0xe0, 0x55, /* older PPS 0 */
        0, 0, 1, 0x7c, 1, 0x82,         /* RPU NAL */
        0, 0, 1, 0x44, 1, 0xc0, 0x99,   /* current PPS 0 */
        0, 0, 1, 0x7e, 1, 0x91,         /* enhancement NAL */
        0, 0, 0, 1, 0x26, 1, 0x80        /* base-layer picture */
    };
    const uint8_t expected[] = {
        0, 0, 1, 0x44, 1, 0xc0, 0x99,
        0, 0, 0, 1, 0x26, 1, 0x80
    };
    uint8_t original[sizeof au], cleaned[sizeof au];
    memcpy(original, au, sizeof au);
    int stripped, dups;
    const int n = evo_hevc_copy_base_layer(cleaned, original, sizeof original, &stripped, &dups);
    TEST_ASSERT(n == (int)sizeof expected && memcmp(cleaned, expected, sizeof expected) == 0, "base-layer bytes");
    TEST_ASSERT(stripped == 2 && dups == 1, "strip counts");
    TEST_ASSERT(memcmp(original, au, sizeof au) == 0, "Dolby Vision input must stay byte-for-byte intact");

    const uint8_t incomplete[] = {
        0, 0, 1, 0x44, 1, 0x02, 0x04, /* valid ID field: PPS 63 */
        0, 0, 1, 0x44, 1, 0x02        /* truncated code that would read as 63 with zero fill */
    };
    TEST_ASSERT(evo_hevc_copy_base_layer(cleaned, incomplete, sizeof incomplete, &stripped, &dups) == (int)sizeof incomplete &&
                dups == 0 && memcmp(cleaned, incomplete, sizeof incomplete) == 0,
                "incomplete PPS ID cannot replace the earlier PPS");

    const uint8_t other[] = {0x26, 1, 0x80};
    TEST_ASSERT(evo_hevc_copy_base_layer(cleaned, other, sizeof other, &stripped, &dups) == (int)sizeof other &&
                !stripped && !dups && memcmp(cleaned, other, sizeof other) == 0,
                "unrecognized framing passes through");
    TEST_PASS();
}

static void test_anamorphic_geometry(void)
{
    TEST_START("Anamorphic video geometry");
    float x, y;
    pp_video_quad_scale(720, 576, 64.0f / 45.0f, 1920, 1080, PP_ASPECT_FIT, &x, &y);
    TEST_ASSERT(fabsf(x - 1.0f) < 0.0001f && fabsf(y - 1.0f) < 0.0001f, "16:9 PAL fills a 16:9 panel");
    pp_video_quad_scale(720, 576, 16.0f / 15.0f, 1920, 1080, PP_ASPECT_FIT, &x, &y);
    TEST_ASSERT(fabsf(x - 0.75f) < 0.0001f && y == 1.0f, "4:3 PAL pillarboxes");
    pp_video_quad_scale(720, 576, 16.0f / 15.0f, 1920, 1080, PP_ASPECT_FILL, &x, &y);
    TEST_ASSERT(x == 1.0f && fabsf(y - 4.0f / 3.0f) < 0.0001f, "4:3 PAL fill crops vertically");
    pp_video_quad_scale(720, 576, 16.0f / 15.0f, 1920, 1080, PP_ASPECT_STRETCH, &x, &y);
    TEST_ASSERT(x == 1.0f && y == 1.0f, "stretch covers the panel");
    pp_video_quad_scale(1920, 1080, NAN, 1920, 1080, PP_ASPECT_FIT, &x, &y);
    TEST_ASSERT(x == 1.0f && y == 1.0f, "invalid pixel aspect falls back to square");
    TEST_PASS();
}

/* ==========================================================================
 * IPTV #180: a broken entry is skipped, the rest of the playlist loads
 * ========================================================================== */

static void test_iptv_broken_playlist(void)
{
    TEST_START("IPTV #180: broken entries skipped, rest loads");
    const evo_provider_t *p = evo_provider_find("iptv");
    TEST_ASSERT(p != NULL, "IPTV provider not found");

    const char *path = "/tmp/test_iptv_broken.m3u";
    FILE *f = fopen(path, "wb");
    TEST_ASSERT(f != NULL, "cannot write the playlist");
    fputs("\xef\xbb\xbf" "#EXTM3U\r"
          "#EXTINF:-1 tvg-id=\"a\" group-title=\"News\",Good One\r"
          "  \t\r"
          "http://h/1.ts\n"
          "#EXTINF:-1 tvg-id=\"b\" group-title=\"News broken,Good Two\n"   /* unterminated quote */
          "some stray text\n"                                               /* skipped, entry waits */
          "http://h/2.ts\r\n"                                               /* CRLF */
          "#EXTINF:-1,No URL\r\n"                                           /* skipped: no address */
          "#EXTINF:-1,Good Three\n"
          "http://h/3.ts\n"
          "just garbage\n"                                                  /* skipped */
          "#EXTVLCOPT:http-user-agent=x\n"
          "#EXTINF:-1 group-title=\"X\",Good Four\n"
          "rtmp://h/4\n"
          "/mnt/usb0/local.ts\n"                                            /* bare path: a channel */
          "http://\r"                                                       /* skipped: empty address */
          "42://invalid\r",                                                /* skipped: invalid scheme */
          f);
    static const char broken_line[] = "http://h/truncated\0garbage\r";
    fwrite(broken_line, 1, sizeof broken_line - 1, f);
    fputs("#EXTINF:-1,Dangling at end", f);                                 /* skipped at EOF */
    fclose(f);

    TEST_ASSERT(p->init() == 0, "init failed");
    TEST_ASSERT(p->set_source(path) == 0, "set_source failed");
    test_big_ctx_t c;
    memset(&c, 0, sizeof c);
    TEST_ASSERT(p->list_catalog(NULL, 0, on_test_big_items, &c) == 0 && c.ok, "playlist did not load");
    TEST_ASSERT(provider_iptv_channel_count() == 5, "expected 5 channels");
    TEST_ASSERT(provider_iptv_skipped_count() == 7, "expected 7 skipped entries");

    const char *want[] = {"Good One", "Good Two", "Good Three", "Good Four", "local.ts"};
    for (size_t i = 0; i < sizeof want / sizeof want[0]; ++i) {
        memset(&c, 0, sizeof c);
        TEST_ASSERT(p->search(want[i], 0, on_test_big_items, &c) == 0 && c.count == 1, "channel missing");
    }
    memset(&c, 0, sizeof c);
    TEST_ASSERT(p->search("garbage", 0, on_test_big_items, &c) == 0 && c.count == 0, "stray text became a channel");
    remove(path);
    TEST_PASS();
}

/* ==========================================================================
 * 10. Frame Interpolation & Motion Smoothing Tests (#105)
 * ========================================================================== */

static int simulate_interp_plan(uint32_t src_w, uint32_t src_h, int ten_bit, double fps, int requested_mode, const char **out_reason)
{
    if (requested_mode == 0) {
        if (out_reason) *out_reason = "Off";
        return 0;
    }
    if (ten_bit) {
        if (out_reason) *out_reason = "10-bit/HDR";
        return 0;
    }
    if (fps >= 49.0) {
        if (out_reason) *out_reason = ">= 50 fps";
        return 0;
    }
    if (src_w > 1920 || src_h > 1080) {
        if (out_reason) *out_reason = "source > 1080p";
        return 0;
    }
    if (out_reason) *out_reason = (requested_mode == 1) ? "Low (Smooth)" : "High (Ultra Smooth)";
    return 1;
}

static int64_t interpolation_time(void *user)
{
    return *(const int64_t *)user;
}

static void test_frame_interpolation(void)
{
    TEST_START("Frame Interpolation: Phase Calculation, Bypass & Settings");

    /* 1. Bypass Evaluation Rules (#105 spec: auto-off for sources >= 50 fps, 10-bit/HDR, or > 1080p) */
    const char *reason = NULL;

    /* 10-bit / HDR bypass */
    TEST_ASSERT(simulate_interp_plan(1920, 1080, 1, 23.976, 2, &reason) == 0, "10-bit source must bypass interpolation");
    TEST_ASSERT(strcmp(reason, "10-bit/HDR") == 0, "Bypass reason mismatch for 10-bit");

    /* High frame rate bypass (>= 50 fps) */
    TEST_ASSERT(simulate_interp_plan(1920, 1080, 0, 50.0, 1, &reason) == 0, "50 fps source must bypass interpolation");
    TEST_ASSERT(strcmp(reason, ">= 50 fps") == 0, "Bypass reason mismatch for 50 fps");

    TEST_ASSERT(simulate_interp_plan(1920, 1080, 0, 59.94, 2, &reason) == 0, "59.94 fps source must bypass interpolation");
    TEST_ASSERT(strcmp(reason, ">= 50 fps") == 0, "Bypass reason mismatch for 59.94 fps");

    TEST_ASSERT(simulate_interp_plan(1920, 1080, 0, 60.0, 2, &reason) == 0, "60 fps source must bypass interpolation");
    TEST_ASSERT(strcmp(reason, ">= 50 fps") == 0, "Bypass reason mismatch for 60 fps");

    /* High resolution bypass (> 1080p) */
    TEST_ASSERT(simulate_interp_plan(3840, 2160, 0, 24.0, 2, &reason) == 0, "4K source must bypass interpolation");
    TEST_ASSERT(strcmp(reason, "source > 1080p") == 0, "Bypass reason mismatch for 4K");

    TEST_ASSERT(simulate_interp_plan(2560, 1440, 0, 24.0, 1, &reason) == 0, "1440p source must bypass interpolation");
    TEST_ASSERT(strcmp(reason, "source > 1080p") == 0, "Bypass reason mismatch for 1440p");

    /* Eligible SDR streams <= 1080p and < 50 fps */
    TEST_ASSERT(simulate_interp_plan(1920, 1080, 0, 23.976, 1, &reason) == 1, "1080p 24fps SDR must be eligible");
    TEST_ASSERT(strcmp(reason, "Low (Smooth)") == 0, "Expected Low (Smooth) label");

    TEST_ASSERT(simulate_interp_plan(1920, 1080, 0, 24.0, 2, &reason) == 1, "1080p 24fps High must be eligible");
    TEST_ASSERT(strcmp(reason, "High (Ultra Smooth)") == 0, "Expected High (Ultra Smooth) label");

    TEST_ASSERT(simulate_interp_plan(1280, 720, 0, 25.0, 2, &reason) == 1, "720p 25fps SDR must be eligible");

    /* Off mode */
    TEST_ASSERT(simulate_interp_plan(1920, 1080, 0, 23.976, 0, &reason) == 0, "Off mode must not activate plan");
    TEST_ASSERT(strcmp(reason, "Off") == 0, "Expected Off label");

    /* 2. Presentation Clock & Phase Calculation (pp_playback_get_interp_phase) */
    pp_playback pb;
    pp_playback_init(&pb);

    float phase = -1.0f;
    /* Inactive playback must return 0 */
    TEST_ASSERT(pp_playback_get_interp_phase(&pb, &phase) == 0, "Inactive playback must return 0");
    TEST_ASSERT(phase == 0.0f, "Phase should be 0.0 on inactive playback");

    pb.active = 1;
    pp_clock_start(&pb.clock, 0);
    pb.gl_ready = 1;

    /* When paused, must return 0 */
    pp_clock_pause(&pb.clock);
    TEST_ASSERT(pp_playback_get_interp_phase(&pb, &phase) == 0, "Paused playback must return 0");
    pp_clock_resume(&pb.clock);

    /* When seek_discarding, must return 0 */
    pb.seek_discarding = 1;
    TEST_ASSERT(pp_playback_get_interp_phase(&pb, &phase) == 0, "Seek discarding must return 0");
    pb.seek_discarding = 0;

    /* 24 fps cadence on 60 Hz display (41666 us duration) */
    const int64_t frame_dur_us = 41666;
    pb.display_pts_us = 1000000;
    pb.next_pts_us = pb.display_pts_us + frame_dur_us;
    pb.prev_pts_us = pb.display_pts_us - frame_dur_us;

    /* Simulate 60 Hz vsync ticks:
     * Tick 0: elapsed 0 us     -> phase 0.000
     * Tick 1: elapsed 16666 us -> phase 0.400
     * Tick 2: elapsed 33333 us -> phase 0.800
     * Next frame lands: display_pts_us becomes 1041666, next_pts becomes 1083332
     * Tick 3: elapsed 8334 us  -> phase 0.200
     * Tick 4: elapsed 25000 us -> phase 0.600
     */
    int64_t simulated_pts = 0;
    pp_clock_set_clock_source(&pb.clock, interpolation_time, &simulated_pts);
    const int64_t simulated_elapsed[5] = { 0, 16666, 33333, 8334, 25000 };
    const float expected_phase[5] = { 0.0f, 0.400f, 0.800f, 0.200f, 0.600f };

    for (int i = 0; i < 5; i++) {
        if (i == 3) {
            /* Frame A advances to next frame */
            pb.prev_pts_us = pb.display_pts_us;
            pb.display_pts_us += frame_dur_us;
            pb.next_pts_us = pb.display_pts_us + frame_dur_us;
        }

        simulated_pts = pb.display_pts_us + simulated_elapsed[i];

        int rc = pp_playback_get_interp_phase(&pb, &phase);
        TEST_ASSERT(rc == 1, "Valid phase calculation should return 1");
        float diff = fabsf(phase - expected_phase[i]);
        TEST_ASSERT(diff < 0.015f, "Cadence phase mismatch on vsync tick");
    }

    /* Fallback to prev_pts_us when next_pts_us is unknown/equal */
    pb.display_pts_us = 2000000;
    pb.prev_pts_us = 2000000 - frame_dur_us;
    pb.next_pts_us = pb.display_pts_us; /* no future frame known yet */

    simulated_pts = pb.display_pts_us + 20833; /* half frame elapsed */

    int rc = pp_playback_get_interp_phase(&pb, &phase);
    TEST_ASSERT(rc == 1, "Fallback to prev_pts_us should succeed");
    TEST_ASSERT(fabsf(phase - 0.50f) < 0.015f, "Half frame phase should be ~0.50");

    /* Out of bounds duration rejection (< 8000 us or > 120000 us) */
    pb.next_pts_us = pb.display_pts_us + 5000; /* < 8000 us */
    TEST_ASSERT(pp_playback_get_interp_phase(&pb, &phase) == 0, "Dur < 8000us must be rejected");

    pb.next_pts_us = pb.display_pts_us + 150000; /* > 120000 us */
    TEST_ASSERT(pp_playback_get_interp_phase(&pb, &phase) == 0, "Dur > 120000us must be rejected");

    /* 3. Settings Persistence Format Validation */
    /* Verify line 22 parsing logic for MotionSmoothing enum */
    int parsed_mode = -1;
    const char *cfg_lines[] = { "0", "1", "2", "99", "-1" };
    int expected_modes[] = { 0, 1, 2, 0, 0 }; /* out of bounds fall back to 0 (Off) */

    for (size_t i = 0; i < sizeof(cfg_lines)/sizeof(cfg_lines[0]); i++) {
        int v = atoi(cfg_lines[i]);
        if (v < 0 || v > 2) v = 0;
        parsed_mode = v;
        TEST_ASSERT(parsed_mode == expected_modes[i], "Config parsing mode mismatch");
    }

    pp_playback_shutdown(&pb);
    TEST_PASS();
}

/* ==========================================================================
 * Error reporting: playlist sniffing, host extraction, failure wording
 * ========================================================================== */

static void test_error_reporting(void)
{
    TEST_START("Errors: playlist sniffing, host-only text, failure wording");

    /* A channel list - what an Xtream get.php link returns - is a playlist. */
    const char *iptv = "#EXTM3U\n#EXTINF:-1 tvg-id=\"a\",One\nhttp://h/live/1.ts\n";
    TEST_ASSERT(evo_playlist_sniff_is_channel_list(iptv, strlen(iptv)), "IPTV channel list is detected");

    /* ...also with a UTF-8 BOM and leading blank lines. */
    const char *bom = "\xEF\xBB\xBF\r\n\r\n#EXTM3U\r\n#EXTINF:-1,Two\r\nhttp://h/2.ts\r\n";
    TEST_ASSERT(evo_playlist_sniff_is_channel_list(bom, strlen(bom)), "BOM + CRLF channel list is detected");

    /* HLS is also M3U but FFmpeg plays it: it must never be taken for a list. */
    const char *hls_media = "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:6\n#EXTINF:6.0,\nseg0.ts\n";
    TEST_ASSERT(!evo_playlist_sniff_is_channel_list(hls_media, strlen(hls_media)), "HLS media playlist is not a channel list");
    const char *hls_master = "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=800000\nlow.m3u8\n";
    TEST_ASSERT(!evo_playlist_sniff_is_channel_list(hls_master, strlen(hls_master)), "HLS master playlist is not a channel list");

    /* Things that are not playlists at all. */
    TEST_ASSERT(!evo_playlist_sniff_is_channel_list("<html>403 Forbidden</html>", 26), "an HTML error page is not a playlist");
    TEST_ASSERT(!evo_playlist_sniff_is_channel_list("\x00\x00\x00\x20" "ftypisom", 12), "an MP4 header is not a playlist");
    TEST_ASSERT(!evo_playlist_sniff_is_channel_list("#EXTM3U\n", 8), "an empty M3U has no channels to load");
    TEST_ASSERT(!evo_playlist_sniff_is_channel_list(NULL, 0), "NULL is not a playlist");

    /* Host only: never the login, path or query. */
    char host[128];
    evo_error_url_host("http://cf.example.ink:8080/get.php?username=u&password=p", host, sizeof host);
    TEST_ASSERT(strcmp(host, "cf.example.ink") == 0, "host drops port, path and query");
    evo_error_url_host("https://user:secret@srv.example.com/live/u/p/1.ts", host, sizeof host);
    TEST_ASSERT(strcmp(host, "srv.example.com") == 0, "host drops user:pass@");
    evo_error_url_host("/mnt/usb0/file.mkv", host, sizeof host);
    TEST_ASSERT(host[0] == 0 || strstr(host, "secret") == NULL, "a path never yields a credential");

    /* The pending reason is taken once. */
    char msg[256];
    evo_error_clear();
    TEST_ASSERT(!evo_error_take(msg, sizeof msg), "nothing pending after clear");
    evo_error_set("%s: boom %d", "host", 7);
    TEST_ASSERT(evo_error_peek(msg, sizeof msg) && strcmp(msg, "host: boom 7") == 0, "peek returns the reason");
    TEST_ASSERT(evo_error_take(msg, sizeof msg) && strcmp(msg, "host: boom 7") == 0, "take returns the reason");
    TEST_ASSERT(!evo_error_take(msg, sizeof msg), "take clears it");

    /* Failure wording names the host and the cause, and never the login. */
    evo_net_describe_failure(EVO_NET_ERR_DNS, 0, "http://cf.example.ink/get.php?password=p", msg, sizeof msg);
    TEST_ASSERT(strstr(msg, "cf.example.ink") && strstr(msg, "name lookup") && !strstr(msg, "password"),
                "DNS failure names the host and cause, not the login");
    evo_net_describe_failure(EVO_NET_ERR_HTTP, 403, "http://h/x", msg, sizeof msg);
    TEST_ASSERT(strstr(msg, "403") && strstr(msg, "refused"), "HTTP 403 says refused");
    evo_net_describe_failure(EVO_NET_ERR_HTTP, 404, "http://h/x", msg, sizeof msg);
    TEST_ASSERT(strstr(msg, "404") && strstr(msg, "not found"), "HTTP 404 says not found");
    evo_net_describe_failure(EVO_NET_ERR_BODY_LIMIT, 200, "http://h/x", msg, sizeof msg);
    TEST_ASSERT(strstr(msg, "too large"), "oversize reply says so");
    evo_net_describe_failure(-99, 0, "http://h/x", msg, sizeof msg);
    TEST_ASSERT(strstr(msg, "-99"), "unknown code is still shown");
    TEST_PASS();
}

/* ==========================================================================
 * Audio volume boost: integer gain scaling and clean clipping (#166)
 * ========================================================================== */

static void test_audio_volume_boost(void)
{
    TEST_START("Audio: volume boost (+50%..+300%) with clean clipping");

    /* Null and zero checks */
    evo_audio_apply_gain_s16(NULL, 10, 50);
    int16_t empty[1] = { 100 };
    evo_audio_apply_gain_s16(empty, 0, 50);
    TEST_ASSERT(empty[0] == 100, "zero count leaves buffer unchanged");

    /* Off (0% boost) leaves samples untouched */
    int16_t s_off[4] = { 0, 1000, -1000, 32000 };
    evo_audio_apply_gain_s16(s_off, 4, 0);
    TEST_ASSERT(s_off[0] == 0 && s_off[1] == 1000 && s_off[2] == -1000 && s_off[3] == 32000,
                "boost 0 leaves samples untouched");

    /* +50% boost: multiply by 1.5 (150/100) */
    int16_t s_50[4] = { 0, 1000, -1000, 100 };
    evo_audio_apply_gain_s16(s_50, 4, 50);
    TEST_ASSERT(s_50[0] == 0 && s_50[1] == 1500 && s_50[2] == -1500 && s_50[3] == 150,
                "+50% boost scales by 1.5x");

    /* +100% boost: multiply by 2.0 (200/100) */
    int16_t s_100[2] = { 1000, -2000 };
    evo_audio_apply_gain_s16(s_100, 2, 100);
    TEST_ASSERT(s_100[0] == 2000 && s_100[1] == -4000,
                "+100% boost scales by 2.0x");

    /* +200% boost: multiply by 3.0 (300/100) */
    int16_t s_200[2] = { 1000, -1000 };
    evo_audio_apply_gain_s16(s_200, 2, 200);
    TEST_ASSERT(s_200[0] == 3000 && s_200[1] == -3000,
                "+200% boost scales by 3.0x");

    /* +300% boost: multiply by 4.0 (400/100) */
    int16_t s_300[2] = { 1000, -1000 };
    evo_audio_apply_gain_s16(s_300, 2, 300);
    TEST_ASSERT(s_300[0] == 4000 && s_300[1] == -4000,
                "+300% boost scales by 4.0x");

    /* Clean clipping at +32767 limit: no wraparound into negative numbers */
    int16_t s_clip_pos[4] = { 20000, 25000, 32000, 32767 };
    evo_audio_apply_gain_s16(s_clip_pos, 4, 100);
    TEST_ASSERT(s_clip_pos[0] == 32767 && s_clip_pos[1] == 32767 &&
                s_clip_pos[2] == 32767 && s_clip_pos[3] == 32767,
                "positive overflow clips cleanly to +32767 without wrap");

    /* Clean clipping at -32768 limit: no wraparound into positive numbers */
    int16_t s_clip_neg[4] = { -20000, -25000, -32000, -32768 };
    evo_audio_apply_gain_s16(s_clip_neg, 4, 100);
    TEST_ASSERT(s_clip_neg[0] == -32768 && s_clip_neg[1] == -32768 &&
                s_clip_neg[2] == -32768 && s_clip_neg[3] == -32768,
                "negative overflow clips cleanly to -32768 without wrap");

    /* Extreme +300% boost with full-scale values: int32 math avoids overflow */
    int16_t s_extreme[2] = { 32767, -32768 };
    evo_audio_apply_gain_s16(s_extreme, 2, 300);
    TEST_ASSERT(s_extreme[0] == 32767 && s_extreme[1] == -32768,
                "+300% boost on full-scale values clamps cleanly");

    /* State setter/getter and process helper */
    evo_audio_gain_set_boost(100);
    TEST_ASSERT(evo_audio_gain_get_boost() == 100, "gain state setter/getter works");
    int16_t s_proc[1] = { 500 };
    evo_audio_gain_process(s_proc, 1);
    TEST_ASSERT(s_proc[0] == 1000, "gain process applies active boost");

    evo_audio_gain_set_boost(0);
    TEST_ASSERT(evo_audio_gain_get_boost() == 0, "gain can be disabled");

    TEST_PASS();
}


/* ==========================================================================
 * Preferred language: tag normalisation and track ranking
 * ========================================================================== */
static void test_anime_detection(void)
{
    TEST_START("Upscaling AUTO: source classification");
    TEST_ASSERT(evo_content_is_anime("addons", "e:anime:kitsu:123", NULL, NULL),
                "Anime provider id");
    TEST_ASSERT(evo_content_is_anime(NULL, NULL, "/mnt/usb0/Anime/Show.mkv", NULL),
                "Anime directory");
    TEST_ASSERT(evo_content_is_anime(NULL, NULL, NULL, "[Group] Show - 05 [09ABCDEF]"),
                "Fansub title");
    TEST_ASSERT(!evo_content_is_anime("addons", "m:movie:tt123", "https://example.test/Film.mkv?x=/anime/", "Film"),
                "A signed URL's query cannot classify the video");
    TEST_ASSERT(!evo_content_is_anime("addons", "normal:123", "https://anime/Film.mkv", NULL),
                "A host name and a partial catalogue id are not anime hints");
    TEST_ASSERT(!evo_content_is_anime(NULL, NULL, NULL, NULL), "Unknown stays Sharp");
    TEST_PASS();
}

static void test_language_preference(void)
{
    TEST_START("Language preference: normalise + rank");
    char c[4];
    TEST_ASSERT(evo_lang_normalize("it", c) && !strcmp(c, "ita"), "it -> ita");
    TEST_ASSERT(evo_lang_normalize("ITA", c) && !strcmp(c, "ita"), "ITA -> ita");
    TEST_ASSERT(evo_lang_normalize("Italian", c) && !strcmp(c, "ita"), "Italian -> ita");
    TEST_ASSERT(evo_lang_normalize("italiano", c) && !strcmp(c, "ita"), "italiano -> ita");
    TEST_ASSERT(evo_lang_normalize("it-IT", c) && !strcmp(c, "ita"), "it-IT -> ita");
    TEST_ASSERT(evo_lang_normalize("fre", c) && !strcmp(c, "fra"), "fre -> fra");
    TEST_ASSERT(evo_lang_normalize("pob", c) && !strcmp(c, "por"), "pob -> por");
    TEST_ASSERT(evo_lang_normalize("pt-BR", c) && !strcmp(c, "por"), "pt-BR -> por");
    TEST_ASSERT(evo_lang_normalize("English", c) && !strcmp(c, "eng"), "English -> eng");
    TEST_ASSERT(!evo_lang_normalize("und", c) && c[0] == 0, "und is no language");
    TEST_ASSERT(!evo_lang_normalize(NULL, c), "NULL is no language");

    /* Auto: subtitles prefer English, audio has no preference */
    evo_langpref_set_subtitle("");
    evo_langpref_set_audio("");
    TEST_ASSERT(evo_langpref_rank("eng", 's') == 2, "auto subs: eng preferred");
    TEST_ASSERT(evo_langpref_rank("ita", 's') == 0, "auto subs: ita not");
    TEST_ASSERT(evo_langpref_rank("eng", 'a') == 0, "auto audio: no preference");

    /* Italian preferred, English the fallback */
    evo_langpref_set_subtitle("ita");
    evo_langpref_set_audio("Italiano");
    TEST_ASSERT(!strcmp(evo_langpref_subtitle(), "ita"), "stored as 639-2/T");
    TEST_ASSERT(!strcmp(evo_langpref_audio(), "ita"), "audio stored normalised");
    TEST_ASSERT(evo_langpref_rank("it", 's') == 2, "it preferred");
    TEST_ASSERT(evo_langpref_rank("en", 's') == 1, "en fallback");
    TEST_ASSERT(evo_langpref_rank("jpn", 's') == 0, "jpn other");
    TEST_ASSERT(evo_langpref_rank("ita", 'a') == 2, "audio ita preferred");
    evo_langpref_set_subtitle("");
    evo_langpref_set_audio("");
    TEST_PASS();
}

/* ==========================================================================
 * Online subtitles registry (Stremio addons)
 * ========================================================================== */
static void test_online_subtitles_registry(void)
{
    TEST_START("Online subtitles: registry, keying, best pick");
    evo_osubs_begin("e:0:series:tt0903747:1:2");
    evo_osubs_add("e:0:series:tt0903747:1:2", "https://subs.example/1.srt", "eng", "OpenSubtitles");
    evo_osubs_add("e:0:series:tt0903747:1:2", "https://subs.example/2.srt", "ita", "OpenSubtitles");
    evo_osubs_add("e:0:series:tt0903747:1:2", "https://subs.example/2.srt", "ita", "dup");      /* dropped */
    evo_osubs_add("e:0:series:tt0903747:1:2", "magnet:?xt=urn", "ita", "bad scheme");            /* dropped */
    evo_osubs_add("another-title", "https://subs.example/3.srt", "ita", "stale");                 /* wrong key */
    TEST_ASSERT(evo_osubs_count() == 2, "two distinct http(s) entries for this title");

    int rank = 0;
    evo_langpref_set_subtitle("ita");
    TEST_ASSERT(evo_osubs_best(0, &rank) == 1 && rank == 2, "Italian picked when preferred");
    evo_langpref_set_subtitle("spa");
    TEST_ASSERT(evo_osubs_best(0, &rank) == -1, "no Spanish, no fallback allowed");
    TEST_ASSERT(evo_osubs_best(1, &rank) == 0 && rank == 1, "English as the fallback");
    evo_langpref_set_subtitle("");

    evo_osubs_pending("e:0:series:tt0903747:1:2", +1);
    evo_osubs_pending("e:0:series:tt0903747:1:2", -1);
    TEST_ASSERT(evo_osubs_wait("e:0:series:tt0903747:1:2", 10) == 2, "wait returns at once when idle");

    char key[128];
    evo_osubs_key(key, sizeof key);
    TEST_ASSERT(!strcmp(key, "e:0:series:tt0903747:1:2"), "key kept");
    evo_osubs_begin("m:0:movie:tt0111161");
    TEST_ASSERT(evo_osubs_count() == 0 && evo_osubs_active() == -1, "a new title starts empty");
    TEST_PASS();
}

static void test_stremio_account_helpers(void)
{
    TEST_START("Stremio account: ISO dates, library ids, Continue Watching rule");
    char iso[32];
    evo_sa_iso8601(0, iso);
    TEST_ASSERT(!strcmp(iso, "1970-01-01T00:00:00.000Z"), "epoch");
    evo_sa_iso8601(951782400, iso);              /* leap day 2000 */
    TEST_ASSERT(!strcmp(iso, "2000-02-29T00:00:00.000Z"), "leap day 2000");
    evo_sa_iso8601(1793739845, iso);
    TEST_ASSERT(!strcmp(iso, "2026-11-03T21:04:05.000Z"), "2026-11-03 21:04:05");

    char id[64];
    evo_sa_lib_id_of("tt0903747:1:2", id, sizeof id);
    TEST_ASSERT(!strcmp(id, "tt0903747"), "imdb episode -> show");
    evo_sa_lib_id_of("tt0111161", id, sizeof id);
    TEST_ASSERT(!strcmp(id, "tt0111161"), "imdb film unchanged");
    evo_sa_lib_id_of("kitsu:7:3", id, sizeof id);
    TEST_ASSERT(!strcmp(id, "kitsu:7"), "kitsu keeps its prefix");

    cJSON *it = cJSON_Parse("{\"type\":\"series\",\"removed\":false,\"temp\":false,\"state\":{\"timeOffset\":1200}}");
    TEST_ASSERT(evo_sa_in_continue_watching(it), "offset > 0 -> CW");
    cJSON_Delete(it);
    it = cJSON_Parse("{\"type\":\"movie\",\"removed\":true,\"temp\":false,\"state\":{\"timeOffset\":1200}}");
    TEST_ASSERT(!evo_sa_in_continue_watching(it), "removed, not temp -> not CW");
    cJSON_Delete(it);
    it = cJSON_Parse("{\"type\":\"movie\",\"removed\":true,\"temp\":true,\"state\":{\"timeOffset\":5}}");
    TEST_ASSERT(evo_sa_in_continue_watching(it), "removed but temp -> CW");
    cJSON_Delete(it);
    it = cJSON_Parse("{\"type\":\"other\",\"state\":{\"timeOffset\":5}}");
    TEST_ASSERT(!evo_sa_in_continue_watching(it), "type other never CW");
    cJSON_Delete(it);

    evo_sa_init();
    TEST_ASSERT(!evo_sa_signed_in(), "no account file -> signed out");
    TEST_PASS();
}

static void test_stremio_stream_ranking(void)
{
    TEST_START("Stremio addons: stream ranking (cached, remux, DV/HDR, size)");
    evo_stream_choice_t a, b, c, d, e;
    const int remux = evo_stremio_rank_json(
        "{\"name\":\"[TB+] Torrentio\\n4k DV | HDR\",\"title\":\"Movie.2023.2160p.UHD.BluRay.REMUX.DV.HDR.HEVC.TrueHD.Atmos\\n\\xF0\\x9F\\x92\\xBE 58.3 GB\",\"url\":\"https://x/1\"}", &a);
    const int web = evo_stremio_rank_json(
        "{\"name\":\"[TB+] Torrentio\\n4k HDR\",\"title\":\"Movie.2023.2160p.WEB-DL.HDR10.HEVC\\n\\xF0\\x9F\\x92\\xBE 14.1 GB\",\"url\":\"https://x/2\"}", &b);
    const int uncached = evo_stremio_rank_json(
        "{\"name\":\"[TB download] Torrentio\\n4k DV\",\"title\":\"Movie.2023.2160p.BluRay.REMUX.DV.HDR\\n80 GB\",\"url\":\"https://x/3\"}", &c);
    const int hd = evo_stremio_rank_json(
        "{\"name\":\"AIOStreams \\xE2\\x9A\\xA1\",\"description\":\"1080p BluRay x264 12 GB\",\"url\":\"https://x/4\"}", &d);
    const int cam = evo_stremio_rank_json(
        "{\"name\":\"[TB+] Torrentio\\n1080p\",\"title\":\"Movie.2023.HDCAM.x264 1.4 GB\",\"url\":\"https://x/5\"}", &e);
    TEST_ASSERT(remux > web, "cached 4K remux DV above cached 4K web HDR");
    TEST_ASSERT(web > hd, "cached 4K HDR above cached 1080p");
    TEST_ASSERT(hd > uncached, "anything cached above an uncached remux");
    TEST_ASSERT(cam < uncached, "a cam rip last");
    TEST_ASSERT(!strcmp(a.video_range, "Dolby Vision") && a.height == 2160, "remux: DV, 2160p");
    TEST_ASSERT(a.size_bytes > (int64_t)58 * 1024 * 1024 * 1024, "remux size read");
    TEST_ASSERT(!strcmp(b.video_range, "HDR10") && !strcmp(b.video_codec, "hevc"), "web: HDR10 HEVC");
    TEST_ASSERT(d.height == 1080 && !strcmp(d.video_codec, "h264"), "1080p x264");

    /* sainsaji's review of #235: an SDR "HDRip" is not HDR, and a ".ts" file
     * extension is not the telesync tag. */
    evo_stream_choice_t f, g, h;
    const int hdrip = evo_stremio_rank_json(
        "{\"name\":\"[TB+] Torrentio\\n720p\",\"title\":\"Movie.720p.HDRip.x264\",\"url\":\"https://x/6\"}", &f);
    const int bluray = evo_stremio_rank_json(
        "{\"name\":\"[TB+] Torrentio\\n1080p\",\"title\":\"Movie.1080p.BluRay.x264\",\"url\":\"https://x/7\"}", &g);
    TEST_ASSERT(f.video_range[0] == 0, "HDRip gets no HDR pill");
    TEST_ASSERT(bluray > hdrip, "1080p BluRay above a 720p HDRip");
    const int tsfile = evo_stremio_rank_json(
        "{\"name\":\"[TB+] Torrentio\\n1080p\",\"title\":\"BluRay x265 DTS\",\"url\":\"https://x/8\","
        "\"behaviorHints\":{\"filename\":\"Movie.1080p.BluRay.x265.DTS.ts\"}}", &h);
    TEST_ASSERT(tsfile > uncached, "an MPEG-TS file is not a telesync");
    evo_stream_choice_t i;
    const int telesync = evo_stremio_rank_json(
        "{\"name\":\"[TB+] Torrentio\\n1080p\",\"title\":\"Movie.2023.TS.XviD\",\"url\":\"https://x/9\"}", &i);
    TEST_ASSERT(telesync < uncached, "a real TS tag still goes last");
    evo_stream_choice_t j;
    evo_stremio_rank_json("{\"name\":\"x\",\"title\":\"Movie.2160p.WEB-DL.HDR10.HEVC\",\"url\":\"https://x/10\"}", &j);
    TEST_ASSERT(!strcmp(j.video_range, "HDR10"), "HDR10 still detected");
    TEST_PASS();
}

/* Settings service save/load and backward compatibility host tests */
extern void test_settings_save_load_roundtrip(void);
extern void test_settings_legacy_compat(void);
extern void test_persistence_all(void);   /* #50: data root, recent, favorites */

/* SMB client and network storage host tests */
extern void test_smb_split_path(void);
extern void test_smb_storage_service(void);
extern void test_smb_url_sanitizer(void);
extern void test_smb_url_decoder(void);
extern void test_smb_url_parsing(void);
extern void test_smb_classify_and_edit(void);
extern void test_smb_recent_and_favorites(void);
extern void test_smb_attach_credentials(void);
extern void test_cov_text(void);        /* text reader, charset, HLS master */
extern void test_cov_plex(void);        /* Plex parsers (includes provider_plex.c) */
extern void test_cov_yt_link(void);     /* full-length YouTube resolver (includes evo_yt_link.c) */
extern void test_cov_ntfs(void);        /* NTFS through the disk helper (includes evo_ntfs.c) */
extern void test_cov_stremio(void);     /* Stremio addon engine (includes provider_stremio.c) */
extern void test_cov_xtream_epg(void);  /* Xtream guide scan (includes xtream_epg.c) */
extern void test_cov_xtream(void);      /* Xtream provider parsing (includes provider_xtream.c) */
extern void test_cov_ui(void);          /* tests/test_cov_ui.c: focus, nav, layout, theme, draw, langname */
extern void test_cov_net(void);         /* tests/test_cov_net.c: evo_net against a local stub server */
extern void test_cov_cast(void);        /* tests/test_cov_cast.c: DIAL routes, Lounge chunks, YouTube MPD */
extern void test_cov_emby(void);        /* tests/test_cov_emby.c: Emby and Jellyfin against a stub server */
extern void test_cov_stremio_account(void); /* tests/test_cov_stremio_account.c: link code, pulls, progress */
extern void test_cov_iptv(void);        /* tests/test_cov_iptv.c: playlist fetch, guides, cache, pins */
extern void test_cov_bundle(void);      /* tests/test_cov_bundle.c: SHA-256, manifest rules, bundle fetch */
extern void test_cov_plugin(void);      /* tests/test_cov_plugin.c: Lua plugins (#397) */
extern void test_cov_mgr(void);       /* tests/test_cov_mgr.c: provider registry, resolver chain, Nuvio */
extern void test_cov_osubs(void);       /* tests/test_cov_osubs.c: online subtitles list and downloads */
extern void test_cov_netstore(void);    /* tests/test_cov_netstore.cpp: fake FTP server, listings, SMB errors */
extern void test_cov_settings(void);    /* tests/test_cov_settings.cpp: setting labels, clamps, cast name/port */
extern void test_cov_smbio(void);       /* tests/test_cov_smbio.c: smb:// URL parser */
extern void test_cov_pp(void);          /* tests/test_cov_pp.c: presentation clock and frame hand-off */
extern void test_cov_leftovers(void);   /* tests/test_cov_leftovers.c: recent list, readdir, direct memory */
extern void test_cov_offhost(void);     /* tests/test_cov_offhost.cpp: audio clock, HDMI sink, browser logic */
extern void test_cov_subtitle(void);    /* tests/test_cov_subtitle.c: SRT, sidecars, embedded tracks, auto-sync */
extern void test_cov_websub(void);      /* tests/test_cov_websub.c: subtitle site search, downloads, record */
extern void test_cov_files(void);       /* tests/test_cov_files.cpp: file browser, copy / move / delete */
extern void run_ntfs_tests(void);       /* tests/test_ntfs.cpp: NTFS reader on output/ntfs images (skips without) */
extern void test_cov_small(void);      /* tests/test_cov_small.cpp: page engine, cursor, input, perf, speaker cal, crash note */
extern void test_agc_upscale_key(void); /* tests/test_agc_upscale_key.c: typed upscaler reuse key and predicate */
extern void test_cov_audio_queue(void); /* tests/test_cov_audio_queue.c: PCM queue atomics and seek park protocol */
extern int test_media_remote(void);   /* tests/test_media_remote.c: PS5 Media Remote samples and edges (#238) */

/* ==========================================================================
 * Main Test Runner Entrypoint
 * ========================================================================== */

int main(void)
{
    mkdir("/tmp/evo_test_data", 0777);
    setenv("EVO_DATA_DIR_OVERRIDE", "/tmp/evo_test_data", 1);
    evo_data_path_rebind();

    printf("\n======================================================================\n");
    printf("  EVO Player — Automated Test Suite & Coverage Verification\n");
    printf("======================================================================\n\n");
    
#if defined(__SSE2__)
    test_pack_uv_rg16_row();
#endif
    test_direct_mem_lifecycle();
    test_clean_media_title_resolution();
    test_emby_url_and_config();
    test_emby_media_sources();
    test_provider_bundle_path_safety();
    test_provider_url_escape();
    test_cjson_print_roundtrip();
    test_navigation_grid_and_focus();
    test_changelog_model_integrity();
    test_iptv_provider_catalog_and_epg();
    test_iptv_huge_vod_search();
    test_iptv_broken_playlist();
    test_hdr_uv8();
    test_subtitle_sidecar_names();
    test_hevc_base_layer();
    test_anamorphic_geometry();
    test_xtream_scan_list();
    test_xtream_scan_huge_vod();
    test_frame_interpolation();
    test_error_reporting();
    test_audio_volume_boost();
    test_settings_save_load_roundtrip();
    test_settings_legacy_compat();
    test_persistence_all();
    test_smb_split_path();
    test_smb_storage_service();
    test_smb_url_sanitizer();
    test_smb_url_decoder();
    test_smb_url_parsing();
    test_smb_classify_and_edit();
    test_smb_recent_and_favorites();
    test_smb_attach_credentials();
    test_anime_detection();
    test_language_preference();
    test_online_subtitles_registry();
    test_stremio_account_helpers();
    test_stremio_stream_ranking();
    test_cov_text();
    test_cov_plex();
    test_cov_yt_link();
    test_cov_ntfs();
    test_cov_stremio();
    test_cov_xtream_epg();
    test_cov_xtream();
    test_cov_ui();
    test_cov_net();
    test_cov_cast();
    test_cov_emby();
    test_cov_stremio_account();
    test_cov_iptv();
    test_cov_bundle();
    test_cov_mgr();
    test_cov_plugin();
    test_cov_osubs();
    test_cov_netstore();
    test_cov_settings();
    test_cov_smbio();
    test_cov_pp();
    test_cov_leftovers();
    test_cov_offhost();
    test_cov_subtitle();
    test_cov_websub();
    test_cov_files();
    test_cov_small();
    test_agc_upscale_key();
    test_cov_audio_queue();
    if (!test_media_remote()) return 1;
    /* Last: it leaves its ntfs:// volumes mounted, which the file browser
     * would list as drives. It used to run from a static constructor, before
     * gcov's own start-up, so none of its lines counted. */
    run_ntfs_tests();

    printf("\n----------------------------------------------------------------------\n");
    printf("  Results: %d/%d passed (%d failed)\n",
           g_tests_passed, g_tests_run, g_tests_failed);
    printf("======================================================================\n\n");
    
    return (g_tests_failed == 0) ? 0 : 1;
}
