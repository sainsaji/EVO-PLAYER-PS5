/*
 * tests/test_cov_text.cpp - pure text helpers: the text reader (load, fold,
 * wrap, scroll), subtitle charset detection (evo_charset.c) and the HLS master
 * playlist parser and URL joiner (evo_hls_variants.c). No network, no console.
 */

#include "evo_textreader.h"
#include "evo_charset.h"
#include "evo_hls_variants.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

extern "C" {
    extern int g_tests_run;
    extern int g_tests_passed;
    extern int g_tests_failed;
}

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

namespace {

std::string write_tmp(const char *name, const void *data, size_t n)
{
    std::string path = std::string("/tmp/evo_cov_") + name;
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) return "";
    if (n) fwrite(data, 1, n, f);
    fclose(f);
    return path;
}

/* Every glyph is 10 px wide, whatever the face. */
int measure10(const char *, int len, int) { return len * 10; }

std::string line_str(const evo_text_doc &d, int i)
{
    return std::string(d.lines[i].begin, (size_t)d.lines[i].len);
}

/* ---- text reader -------------------------------------------------------- */

void text_reader_load_and_fold()
{
    TEST_START("Text reader: load, fold UTF-8, CRLF, tabs, title");
    const char body[] =
        "Hello \xE2\x80\x9Cworld\xE2\x80\x9D\r\n"     /* curly quotes, CRLF */
        "caf\xC3\xA9 \xE2\x80\x94 done\xE2\x80\xA6\r"  /* e-acute, em dash, ellipsis, bare CR */
        "\ta\xC2\xA9\n"                               /* tab, (C) */
        "bad\xFF";                                    /* invalid byte */
    std::string p = write_tmp("fold.txt", body, sizeof body - 1);
    evo_text_doc d;
    TEST_ASSERT(evo_text_load(&d, p.c_str()) == EVO_TEXT_OK, "load");
    TEST_ASSERT(strcmp(d.title, "evo_cov_fold.txt") == 0, "title from path");
    TEST_ASSERT(d.truncated == 0 && d.file_bytes == sizeof body - 1, "size");
    std::string buf(d.buf, d.buf_len);
    TEST_ASSERT(buf == "Hello \"world\"\ncafe - done...\n    a(C)\nbad.", "folded text");
    TEST_ASSERT(d.source_lines == 4, "source lines");
    TEST_ASSERT(evo_text_is_empty(&d), "empty until wrapped");
    evo_text_free(&d);
    evo_text_free(&d);   /* twice is safe */
    TEST_ASSERT(d.buf == NULL && d.lines == NULL, "freed");
    TEST_PASS();
}

void text_reader_all_tabs()
{
    TEST_START("Text reader: a file of tabs fits the buffer");
    std::string tabs(4096, '\t');
    std::string p = write_tmp("tabs.txt", tabs.data(), tabs.size());
    evo_text_doc d;
    TEST_ASSERT(evo_text_load(&d, p.c_str()) == EVO_TEXT_OK, "load");
    TEST_ASSERT(std::string(d.buf, d.buf_len) == std::string(4096 * 4, ' '), "four spaces each");
    evo_text_free(&d);
    TEST_PASS();
}

