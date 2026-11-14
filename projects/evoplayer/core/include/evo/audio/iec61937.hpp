// evo/audio/iec61937.hpp - IEC 61937 packing for AC-3, E-AC-3, DTS, and AAC.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <utility>
#include <vector>

namespace pt
{

template <typename T>
struct Span
{
    const T *data_ = nullptr;
    std::size_t size_ = 0;

    constexpr Span() = default;
    constexpr Span(const T *data, std::size_t size) : data_(data), size_(size) {}
    constexpr Span(const std::vector<T> &v) : data_(v.data()), size_(v.size()) {}

    constexpr const T *data() const { return data_; }
    constexpr std::size_t size() const { return size_; }
    constexpr bool empty() const { return size_ == 0; }
    constexpr const T &operator[](std::size_t i) const { return data_[i]; }

    constexpr Span<T> subspan(std::size_t offset, std::size_t count = static_cast<std::size_t>(-1)) const
    {
        if (offset >= size_) return Span<T>(data_ + size_, 0);
        std::size_t rem = size_ - offset;
        return Span<T>(data_ + offset, count < rem ? count : rem);
    }
};

// One TrueHD MAT frame goes out in a burst this long on the 768 kHz port.
inline constexpr std::size_t kMatBurstBytes = 61440;

enum class Codec : std::uint8_t
{
    ac3,
    eac3,
    dts,
    aac, // ADTS (MPEG-2/4 AAC with a header on every frame)
    truehd, // Dolby TrueHD access units, carried as MAT
    dtshd,  // DTS with extension substreams (HRA, MA), whole frames as Type IV
    unknown,
};

const char *codec_name(Codec codec);

// Guesses the codec from the first bytes of an elementary stream.
Codec detect(Span<std::uint8_t> data);

// What the console needs to know to carry one codec.
struct Carrier
{
    int mode = -1;            // sceAudioOutExOpen / ExConfigureOutput mode
    int grain_frames = 0;     // stereo frames per sceAudioOutOutput call
    int sample_rate = 0;      // the port's rate, 48 kHz, 192 kHz or 768 kHz
    bool sys = false;         // open with sceAudioOutSysOpen / SysConfigureOutput (its own mode table)
    int frame_bytes = 4;      // bytes per port frame (stereo S16 = 4, 8-channel S16 = 16)
    // Port frames per second as the port really consumes them. The 768 kHz port is a
    // stereo-rate label: its 16-byte frames are taken at 192 kHz (a 16384-byte grain blocks 5.3 ms).
    int frame_rate() const { return frame_bytes == 16 && sample_rate == 768000 ? 192000 : sample_rate; }
};
Carrier carrier_for(Codec codec);

// One frame found in a stream.
struct Frame
{
    std::size_t offset = 0;
    std::size_t size = 0;
    int samples = 0;        // PCM samples per channel it decodes to (DTS, AC-3);
                            // TrueHD: per access unit, read from a major sync, 0 on other units
    int blocks = 0;         // E-AC-3: audio blocks (6 make one burst)
    bool dependent = false; // E-AC-3 dependent substream (7.1 extension)
    int bsmod = 0;          // AC-3 bitstream mode, goes into the burst header
    int sample_rate = 0;    // DTS: the core's rate from its header, 0 for a reserved code
    bool major_sync = false; // TrueHD: the access unit starts with a major sync
    bool invalid = false;   // a sync word with a header after it that no more data makes
                            // valid; TrueHD: FFmpeg's spdif muxer rejects the unit (too
                            // short for a major sync header, or a major sync of unknown format)
    bool damaged = false;   // TrueHD: FFmpeg's parser loses sync on the unit (a length of 0,
                            // or a major sync too short for its own header or failing its checksum)
    int substreams = 0;     // TrueHD: substreams per unit, read from a major sync
};

// Size and kind of the frame at `at`. Size 0 if no whole frame is there yet; `invalid` if
// the header can never become valid.
Frame parse_frame(Codec codec, Span<std::uint8_t> data, std::size_t at);

// The IEC 61937-9 Type IV subtype of a DTS frame of `samples` at `sample_rate` on the
// 192 kHz port (its burst lasts 512 << subtype port frames), or -1 if none fits. Only a
// 48 kHz-family rate has one: 44.1 kHz and its multiples never do.
int dtshd_subtype(int sample_rate, int samples);

// How a DTS stream goes out, from its FFmpeg profile and rate and whether the sink lists
// DTS-HD (CEA-861 coding 11): whole frames as DTS-HD for an HRA, MA or MA X stream at a
// 48 kHz-family rate on such a sink, else the DTS core.
Codec dts_route(int profile, int sample_rate, bool sink_lists_dtshd);

// Whether the end of a demuxed packet ends the frame in it, so next_burst can flush there
// instead of waiting for the next sync word. Only for DTS-HD: FFmpeg's demuxers hand over
// each DTS-HD frame whole, core and extension substreams in one packet (its DTS parser
// joins them, and its spdif muxer counts on it). Waiting held every frame back by one, and
// the last frame of a file never went out.
bool packet_ends_frame(Codec codec);

// Splits an elementary stream into bursts, each exactly as long as the
// audio it holds, as little-endian S16 stereo samples ready for the port.
class Packer
{
  public:
    explicit Packer(Codec codec) : codec_(codec)
    {
    }

