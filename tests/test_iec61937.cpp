/*
 * tests/test_iec61937.cpp - the passthrough packer keeps going after a damaged
 * frame (#252). Streams are built here frame by frame (AC-3, E-AC-3, DTS core,
 * TrueHD access units); one frame is damaged, and the packer must drop it and
 * go on sending the frames after it, instead of waiting forever.
 */

#include "evo/audio/iec61937.hpp"

#include <cstdio>
#include <cstdint>
#include <vector>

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

using Bytes = std::vector<uint8_t>;

struct Bits {
    Bytes v;
    int n = 0;
    void put(uint32_t val, int bits) {
        for (int i = bits - 1; i >= 0; i--, n++) {
            if ((n & 7) == 0) v.push_back(0);
            v.back() |= ((val >> i) & 1u) << (7 - (n & 7));
        }
    }
};

/* Filler that holds no sync word of any codec. */
void fill(Bytes *f, size_t size) { while (f->size() < size) f->push_back(0x55); }

/* AC-3, 48 kHz, frmsizecod 8: 128 words = 256 bytes. */
Bytes ac3_frame() {
    Bytes f = {0x0B, 0x77, 0, 0, 0x08, 8 << 3};
    fill(&f, 256);
    return f;
}

/* E-AC-3 independent frame, 1 block, 48 kHz, `size` bytes. */
Bytes eac3_frame(size_t size) {
    const unsigned frmsiz = static_cast<unsigned>(size / 2 - 1);
    Bytes f = {0x0B, 0x77, static_cast<uint8_t>(frmsiz >> 8), static_cast<uint8_t>(frmsiz & 0xFF),
               2 << 1, 16 << 3};
    fill(&f, size);
    return f;
}

/* DTS core frame, 512 samples, 48 kHz 5.1, `size` bytes. `lfe` 3 is reserved. */
Bytes dts_frame(size_t size, unsigned lfe = 1) {
    Bits b;
    b.put(0x7FFE8001, 32);
    b.put(1, 1); b.put(31, 5); b.put(0, 1); b.put(15, 7);
    b.put(static_cast<uint32_t>(size - 1), 14);
    b.put(9, 6); b.put(13, 4); b.put(15, 5); b.put(0, 1);
    b.put(0, 4); b.put(0, 5); b.put(lfe, 2); b.put(0, 1);
    b.put(0, 7); b.put(0, 3); b.put(0, 2); b.put(0, 4);
    Bytes f = b.v;
    fill(&f, size);
    return f;
}

/* TrueHD access unit of `size` bytes; `major` puts the major sync word in it. */
Bytes truehd_unit(size_t size, bool major) {
    const unsigned words = static_cast<unsigned>(size / 2);
    Bytes f = {static_cast<uint8_t>(0xF0 | (words >> 8)), static_cast<uint8_t>(words & 0xFF), 0, 0};
    if (major) { f.push_back(0xF8); f.push_back(0x72); f.push_back(0x6F); f.push_back(0xBA); }
    fill(&f, size);
    return f;
}

struct Result { int bursts = 0; int drops = 0; Bytes out; };

/* Runs the packer as evo_pt_push_packet does, on the whole stream at once. */
Result pack(pt::Codec codec, const Bytes &s) {
    pt::Packer p(codec);
    Result r;
    pt::Span<uint8_t> d(s);
    size_t cursor = 0;
    for (int guard = 0; guard < 100000; ++guard) {
        const char *err = nullptr;
        const size_t before = r.out.size();
        const size_t at = cursor;
        if (!p.next_burst(d, &cursor, &r.out, &err, false)) break;
        if (cursor <= at) break;                  /* no progress: a stall */
        if (r.out.size() > before) ++r.bursts;
        if (err) ++r.drops;
    }
    return r;
}

void append(Bytes *s, const Bytes &f) { s->insert(s->end(), f.begin(), f.end()); }