void text_reader_errors()
{
    TEST_START("Text reader: missing, empty, binary, NULL");
    evo_text_doc d;
    TEST_ASSERT(evo_text_load(NULL, "/tmp/x") == EVO_TEXT_ERR_OPEN, "null doc");
    TEST_ASSERT(evo_text_load(&d, NULL) == EVO_TEXT_ERR_OPEN, "null path");
    TEST_ASSERT(evo_text_load(&d, "/tmp/evo_cov_does_not_exist.txt") == EVO_TEXT_ERR_OPEN, "missing");
    TEST_ASSERT(d.status == EVO_TEXT_ERR_OPEN, "status kept");
    std::string e = write_tmp("empty.txt", "", 0);
    TEST_ASSERT(evo_text_load(&d, e.c_str()) == EVO_TEXT_ERR_EMPTY, "empty");
    const unsigned char elf[] = {0x7F, 'E', 'L', 'F', 0, 0, 1, 2};
    std::string b = write_tmp("bin.txt", elf, sizeof elf);
    TEST_ASSERT(evo_text_load(&d, b.c_str()) == EVO_TEXT_ERR_BINARY, "binary");
    const char bom[] = "\xEF\xBB\xBF";            /* only a BOM: folds to nothing */
    std::string o = write_tmp("bom.txt", bom, 3);
    TEST_ASSERT(evo_text_load(&d, o.c_str()) == EVO_TEXT_ERR_EMPTY, "bom only");
    TEST_ASSERT(evo_text_is_empty(NULL), "null is empty");
    evo_text_free(NULL);
    TEST_PASS();
}

void text_reader_wrap_and_scroll()
{
    TEST_START("Text reader: word/char wrap, keep place, scroll");
    const char body[] = "one two three four\n\nabcdefghijklmnop\nend";
    std::string p = write_tmp("wrap.txt", body, sizeof body - 1);
    evo_text_doc d;
    TEST_ASSERT(evo_text_load(&d, p.c_str()) == EVO_TEXT_OK, "load");

    evo_text_wrap(&d, 8, measure10);                 /* below 16 px: ignored */
    TEST_ASSERT(d.line_count == 0, "tiny width ignored");
    evo_text_wrap(&d, 80, NULL);                     /* no measure: ignored */
    TEST_ASSERT(d.line_count == 0, "null measure ignored");

    evo_text_wrap(&d, 80, measure10);                /* 8 glyphs per row */
    TEST_ASSERT(d.line_count == 7, "line count at 80px");
    TEST_ASSERT(line_str(d, 0) == "one two", "word break 0");
    TEST_ASSERT(line_str(d, 1) == "three", "word break 1");
    TEST_ASSERT(line_str(d, 2) == "four", "word break 2");
    TEST_ASSERT(d.lines[3].len == 0 && d.lines[3].source_line == 2, "blank line");
    TEST_ASSERT(line_str(d, 4) == "abcdefgh" && line_str(d, 5) == "ijklmnop", "char break");
    TEST_ASSERT(line_str(d, 6) == "end" && d.lines[6].source_line == 4, "last line");
    TEST_ASSERT(!evo_text_is_empty(&d), "not empty");

    int before = d.line_count;
    evo_text_wrap(&d, 80, measure10);                /* same width/face: no-op */
    TEST_ASSERT(d.line_count == before, "cached");

    /* Scroll clamps to [0, line_count - visible]. */
    evo_text_scroll(&d, 100, 3);
    TEST_ASSERT(d.top == 4, "clamped bottom");
    TEST_ASSERT(evo_text_progress(&d, 3) == 1.0, "progress at end");
    evo_text_scroll(&d, -100, 3);
    TEST_ASSERT(d.top == 0 && evo_text_progress(&d, 3) == 0.0, "clamped top");
    evo_text_seek_fraction(&d, 0.5, 3);
    TEST_ASSERT(d.top == 2, "seek half");
    evo_text_seek_fraction(&d, 7.0, 3);
    TEST_ASSERT(d.top == 4, "seek past end");
    evo_text_seek_fraction(&d, -1.0, 3);
    TEST_ASSERT(d.top == 0, "seek before start");
    TEST_ASSERT(evo_text_progress(&d, 50) == 1.0, "all fits");

    /* Re-wrap wider with the view on "abcdefgh": the top stays on that text. */
    d.top = 4;
    evo_text_wrap(&d, 200, measure10);
    TEST_ASSERT(d.line_count == 4, "wider wrap");
    TEST_ASSERT(line_str(d, d.top) == "abcdefghijklmnop", "top kept");

    evo_text_free(&d);
    evo_text_scroll(&d, 1, 1);                       /* empty doc: no-ops */
    evo_text_seek_fraction(&d, 0.5, 1);
    TEST_ASSERT(evo_text_progress(&d, 1) == 0.0, "empty progress");
    evo_text_scroll(NULL, 1, 1);
    evo_text_seek_fraction(NULL, 0.5, 1);
    TEST_ASSERT(evo_text_progress(NULL, 1) == 0.0, "null progress");
    TEST_PASS();
}