    // A new stream: also ends a DTS-HD core-only fallback.
    void set_codec(Codec codec)
    {
        report_damage();
        codec_ = codec;
        reset();
        truehd_.new_stream();
        dtshd_notices_given_ = 0;
        drops_logged_ = 0;
        notice_.clear();
    }
    Codec codec() const { return codec_; }

    // DTS-HD and drop notices; TrueHD damage has its own lines, take_notice(&line)
    // below. A change worth one log line (DTS-HD falling back to its core or dropping frames,
    // data dropped once per reason and stream), once, or "".
    std::string take_notice()
    {
        std::string notice;
        notice.swap(notice_);
        return notice;
    }

    // A seek: ends a DTS-HD core-only fallback, as mpv does (it makes a new spdif muxer),
    // and drops a half-built TrueHD MAT frame: the next access unit starts a new frame.
    void reset()
    {
        dtshd_core_only_ = 0;
        report_damage();
        truehd_.drop_frame();
    }

    // The next TrueHD line for the log, if any: damaged TrueHD data dropped. The first damage
    // after a seek or stream start gets a line, and one with its counts when good units
    // resume; later damage is counted and reported by report_damage(): at the next seek,
    // new codec, or stream end.
    bool take_notice(std::string *line)
    {
        if (notices_.empty())
            return false;
        *line = std::move(notices_.front());
        notices_.pop_front();
        return true;
    }

    // Queues a line for damage counted but not yet reported, and lets the next damage
    // have its own lines again. Call when the stream ends (seeks and set_codec call it).
    void report_damage();

    // Appends the next burst built from `data` starting at *cursor to `out`
    // and advances *cursor. Returns false at the end of data or on an incomplete/
    // uncarriable frame (then *error says why if fatal). A frame that can never go out (a
    // damaged header, too big for its burst) is dropped instead: it returns true with
    // nothing appended and *cursor past that frame's sync word, or past the frames dropped.
    // `flush` sends a short E-AC-3 burst from the frames left at the end of
    // `data` instead of waiting for more; the other codecs ignore it.
    // TrueHD: takes access units until one completes a MAT frame; units left
    // over at the end of `data` are kept for the next frame, so it can return
    // true with nothing appended. A MAT frame still half built when the stream
    // ends is never sent, as with FFmpeg's spdif muxer. Damaged data (a unit
    // FFmpeg's TrueHD parser loses sync on) is consumed up to the next major
    // sync instead of waited on.
    bool next_burst(Span<std::uint8_t> data, std::size_t *cursor,
                    std::vector<std::uint8_t> *out, const char **error,
                    bool flush = false);

