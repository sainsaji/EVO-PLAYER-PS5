// evo/audio/iec61937.cpp - IEC 61937 packing for AC-3, E-AC-3, DTS, and AAC.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "evo/audio/iec61937.hpp"
#include <algorithm>
#include <cstring>

namespace pt
{

namespace
{

constexpr std::uint16_t kPa = 0xF872;
constexpr std::uint16_t kPb = 0x4E1F;
// IEC 61937 data types
constexpr std::uint16_t kTypeAc3  = 0x01;
constexpr std::uint16_t kTypeDts1 = 0x0B; // 512 samples per frame
constexpr std::uint16_t kTypeDts2 = 0x0C; // 1024
constexpr std::uint16_t kTypeDts3 = 0x0D; // 2048
constexpr std::uint16_t kTypeEac3 = 0x15;
constexpr std::uint16_t kTypeAac  = 0x07; // MPEG-2/4 AAC, 1024 samples per frame
constexpr std::uint16_t kTypeTruehd = 0x16; // Dolby TrueHD, as MAT

// One MAT frame holds up to 24 TrueHD access units (40 samples each, so 20 ms)
// and goes out in a 61440-byte burst on the 768 kHz port.
constexpr std::size_t kMatFrameSize = 61424;
constexpr std::size_t kMatBurstBytes = 61440;
constexpr int kMatAccessUnits = 24;
constexpr std::uint8_t kMatStartCode[20] = {
    0x07, 0x9E, 0x00, 0x03, 0x84, 0x01, 0x01, 0x01, 0x80, 0x00,
    0x56, 0xA5, 0x3B, 0xF4, 0x81, 0x83, 0x49, 0x80, 0x77, 0xE0,
};
constexpr std::uint8_t kMatMiddleCode[12] = {
    0xC3, 0xC1, 0x42, 0x49, 0x3B, 0xFA, 0x82, 0x83, 0x49, 0x80, 0x77, 0xE0,
};
constexpr std::uint8_t kMatEndCode[16] = {
    0xC3, 0xC2, 0xC0, 0xC4, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x97, 0x11,
};

// AC-3 frame size in 16-bit words, by frmsizecod (0..37) and fscod (48, 44.1, 32 kHz).
constexpr std::uint16_t kAc3Words[38][3] = {
    {64, 69, 96},       {64, 70, 96},       {80, 87, 120},      {80, 88, 120},
    {96, 104, 144},     {96, 105, 144},     {112, 121, 168},    {112, 122, 168},
    {128, 139, 192},    {128, 140, 192},    {160, 174, 240},    {160, 175, 240},
    {192, 208, 288},    {192, 209, 288},    {224, 243, 336},    {224, 244, 336},
    {256, 278, 384},    {256, 279, 384},    {320, 348, 480},    {320, 349, 480},
    {384, 417, 576},    {384, 418, 576},    {448, 487, 672},    {448, 488, 672},
    {512, 557, 768},    {512, 558, 768},    {640, 696, 960},    {640, 697, 960},
    {768, 835, 1152},   {768, 836, 1152},   {896, 975, 1344},   {896, 976, 1344},
    {1024, 1114, 1536}, {1024, 1115, 1536}, {1152, 1253, 1728}, {1152, 1254, 1728},
    {1280, 1393, 1920}, {1280, 1394, 1920},
};

constexpr int kEac3Blocks[4] = {1, 2, 3, 6};

bool is_ac3_sync(Span<std::uint8_t> d, std::size_t at)
{
    return at + 6 <= d.size() && d[at] == 0x0B && d[at + 1] == 0x77;
}

bool is_dts_sync(Span<std::uint8_t> d, std::size_t at)
{
    return at + 10 <= d.size() && d[at] == 0x7F && d[at + 1] == 0xFE && d[at + 2] == 0x80 &&
           d[at + 3] == 0x01;
}

bool is_adts_sync(Span<std::uint8_t> d, std::size_t at)
{
    return at + 7 <= d.size() && d[at] == 0xFF && (d[at + 1] & 0xF6) == 0xF0;
}

bool is_sync_any(Codec codec, Span<std::uint8_t> d, std::size_t at)
{
    switch (codec)
    {
    case Codec::ac3:
    case Codec::eac3:
        return is_ac3_sync(d, at);
    case Codec::dts:
        return is_dts_sync(d, at);
    case Codec::aac:
        return is_adts_sync(d, at);
    case Codec::truehd:
        return true; // access units are packet-aligned: there is no sync word to find
    default:
        return false;
    }
}

// The DTS core header up to pcmr_code, with the CRC word if present.
constexpr std::size_t kDtsHeaderBytes = 16;

struct BitReader
{
    Span<std::uint8_t> d;
    std::size_t bit;
    unsigned get(int n)
    {
        unsigned v = 0;
        for (int i = 0; i < n; ++i, ++bit)
            v = (v << 1) | ((d[bit >> 3] >> (7 - (bit & 7))) & 1u);
        return v;
    }
};

// The checks of FFmpeg's ff_dca_parse_core_frame_header (libavcodec/dca.c).
bool dts_header_ok(Span<std::uint8_t> d, std::size_t at)
{
    static const bool kRate[16] = {false, true, true, true, false, false, true, true,
                                   true, false, false, true, true, true, false, false};
    static const bool kPcmRes[8] = {true, true, true, true, false, true, true, false};
    BitReader br{d, at * 8 + 32};
    br.get(1);                              // normal_frame
    if (br.get(5) + 1 != 32) return false;  // deficit samples
    const bool crc = br.get(1) != 0;
    if ((br.get(7) + 1) & 7) return false;  // PCM blocks: a whole number of subband blocks
    if (br.get(14) + 1 < 96) return false;  // frame size
    if (br.get(6) >= 10) return false;      // audio mode
    if (!kRate[br.get(4)]) return false;    // sample rate
    br.get(5);                              // bit rate
    if (br.get(1)) return false;            // reserved
    br.get(4);                              // drc, ts, aux, hdcd
    br.get(5);                              // ext audio type + present, sync_ssf
    if (br.get(2) == 3) return false;       // LFE flag
    br.get(1);                              // predictor history
    if (crc) br.get(16);
    br.get(7);                              // filter, encoder rev, copy history
    return kPcmRes[br.get(3)];              // source PCM resolution
}

// TrueHD has no sync word on every unit; the major sync word (F8 72 6F BA,
// right after the unit's 4 header bytes) starts a unit every few units.
std::size_t truehd_next_major_sync(Span<std::uint8_t> d, std::size_t from)
{
    for (std::size_t u = from; u + 8 <= d.size(); ++u)
        if (d[u + 4] == 0xF8 && d[u + 5] == 0x72 && d[u + 6] == 0x6F && d[u + 7] == 0xBA)
            return u;
    return static_cast<std::size_t>(-1);
}

} // namespace

const char *codec_name(Codec codec)
{
    switch (codec)
    {
    case Codec::ac3:
        return "Dolby Digital (AC-3)";
    case Codec::eac3:
        return "Dolby Digital Plus (E-AC-3)";
    case Codec::dts:
        return "DTS";
    case Codec::aac:
        return "AAC (ADTS)";
    case Codec::truehd:
        return "Dolby TrueHD";
    case Codec::unknown:
        break;
    }
    return "Unknown";
}

Codec detect(Span<std::uint8_t> data)
{
    if (is_ac3_sync(data, 0))
        return (data[5] >> 3) > 10 ? Codec::eac3 : Codec::ac3; // bsid 16 is E-AC-3
    if (is_dts_sync(data, 0))
        return Codec::dts;
    if (is_adts_sync(data, 0))
        return Codec::aac;
    return Codec::unknown;
}

Carrier carrier_for(Codec codec)
{
    // From sceAudioOutExOpen's own tables in libSceAudioOut (FW 12.70).
    switch (codec)
    {
    case Codec::ac3:
        return {0, 256, 48000};
    case Codec::dts:
        return {2, 256, 48000};
    case Codec::eac3:
        return {3, 1024, 192000};
    case Codec::aac:
        return {1, 256, 48000};
    case Codec::truehd:
        // sceAudioOutSysOpen mode 5: a 768 kHz port of 1024 S16 8-channel
        // frames; SysConfigureOutput mode 5 is MAT (the Blu-ray player's route).
        return {5, 1024, 768000, true, 16};
    case Codec::unknown:
        break;
    }
    return {};
}

Frame parse_frame(Codec codec, Span<std::uint8_t> d, std::size_t at)
{
    Frame f;
    f.offset = at;
    if (codec == Codec::ac3 || codec == Codec::eac3)
    {
        if (!is_ac3_sync(d, at))
            return f;
        const int bsid = d[at + 5] >> 3;
        if (bsid > 16)
        {
            f.bad = true;
            return f;
        }
        if (bsid <= 10)
        {
            const int fscod = d[at + 4] >> 6;
            const int frmsizecod = d[at + 4] & 0x3F;
            if (fscod > 2 || frmsizecod > 37)
            {
                f.bad = true;
                return f;
            }
            f.size = static_cast<std::size_t>(kAc3Words[frmsizecod][fscod]) * 2;
            f.samples = 1536;
            f.blocks = 6;
            f.bsmod = d[at + 5] & 7;
        }
        else
        {
            const int strmtyp = d[at + 2] >> 6;
            const int frmsiz = ((d[at + 2] & 7) << 8) | d[at + 3];
            const int fscod = d[at + 4] >> 6;
            const int numblkscod = (d[at + 4] >> 4) & 3; // fscod2 when fscod is 3
            if (strmtyp == 3 || (frmsiz + 1) * 2 < 7 || (fscod == 3 && numblkscod == 3))
            {
                f.bad = true;
                return f;
            }
            f.size = static_cast<std::size_t>(frmsiz + 1) * 2;
            f.blocks = fscod == 3 ? 6 : kEac3Blocks[numblkscod];
            f.samples = f.blocks * 256;
            f.dependent = strmtyp == 1;
        }
    }
    else if (codec == Codec::dts)
    {
        if (!is_dts_sync(d, at))
            return f;
        if (at + kDtsHeaderBytes > d.size())
            return f; // the header has not all arrived
        if (!dts_header_ok(d, at))
        {
            f.bad = true;
            return f;
        }
        const int nblks = ((d[at + 4] & 1) << 6) | (d[at + 5] >> 2);
        const int fsize = (((d[at + 5] & 3) << 12) | (d[at + 6] << 4) | (d[at + 7] >> 4)) + 1;
        f.samples = (nblks + 1) * 32;
        f.size = static_cast<std::size_t>(fsize);
    }
    else if (codec == Codec::aac)
    {
        if (!is_adts_sync(d, at))
            return f;
        const int length = ((d[at + 3] & 3) << 11) | (d[at + 4] << 3) | (d[at + 5] >> 5);
        if (length < 7)
        {
            f.bad = true; // shorter than its own header
            return f;
        }
        f.size = static_cast<std::size_t>(length);
        f.samples = ((d[at + 6] & 3) + 1) * 1024; // raw data blocks in the frame
    }
    else if (codec == Codec::truehd)
    {
        // An access unit starts with a 16-bit word: 4 check bits, then its
        // length in 16-bit words.
        if (at + 2 > d.size())
            return f;
        f.size = ((static_cast<std::size_t>(d[at] & 0x0F) << 8) | d[at + 1]) * 2;
        f.samples = 40;
        if (f.size < 4)
        {
            f.bad = true; // a unit is at least its length and timing words
            f.size = 0;
            return f;
        }
    }
    if (at + f.size > d.size())
        f.size = 0;
    return f;
}

void write_burst(std::uint16_t data_type, std::uint16_t length_code,
                 Span<std::uint8_t> payload, std::size_t burst_bytes,
                 std::vector<std::uint8_t> *out)
{
    const std::size_t start = out->size();
    out->resize(start + burst_bytes, 0);
    std::uint8_t *b = out->data() + start;
    const auto put = [&](std::size_t word, std::uint16_t v)
    {
        b[word * 2] = static_cast<std::uint8_t>(v & 0xFF); // samples are little-endian
        b[word * 2 + 1] = static_cast<std::uint8_t>(v >> 8);
    };
    put(0, kPa);
    put(1, kPb);
    put(2, data_type);
    put(3, length_code);
    // payload bytes a, b become the sample 0xaabb
    for (std::size_t i = 0; i < payload.size(); i += 2)
    {
        const std::uint8_t hi = payload[i];
        const std::uint8_t lo = i + 1 < payload.size() ? payload[i + 1] : 0;
        put(4 + i / 2, static_cast<std::uint16_t>((hi << 8) | lo));
    }
}

bool Packer::next_burst(Span<std::uint8_t> d, std::size_t *cursor,
                        std::vector<std::uint8_t> *out, const char **error,
                        bool flush)
{
    *error = nullptr;
    if (*cursor >= d.size())
        return false;

    // Resynchronize if cursor doesn't point to a sync word
    while (*cursor < d.size() && !is_sync_any(codec_, d, *cursor))
    {
        (*cursor)++;
    }
    if (*cursor >= d.size())
        return false;

    const Frame first = parse_frame(codec_, d, *cursor);
    if (first.bad)
    {
        // A damaged header never becomes a frame (#252): skip it and search on.
        if (codec_ == Codec::truehd)
        {
            *error = "TrueHD access unit with a damaged length";
            const std::size_t u = truehd_next_major_sync(d, *cursor + 1);
            *cursor = u != static_cast<std::size_t>(-1) ? u : std::max(*cursor + 1, d.size() > 7 ? d.size() - 7 : d.size());
        }
        else
        {
            *error = codec_ == Codec::dts ? "DTS frame with a damaged header"
                     : codec_ == Codec::aac ? "AAC frame with a damaged header"
                     : "AC-3 / E-AC-3 frame with a damaged header";
            *cursor += 1;
        }
        return true;
    }
    if (first.size == 0)
    {
        // Incomplete frame at the tail of the buffer; wait for more data
        return false;
    }

    if (codec_ == Codec::ac3)
    {
        constexpr std::size_t kBurst = 1536 * 4;
        if (first.size + 8 > kBurst)
        {
            *error = "AC-3 frame too large for one burst";
            *cursor += first.size;
            return true;
        }
        write_burst(static_cast<std::uint16_t>(kTypeAc3 | (first.bsmod << 8)),
                    static_cast<std::uint16_t>(first.size * 8),
                    d.subspan(first.offset, first.size),
                    kBurst, out);
        *cursor += first.size;
        return true;
    }

    if (codec_ == Codec::eac3)
    {
        // One burst carries 6 audio blocks (1536 samples) and lasts 4x as long
        // in port frames because the port runs at 192 kHz: 6144 stereo frames.
        constexpr std::size_t kBurst = 6144 * 4;
        std::size_t end = *cursor;
        std::size_t last = *cursor;
        int blocks = 0;
        bool incomplete_tail = false;
        bool broken = false;
        for (;;)
        {
            const Frame f = parse_frame(codec_, d, end);
            if (f.bad || (f.size == 0 && end + 6 <= d.size() && !is_ac3_sync(d, end)))
            {
                // A damaged header, or bytes that are no frame where the last
                // frame said the next one starts: its size was wrong, or
                // stray bytes follow it. More data never fixes either.
                broken = true;
                break;
            }
            if (f.size == 0)
            {
                incomplete_tail = true;
                break;
            }
            if (!f.dependent && blocks >= 6)
                break; // the next independent frame starts the next burst
            if (!f.dependent)
                blocks += f.blocks;
            last = end;
            end += f.size;
        }

        if (broken && blocks < 6 && !flush)
        {
            // These frames can never fill their burst. Drop them and search
            // on from just after the last one's sync word, so a damaged size
            // costs this burst, not the frames that size covered.
            std::size_t s = last + 2;
            while (s + 6 <= d.size() && !is_ac3_sync(d, s))
                ++s;
            *cursor = s;
            *error = "E-AC-3 frame size damaged, or stray bytes after a frame";
            return true;
        }

        if (blocks < 6 && incomplete_tail && !flush)
        {
            // Wait for remaining blocks of this 6-block burst
            return false;
        }

        const std::size_t length = end - *cursor;
        if (length + 8 > kBurst)
        {
            *error = "E-AC-3 frames too large for one burst";
            *cursor = end;
            return true;
        }
        write_burst(kTypeEac3, static_cast<std::uint16_t>(length),
                    d.subspan(*cursor, length),
                    kBurst, out);
        *cursor = end;
        return true;
    }

    if (codec_ == Codec::aac)
    {
        // One ADTS frame, header included, per burst of 1024 samples.
        if (first.samples != 1024)
        {
            *error = "AAC frame is not 1024 samples (multi-block ADTS)";
            *cursor += first.size;
            return true;
        }
        constexpr std::size_t kBurst = 1024 * 4;
        if (first.size + 8 > kBurst)
        {
            *error = "AAC frame too large for one burst";
            *cursor += first.size;
            return true;
        }
        write_burst(kTypeAac, static_cast<std::uint16_t>(((first.size + 1) & ~std::size_t{1}) * 8), // Pd: bits, padded to a whole 16-bit word
                    d.subspan(first.offset, first.size), kBurst, out);
        *cursor += first.size;
        return true;
    }

    if (codec_ == Codec::truehd)
    {
        // Pack 24 access units into one MAT frame. A short frame would last
        // as long as a full one and run the audio fast, so wait for all 24
        // unless the stream is ending.
        std::size_t cur = *cursor;
        int available = 0;
        bool broken = false;
        while (available < kMatAccessUnits)
        {
            const Frame f = parse_frame(codec_, d, cur);
            if (f.bad)
            {
                broken = true;
                break;
            }
            if (f.size == 0)
                break;
            cur += f.size;
            ++available;
        }
        if (broken)
        {
            // A short MAT frame would run the audio fast, so the units before
            // the damaged one go too; pick up again at the next major sync.
            *error = "TrueHD access unit with a damaged length";
            const std::size_t u = truehd_next_major_sync(d, cur + 1);
            *cursor = u != static_cast<std::size_t>(-1) ? u : std::max(cur + 1, d.size() > 7 ? d.size() - 7 : d.size());
            return true;
        }
        if (available == 0 || (available < kMatAccessUnits && !flush))
            return false;

        std::vector<std::uint8_t> mat(kMatFrameSize, 0);
        std::memcpy(mat.data(), kMatStartCode, sizeof(kMatStartCode));
        std::memcpy(mat.data() + 30708, kMatMiddleCode, sizeof(kMatMiddleCode));
        std::memcpy(mat.data() + (kMatFrameSize - sizeof(kMatEndCode)), kMatEndCode,
                    sizeof(kMatEndCode));

        cur = *cursor;
        std::size_t pos = sizeof(kMatStartCode);
        int packed = 0;
        while (packed < available)
        {
            const Frame f = parse_frame(codec_, d, cur);
            if (f.size == 0)
                break;
            if (packed >= 12 && pos < 30720)
                pos = 30720; // the second half of the frame starts after the middle code
            std::size_t limit = (pos < 30708) ? 30708 : (kMatFrameSize - sizeof(kMatEndCode));
            if (pos + f.size > limit)
            {
                if (pos < 30708)
                {
                    pos = 30720;
                    limit = kMatFrameSize - sizeof(kMatEndCode);
                }
                if (pos + f.size > limit)
                    break;
            }
            std::memcpy(mat.data() + pos, d.data() + cur, f.size);
            pos += f.size;
            cur += f.size;
            ++packed;
        }
        if (packed == 0)
        {
            *error = "TrueHD access unit does not fit a MAT frame";
            *cursor += parse_frame(codec_, d, *cursor).size;
            return true;
        }

        write_burst(kTypeTruehd, static_cast<std::uint16_t>(kMatFrameSize),
                    Span<std::uint8_t>(mat), kMatBurstBytes, out);
        *cursor = cur;
        return true;
    }

    if (codec_ == Codec::dts)
    {
        std::uint16_t type = 0;
        switch (first.samples)
        {
        case 512:
            type = kTypeDts1;
            break;
        case 1024:
            type = kTypeDts2;
            break;
        case 2048:
            type = kTypeDts3;
            break;
        default:
            *error = "DTS frame length not 512, 1024 or 2048 samples";
            *cursor += first.size;
            return true;
        }
        const std::size_t burst = static_cast<std::size_t>(first.samples) * 4;
        if (first.size == burst)
        {
            // The frame fills its burst exactly: it goes out alone, with no
            // preamble, as FFmpeg's spdif muxer sends DTS discs and DTS-in-WAV.
            const std::size_t start = out->size();
            out->resize(start + burst, 0);
            std::uint8_t *b = out->data() + start;
            for (std::size_t i = 0; i < burst; i += 2)
            {
                b[i] = d[first.offset + i + 1];
                b[i + 1] = d[first.offset + i];
            }
            *cursor += first.size;
            return true;
        }
        if (first.size + 8 > burst)
        {
            *error = "DTS frame too large for one burst (bitrate too high for type I-III)";
            *cursor += first.size;
            return true;
        }
        write_burst(type, static_cast<std::uint16_t>(first.size * 8),
                    d.subspan(first.offset, first.size), burst, out);
        *cursor += first.size;
        return true;
    }

    *error = "unsupported codec";
    return false;
}

} // namespace pt