void text_reader_truncates_big_file()
{
    TEST_START("Text reader: file over the cap is truncated");
    size_t n = EVO_TEXT_MAX_BYTES + 100;
    std::string big(n, 'x');
    for (size_t i = 79; i < n; i += 80) big[i] = '\n';
    std::string p = write_tmp("big.txt", big.data(), n);
    evo_text_doc d;
    TEST_ASSERT(evo_text_load(&d, p.c_str()) == EVO_TEXT_OK, "load");
    TEST_ASSERT(d.truncated == 1, "truncated");
    TEST_ASSERT(d.file_bytes == n, "true size");
    TEST_ASSERT(d.buf_len == EVO_TEXT_MAX_BYTES, "capped");
    evo_text_free(&d);
    TEST_PASS();
}

/* ---- charset ------------------------------------------------------------ */

std::string conv(const char *data, size_t n, const char *path, const char **name)
{
    char *s = evo_charset_to_utf8((const unsigned char *)data, n, path, name);
    std::string r = s ? s : "<null>";
    free(s);
    return r;
}

void charset_unicode_forms()
{
    TEST_START("Charset: UTF-8, BOMs, UTF-16 with and without BOM");
    const char *name = NULL;
    TEST_ASSERT(conv("plain", 5, NULL, &name) == "plain" && strcmp(name, "UTF-8") == 0, "ascii");
    TEST_ASSERT(conv("\xEF\xBB\xBF" "caf\xC3\xA9", 8, NULL, &name) == "caf\xC3\xA9", "utf8 bom");
    TEST_ASSERT(strcmp(name, "UTF-8") == 0, "utf8 bom name");
    TEST_ASSERT(conv("\xFF\xFEH\0i\0", 6, NULL, &name) == "Hi" && strcmp(name, "UTF-16LE") == 0, "le bom");
    TEST_ASSERT(conv("\xFE\xFF\0H\0i", 6, NULL, &name) == "Hi" && strcmp(name, "UTF-16BE") == 0, "be bom");
    TEST_ASSERT(conv("A\0B\0C\0D\0", 8, NULL, &name) == "ABCD" && strcmp(name, "UTF-16LE") == 0, "le no bom");
    TEST_ASSERT(conv("\0A\0B\0C\0D", 8, NULL, &name) == "ABCD" && strcmp(name, "UTF-16BE") == 0, "be no bom");
    /* U+00E9 and a surrogate pair (U+1F600) in UTF-16LE. */
    TEST_ASSERT(conv("\xFF\xFE\xE9\x00\x3D\xD8\x00\xDE", 8, NULL, &name) ==
                "\xC3\xA9\xF0\x9F\x98\x80", "le non-ascii");
    TEST_ASSERT(conv("", 0, NULL, NULL) == "", "empty");
    TEST_PASS();
}

