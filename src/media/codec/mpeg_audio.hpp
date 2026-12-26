// SPDX-License-Identifier: LGPL-2.1-only

/// @file mpeg_audio.hpp
/// @brief MPEG audio frame headers (ISO/IEC 11172-3 2.4.1.3 / 2.4.2.3,
/// ISO/IEC 13818-3 2.4.2.3 lower sampling frequencies, and the MPEG 2.5
/// extension's version id 00) and re-framing of an arbitrarily split byte
/// stream into whole frames.

#pragma once

#include <vitreo/common.hpp>

#include <optional>
#include <span>
#include <vector>

namespace vitreo::media::codec {

struct MpegAudioHeader {
    u8 version{1};  // 1, 2, or 25 (MPEG 2.5)
    u8 layer{3};
    u32 bitrate{0};  // bit/s
    u32 sample_rate{0};
    u32 frame_bytes{0};
    u32 samples{0};  // per channel per frame
    u8 channels{2};
    u8 mode{0};  // 0 stereo, 1 joint stereo, 2 dual channel, 3 single channel
    u8 mode_extension{0};
    bool padding{false}, crc{false};
    u8 emphasis{0};
};

/// nullopt for a bad sync, reserved version / layer / sampling index /
/// emphasis, bitrate_index 15, free format (index 0: its length cannot be
/// derived from the header and is never guessed), and the Layer II
/// bitrate/mode combinations 11172-3 2.4.2.3 does not allow.
[[nodiscard]] std::optional<MpegAudioHeader> parse_mpeg_audio_header(std::span<const u8, 4> h);

/// Reassembles whole frames from input split at any byte. Bytes that do not
/// start a parsable header are skipped one at a time (resynchronisation).
class MpegAudioFramer {
public:
    void push(std::span<const u8> bytes);
    /// The next complete frame, or nullopt when more input is needed.
    [[nodiscard]] std::optional<std::vector<u8>> next_frame();
    /// True when the buffered bytes start with a parsable frame header (the
    /// header after the last frame returned has arrived).
    [[nodiscard]] bool header_ready() const;
    void reset();
    [[nodiscard]] usize buffered() const { return m_buf.size() - m_pos; }
    /// Bytes skipped while resynchronising since the last reset.
    [[nodiscard]] u64 skipped() const { return m_skipped; }

private:
    std::vector<u8> m_buf;
    usize m_pos{0};
    u64 m_skipped{0};
};

}  // namespace vitreo::media::codec