    // Moves the bursts `stream` holds into `out` and erases the bytes they used, as the
    // passthrough does after each demuxed packet. What stays is a frame still arriving.
    // A frame that can never go out is dropped and the stream goes on after it, so damaged
    // data costs its own frames, not the rest of the stream. A DTS-HD frame ends with the
    // packet just added (packet_ends_frame), so call it after each whole demuxed packet.
    void take_bursts(std::vector<std::uint8_t> *stream, std::vector<std::uint8_t> *out);

  private:
    bool next_dtshd_burst(Span<std::uint8_t> data, const Frame &core, std::size_t *cursor,
                          std::vector<std::uint8_t> *out, bool flush);
    // Why a DTS-HD frame is dropped or sent other than whole; each is logged once per stream.
    enum DtshdNotice : unsigned
    {
        kNoticeNoPeriod = 1,
        kNoticeCoreTooBig = 2,
        kNoticeSizeMismatch = 4,
        kNoticeInvalidCore = 8,
    };
    void notice_once(DtshdNotice notice);
    std::size_t step_dtshd_fallback(const Frame &core, std::size_t frame_bytes, std::size_t max_frame_bytes);
    void add_notice(const std::string &notice);
    // Why data was dropped. Each reason is logged once per stream.
    enum class Drop : unsigned
    {
        unsendable,     // next_burst gave an error for the frame
        no_frame,       // the stream held more than any frame without giving one
        damaged_header, // a sync word, then a header that is not valid
        too_big,        // a frame, or E-AC-3 frames, too big for the burst
        no_burst_type,  // a frame of a sample count that no burst type carries
        cut_off,        // E-AC-3 frames short of a burst, then no frame to complete it
    };
    void drop(Drop why, const char *error = nullptr);
    // Drops the frame whose sync word is at *cursor and steps past that sync word, so the
    // next call looks for the next frame. Returns true, as next_burst does then.
    bool skip_frame(Drop why, std::size_t *cursor);
    // Drops data and goes on at `at`: sets *cursor to it. Returns true, as next_burst does then.
    bool skip_to(Drop why, std::size_t *cursor, std::size_t at);

    long dtshd_core_only_ = 0; // DTS-HD frames left to send as core only, after one too big
    unsigned dtshd_notices_given_ = 0; // DtshdNotice bits already logged for this stream
    unsigned drops_logged_ = 0;        // one bit per Drop
    std::string notice_;
    // The MAT frame being filled, and FFmpeg's state for placing the next access unit.
    struct Truehd
    {
        std::vector<std::uint8_t> mat;
        std::size_t mat_filled = 0;
        std::size_t prev_size = 0; // bytes the last unit took on the port, 0 = no last unit
        std::uint16_t prev_time = 0;
        int samples_per_unit = 0; // from the last major sync, 0 = none seen yet
        int substreams = 0;       // from the last major sync
        bool in_sync = false;     // the cursor is at a unit; else look for a major sync
        // Damage, for the log (see take_notice): counts not yet reported.
        bool report_next = true;  // the next damage gets its own lines (see take_notice)
        bool dropping = false;    // between a damaged unit and the next good one
        std::size_t sync_losses = 0;
        std::size_t dropped_bytes = 0;

        // A seek: the next unit starts a new frame and is not timed against the last one.
        void drop_frame()
        {
            mat_filled = 0;
            prev_size = 0;
            prev_time = 0;
        }
        // A new stream: also forget its sample rate.
        void new_stream()
        {
            drop_frame();
            samples_per_unit = 0;
            substreams = 0;
            in_sync = false;
        }
    };

    bool next_truehd_burst(Span<std::uint8_t> data, std::size_t *cursor,
                           std::vector<std::uint8_t> *out);
    void note_damage();
    void note_resumed();
    bool add_truehd_unit(const std::uint8_t *unit, std::size_t size, std::vector<std::uint8_t> *out);

    Codec codec_;
    Truehd truehd_;
    std::deque<std::string> notices_;
};

// Writes one burst: header words Pa Pb Pc Pd, the payload as big-endian
// words, zero padding to burst_bytes.
void write_burst(std::uint16_t data_type, std::uint16_t length_code,
                 Span<std::uint8_t> payload, std::size_t burst_bytes,
                 std::vector<std::uint8_t> *out);

} // namespace pt