void charset_code_pages()
{
    TEST_START("Charset: code page from path, from bytes");
    const char *name = NULL;
    /* "Privet" in windows-1251, named .ru.srt. */
    const char ru[] = "\xCF\xF0\xE8\xE2\xE5\xF2";
    TEST_ASSERT(conv(ru, 6, "/m/Movie.en.ru.srt", &name) ==
                "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82", "1251 text");
    TEST_ASSERT(strcmp(name, "windows-1251") == 0, "1251 name");
    /* Greek "alpha beta" in 1253 with a greek token. */
    conv("\xE1\xE2\xE3 \xE4\xE5", 6, "Film_greek.srt", &name);
    TEST_ASSERT(strcmp(name, "windows-1253") == 0, "1253 from token");
    /* Hebrew via [heb]. */
    conv("\xF9\xEC\xE5\xED", 4, "Show [heb].srt", &name);
    TEST_ASSERT(strcmp(name, "windows-1255") == 0, "1255 from token");
    /* GBK "zhong wen zi mu ce shi" named .chs. */
    const char gbk[] = "\xD6\xD0\xCE\xC4\xD7\xD6\xC4\xBB\xB2\xE2\xCA\xD4";
    TEST_ASSERT(conv(gbk, 12, "Movie.chs.srt", &name) ==
                "\xE4\xB8\xAD\xE6\x96\x87\xE5\xAD\x97\xE5\xB9\x95\xE6\xB5\x8B\xE8\xAF\x95", "gbk text");
    TEST_ASSERT(strcmp(name, "GBK") == 0, "gbk name");
    /* A DBCS name that lies about two bytes falls back to the byte guess. */
    conv("\xE9t\xE9", 3, "Movie.jpn.srt", &name);
    TEST_ASSERT(strcmp(name, "Shift-JIS") != 0, "lying name ignored");
    /* Latin-1-ish text with no hint still converts to valid UTF-8. */
    static const char latin[] = "Caf\xE9 cr\xE8me br\xFBl\xE9" "e";
    std::string s = conv(latin, sizeof latin - 1, NULL, &name);
    TEST_ASSERT(s.find("Caf") == 0 && s.size() > 18, "single byte guess");
    TEST_PASS();
}

void charset_damaged_utf8()
{
    TEST_START("Charset: UTF-8 with a stray byte stays UTF-8");
    const char *name = NULL;
    std::string good;
    for (int i = 0; i < 5; ++i) good += "citt\xC3\xA0 ";
    std::string s = good + "L\x92" "amico";
    TEST_ASSERT(conv(s.data(), s.size(), "Movie.it.srt", &name) ==
                good + "L\xEF\xBF\xBD" "amico", "stray byte replaced");
    TEST_ASSERT(strcmp(name, "UTF-8") == 0, "stray byte name");
    s = good + "\xC3";                              /* cut inside a character */
    TEST_ASSERT(conv(s.data(), s.size(), "Movie.ru.srt", &name) == good + "\xEF\xBF\xBD", "cut end");
    /* Too much damage for so little UTF-8: still a legacy file. */
    s = "\xC3\xA0 \xE8 \xE9";
    conv(s.data(), s.size(), "Movie.ru.srt", &name);
    TEST_ASSERT(strcmp(name, "windows-1251") == 0, "legacy kept");
    TEST_PASS();
}