void test_ac3() {
    TEST_START("iec61937: AC-3 drops a damaged header, goes on");
    Bytes clean;
    for (int i = 0; i < 10; ++i) append(&clean, ac3_frame());
    Bytes bad = clean;
    bad[3 * 256 + 4] = 0xFF;                      /* reserved fscod 3 */
    const Result a = pack(pt::Codec::ac3, clean);
    const Result b = pack(pt::Codec::ac3, bad);
    TEST_ASSERT(a.bursts == 10 && a.drops == 0, "clean stream");
    TEST_ASSERT(b.bursts == 9 && b.drops >= 1, "one frame lost, the rest sent");
    TEST_PASS();
}

void test_eac3_size() {
    TEST_START("iec61937: E-AC-3 damaged frame size costs one burst");
    Bytes clean;
    for (int i = 0; i < 24; ++i) append(&clean, eac3_frame(200));
    Bytes bad = clean;
    bad[7 * 200 + 3] = 50;                        /* frame 7 claims 102 bytes */
    const Result a = pack(pt::Codec::eac3, clean);
    const Result b = pack(pt::Codec::eac3, bad);
    TEST_ASSERT(a.bursts == 4 && a.drops == 0, "clean stream: 4 bursts of 6 blocks");
    TEST_ASSERT(b.bursts == 3 && b.drops >= 1, "the damaged burst goes, the next ones are sent");
    TEST_PASS();
}

void test_dts() {
    TEST_START("iec61937: DTS drops a damaged header, goes on");
    Bytes clean, bad;
    for (int i = 0; i < 5; ++i) append(&clean, dts_frame(1006));
    for (int i = 0; i < 5; ++i) append(&bad, dts_frame(1006, i == 2 ? 3 : 1));
    const Result a = pack(pt::Codec::dts, clean);
    const Result b = pack(pt::Codec::dts, bad);
    TEST_ASSERT(a.bursts == 5 && a.drops == 0, "clean stream");
    TEST_ASSERT(a.out.size() == 5 * 2048, "512-sample bursts");
    TEST_ASSERT(b.bursts == 4 && b.drops >= 1, "one frame lost, the rest sent");
    TEST_PASS();
}

void test_dts_full_burst() {
    TEST_START("iec61937: a DTS frame that fills its burst has no preamble");
    Bytes s;
    for (int i = 0; i < 3; ++i) append(&s, dts_frame(2048));
    const Result r = pack(pt::Codec::dts, s);
    TEST_ASSERT(r.bursts == 3 && r.drops == 0, "sent, not refused");
    TEST_ASSERT(r.out.size() == 3 * 2048, "burst size");
    TEST_ASSERT(r.out[0] == 0xFE && r.out[1] == 0x7F && r.out[2] == 0x01 && r.out[3] == 0x80,
                "the frame itself, byte-swapped");
    TEST_PASS();
}

void test_truehd() {
    TEST_START("iec61937: TrueHD zero-length unit resyncs at major sync");
    Bytes clean;
    for (int i = 0; i < 72; ++i) append(&clean, truehd_unit(100, i % 8 == 0));
    Bytes bad = clean;
    bad[30 * 100] = 0xF0; bad[30 * 100 + 1] = 0x00;   /* unit 30: length 0 */
    const Result a = pack(pt::Codec::truehd, clean);
    const Result b = pack(pt::Codec::truehd, bad);
    TEST_ASSERT(a.bursts == 3 && a.drops == 0, "clean stream: 3 MAT frames");
    TEST_ASSERT(b.bursts == 2 && b.drops >= 1, "units 24-31 lost, from unit 32 on sent");
    TEST_PASS();
}

} // namespace

extern "C" void run_iec61937_tests(void)
{
    printf("\n[iec61937]\n");
    test_ac3();
    test_eac3_size();
    test_dts();
    test_dts_full_burst();
    test_truehd();
}

__attribute__((constructor)) static void auto_run_iec61937_tests(void)
{
    run_iec61937_tests();
}