void charset_western_token_after_title()
{
    TEST_START("Charset: a title word is not the language");
    const char *name = NULL;
    /* "Perche non e cosi?" with accents, in windows-1252. */
    static const char it[] = "Perch\xE9 non \xE8 cos\xEC?";
    static const char *const western[] = {
        "There.Will.Be.Blood.2007.it.srt", "He.Got.Game.1998.ita.srt",
        "Et.Dieu.crea.la.femme.fr.srt", "Movie.2024.HR.WEB.en.srt",
    };
    for (const char *path : western) {
        TEST_ASSERT(conv(it, sizeof it - 1, path, &name) ==
                    "Perch\xC3\xA9 non \xC3\xA8 cos\xC3\xAC?", path);
        TEST_ASSERT(strcmp(name, "windows-1252") == 0, path);
    }
    /* Every other language keeps its code page, also after a Western word. */
    static const struct { const char *path, *want; } kept[] = {
        {"No.Man.ru.srt", "windows-1251"}, {"No.Man.el.srt", "windows-1253"},
        {"No.Man.he.srt", "windows-1255"}, {"No.Man.ar.srt", "windows-1256"},
        {"No.Man.tr.srt", "windows-1254"}, {"No.Man.pl.srt", "windows-1250"},
        {"No.Man.lt.srt", "windows-1257"}, {"Movie.en.hu.srt", "windows-1250"},
        {"Movie.tr.en.srt", "windows-1254"},
    };
    for (const auto &k : kept) {
        conv(it, sizeof it - 1, k.path, &name);
        TEST_ASSERT(strcmp(name, k.want) == 0, k.path);
    }
    /* A Western word does not overrule Cyrillic bytes ("Privet, kak dela"). */
    static const char ru[] = "\xCF\xF0\xE8\xE2\xE5\xF2, \xEA\xE0\xEA \xE4\xE5\xEB\xE0";
    conv(ru, sizeof ru - 1, "Dr.No.srt", &name);
    TEST_ASSERT(strcmp(name, "windows-1251") == 0, "bytes decide");
    /* "chs" is checked against the bytes, so a second language keeps it. */
    conv("\xD6\xD0\xCE\xC4\xD7\xD6\xC4\xBB\xB2\xE2\xCA\xD4", 12, "Movie.chs.WEB.eng.srt", &name);
    TEST_ASSERT(strcmp(name, "GBK") == 0, "two-byte hint kept");
    TEST_PASS();
}

void charset_dbcs_guess()
{
    TEST_START("Charset: two-byte code page from bytes alone");
    const char *name = NULL;
    /* The same subtitle line in each code page, no hint in the name. */
    static const char sjis[] =
        "\x82\xB1\x82\xEA\x82\xCD\x93\xFA\x96{\x8C\xEA\x82\xCC\x8E\x9A\x96\x8B\x82\xC5\x82\xB7\x81" "B"
        "\x82\xA0\x82\xE8\x82\xAA\x82\xC6\x82\xA4\x82\xB2\x82\xB4\x82\xA2\x82\xDC\x82\xB5\x82\xBD\x81" "B";
    static const char euckr[] =
        "\xC7\xD1\xB1\xB9\xBE\xEE \xC0\xDA\xB8\xB7 \xC5\xD7\xBD\xBA\xC6\xAE\xC0\xD4\xB4\xCF\xB4\xD9. "
        "\xB0\xA8\xBB\xE7\xC7\xD5\xB4\xCF\xB4\xD9.";
    static const char big5[] =
        "\xA7\xDA\xAD\xCC\xBB\xA1\xA4\xB0\xBB\xF2 \xAE\xC9\xAD\xD4\xC1\xD9\xA8\xD3 "
        "\xA7\xDA\xAD\xCC\xBB\xA1\xA4\xB0\xBB\xF2 \xAE\xC9\xAD\xD4\xC1\xD9\xA8\xD3";
    static const char gbk[] =
        "\xD5\xE2\xCA\xC7\xBC\xF2\xCC\xE5\xD6\xD0\xCE\xC4\xD7\xD6\xC4\xBB\xB2\xE2\xCA\xD4\xA3\xAC"
        "\xD0\xBB\xD0\xBB\xB9\xDB\xBF\xB4\xA1\xA3";
    /* "kore wa nihongo" */
    TEST_ASSERT(conv(sjis, sizeof sjis - 1, NULL, &name).rfind("\xE3\x81\x93\xE3\x82\x8C", 0) == 0, "sjis text");
    TEST_ASSERT(strcmp(name, "Shift-JIS") == 0, "sjis guessed");
    /* "hanguk" */
    TEST_ASSERT(conv(euckr, sizeof euckr - 1, NULL, &name).rfind("\xED\x95\x9C\xEA\xB5\xAD", 0) == 0, "euc-kr text");
    TEST_ASSERT(strcmp(name, "EUC-KR") == 0, "euc-kr guessed");
    /* "wo men" (traditional) */
    TEST_ASSERT(conv(big5, sizeof big5 - 1, NULL, &name).rfind("\xE6\x88\x91\xE5\x80\x91", 0) == 0, "big5 text");
    TEST_ASSERT(strcmp(name, "Big5") == 0, "big5 guessed");
    /* "zhe shi" (simplified) */
    TEST_ASSERT(conv(gbk, sizeof gbk - 1, NULL, &name).rfind("\xE8\xBF\x99\xE6\x98\xAF", 0) == 0, "gbk text");
    TEST_ASSERT(strcmp(name, "GBK") == 0, "gbk guessed");
    TEST_PASS();
}

/* ---- HLS ---------------------------------------------------------------- */

std::string join(const char *base, const char *ref)
{
    char out[512];
    if (evo_hls_join_url(base, ref, out, sizeof out) != 0) return "<err>";
    return out;
}

void hls_join_url()
{
    TEST_START("HLS: RFC 3986 URL join");
    const char *b = "http://h.tv:8080/live/ch/master.m3u8?tok=1";
    TEST_ASSERT(join(b, "https://cdn/x.m3u8") == "https://cdn/x.m3u8", "absolute");
    TEST_ASSERT(join(b, "//cdn/x.m3u8") == "http://cdn/x.m3u8", "scheme-relative");
    TEST_ASSERT(join(b, "/root/x.m3u8") == "http://h.tv:8080/root/x.m3u8", "root-relative");
    TEST_ASSERT(join(b, "720/x.m3u8") == "http://h.tv:8080/live/ch/720/x.m3u8", "dir-relative");
    TEST_ASSERT(join(b, "../other/x.m3u8") == "http://h.tv:8080/live/other/x.m3u8", "dot-dot");
    TEST_ASSERT(join(b, "./a/./b.m3u8") == "http://h.tv:8080/live/ch/a/b.m3u8", "dot");
    TEST_ASSERT(join(b, "?tok=2") == "http://h.tv:8080/live/ch/master.m3u8?tok=2", "query only");
    TEST_ASSERT(join("http://h.tv", "x.m3u8") == "http://h.tv/x.m3u8", "base without path");
    TEST_ASSERT(join("not a url", "x.m3u8") == "<err>", "bad base");
    char tiny[8];
    TEST_ASSERT(evo_hls_join_url(b, "720/x.m3u8", tiny, sizeof tiny) != 0, "too small");
    TEST_PASS();
}

void hls_parse_master()
{
    TEST_START("HLS: master playlist variants, order, labels");
    const char *m =
        "#EXTM3U\n"
        "#EXT-X-VERSION:6\n"
        "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"a\",NAME=\"en\",URI=\"audio.m3u8\"\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=800000,RESOLUTION=640x360,CODECS=\"avc1.4d401e,mp4a.40.2\"\n"
        "360/index.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=5000000,RESOLUTION=1920x1080,CODECS=\"hvc1.2.4.L123,ec-3\"\r\n"
        "1080/index.m3u8\r\n"
        "#EXT-X-I-FRAME-STREAM-INF:BANDWIDTH=100000,URI=\"iframe.m3u8\"\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=64000,CODECS=\"mp4a.40.2\"\n"
        "audio_only.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=2400000\n"
        "https://cdn.example/x.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=800000,RESOLUTION=640x360\n"
        "360/index.m3u8\n";                          /* duplicate URL: dropped */
    evo_stream_choice_t c[EVO_HLS_MAX_VARIANTS];
    int n = evo_hls_parse_master(m, strlen(m), "http://h.tv/live/master.m3u8", c, EVO_HLS_MAX_VARIANTS);
    TEST_ASSERT(n == 4, "count");
    TEST_ASSERT(strcmp(c[0].label, "1080p") == 0 && c[0].height == 1080 && c[0].width == 1920, "best first");
    TEST_ASSERT(strcmp(c[0].url, "http://h.tv/live/1080/index.m3u8") == 0, "resolved url");
    TEST_ASSERT(strcmp(c[0].video_codec, "hevc") == 0 && strcmp(c[0].audio_codec, "eac3") == 0, "codecs");
    TEST_ASSERT(strcmp(c[0].container, "hls") == 0, "container");
    TEST_ASSERT(strcmp(c[1].label, "360p") == 0 && strcmp(c[1].video_codec, "h264") == 0, "second");
    TEST_ASSERT(strcmp(c[2].label, "2.4 Mbps") == 0, "bitrate label");
    TEST_ASSERT(strcmp(c[3].label, "Audio only") == 0 && strcmp(c[3].audio_codec, "aac") == 0, "audio last");

    TEST_ASSERT(evo_hls_parse_master(m, strlen(m), "http://h.tv/m.m3u8", c, 2) == 2, "max respected");

    const char *media = "#EXTM3U\n#EXTINF:6.0,\nseg1.ts\n#EXTINF:6.0,\nseg2.ts\n";
    TEST_ASSERT(evo_hls_parse_master(media, strlen(media), "http://h.tv/m.m3u8", c, 6) == 0, "media playlist");
    TEST_ASSERT(evo_hls_parse_master("", 0, "http://h.tv/m.m3u8", c, 6) == 0, "empty");
    TEST_PASS();
}

void hls_parse_master_codecs()
{
    TEST_START("HLS: codecs, bitrate labels, a full list");
    const char *m =
        "#EXTM3U\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=300000,CODECS=\"vp9,opus\"\n"
        "a.m3u8\n"
        "#EXT-X-STREAM-INF:AVERAGE-BANDWIDTH=450000,CODECS=\"vp09.00.10.08,ac-3\"\n"
        "b.m3u8\n"
        "#EXT-X-STREAM-INF:PROGRAM-ID=1\n"
        "c.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=9000000,RESOLUTION=3840x2160,CODECS=\"av01.0.12M.10,opus\"\n"
        "d.m3u8\n";
    evo_stream_choice_t c[EVO_HLS_MAX_VARIANTS];
    int n = evo_hls_parse_master(m, strlen(m), "http://h.tv/m.m3u8", c, EVO_HLS_MAX_VARIANTS);
    TEST_ASSERT(n == 4, "count");
    TEST_ASSERT(strcmp(c[0].label, "2160p") == 0 && strcmp(c[0].video_codec, "av1") == 0 &&
                strcmp(c[0].audio_codec, "opus") == 0, "av1 best");
    bool kbps300 = false, kbps450 = false, stream = false;
    for (int i = 0; i < n; ++i) {
        if (!strcmp(c[i].label, "300 kbps") && !strcmp(c[i].video_codec, "vp9")) kbps300 = true;
        if (!strcmp(c[i].label, "450 kbps") && !strcmp(c[i].audio_codec, "ac3")) kbps450 = true;
        if (!strncmp(c[i].label, "Stream ", 7)) stream = true;
    }
    TEST_ASSERT(kbps300 && kbps450 && stream, "kbps and fallback labels");

    /* A list of two: the 4K entry, last in the file, still takes the top. */
    TEST_ASSERT(evo_hls_parse_master(m, strlen(m), "http://h.tv/m.m3u8", c, 2) == 2 &&
                strcmp(c[0].label, "2160p") == 0, "better entry displaces a full list");
    TEST_PASS();
}

} // namespace

extern "C" void test_cov_text(void)
{
    text_reader_load_and_fold();
    text_reader_all_tabs();
    text_reader_errors();
    text_reader_wrap_and_scroll();
    text_reader_truncates_big_file();
    charset_unicode_forms();
    charset_code_pages();
    charset_damaged_utf8();
    charset_western_token_after_title();
    charset_dbcs_guess();
    hls_join_url();
    hls_parse_master();
    hls_parse_master_codecs();
}
