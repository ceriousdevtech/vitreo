// SPDX-License-Identifier: LGPL-2.1-only

#include "media/codec/mpeg_audio.hpp"

namespace vitreo::media::codec {

namespace {

// bitrate_index 1..14 in kbit/s (11172-3 2.4.2.3; 13818-3 2.4.2.3 for
// MPEG-2 / 2.5).
constexpr u16 kV1L1[15] = {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448};
constexpr u16 kV1L2[15] = {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384};
constexpr u16 kV1L3[15] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
constexpr u16 kV2L1[15] = {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256};
constexpr u16 kV2L23[15] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};

constexpr u32 kRateV1[3] = {44100, 48000, 32000};
constexpr u32 kRateV2[3] = {22050, 24000, 16000};
constexpr u32 kRateV25[3] = {11025, 12000, 8000};

}  // namespace

std::optional<MpegAudioHeader> parse_mpeg_audio_header(std::span<const u8, 4> p) {
    const u32 h = (u32{p[0]} << 24) | (u32{p[1]} << 16) | (u32{p[2]} << 8) | p[3];
    if ((h >> 21) != 0x7FF) return std::nullopt;  // 11-bit frame sync
    const u32 vid = (h >> 19) & 3, layer_bits = (h >> 17) & 3;
    if (vid == 1 || layer_bits == 0) return std::nullopt;  // reserved
    MpegAudioHeader m;
    m.version = vid == 3 ? 1 : vid == 2 ? 2 : 25;
    m.layer = static_cast<u8>(4 - layer_bits);
    m.crc = ((h >> 16) & 1) == 0;  // protection_bit 0: CRC present
    const u32 br_idx = (h >> 12) & 0xF, sr_idx = (h >> 10) & 3;
    if (br_idx == 0 || br_idx == 15 || sr_idx == 3) return std::nullopt;
    m.padding = (h >> 9) & 1;
    m.mode = static_cast<u8>((h >> 6) & 3);
    m.mode_extension = static_cast<u8>((h >> 4) & 3);
    m.emphasis = static_cast<u8>(h & 3);
    if (m.emphasis == 2) return std::nullopt;  // reserved
    const u16* table = m.version == 1 ? (m.layer == 1 ? kV1L1 : m.layer == 2 ? kV1L2 : kV1L3)
                                      : (m.layer == 1 ? kV2L1 : kV2L23);
    m.bitrate = u32{table[br_idx]} * 1000;
    m.sample_rate = (m.version == 1 ? kRateV1 : m.version == 2 ? kRateV2 : kRateV25)[sr_idx];
    m.channels = m.mode == 3 ? 1 : 2;
    if (m.version == 1 && m.layer == 2) {
        // 2.4.2.3 allowed combinations: 32, 48, 56, 80 kbit/s single channel
        // only; 224 and above not single channel.
        const u32 k = m.bitrate / 1000;
        if ((k == 32 || k == 48 || k == 56 || k == 80) && m.mode != 3) return std::nullopt;
        if (k >= 224 && m.mode == 3) return std::nullopt;
    }
    const u32 pad = m.padding ? 1 : 0;
    if (m.layer == 1) {
        m.samples = 384;
        m.frame_bytes = (12 * m.bitrate / m.sample_rate + pad) * 4;
    } else if (m.layer == 2 || m.version == 1) {
        m.samples = 1152;
        m.frame_bytes = 144 * m.bitrate / m.sample_rate + pad;
    } else {
        m.samples = 576;  // 13818-3: Layer III LSF frames hold one granule
        m.frame_bytes = 72 * m.bitrate / m.sample_rate + pad;
    }
    if (m.frame_bytes < 4) return std::nullopt;
    return m;
}

void MpegAudioFramer::push(std::span<const u8> bytes) {
    if (m_pos > 0 && m_pos == m_buf.size()) {
        m_buf.clear();
        m_pos = 0;
    } else if (m_pos > 65536) {
        m_buf.erase(m_buf.begin(), m_buf.begin() + static_cast<std::ptrdiff_t>(m_pos));
        m_pos = 0;
    }
    m_buf.insert(m_buf.end(), bytes.begin(), bytes.end());
}

std::optional<std::vector<u8>> MpegAudioFramer::next_frame() {
    while (m_buf.size() - m_pos >= 4) {
        const auto hdr = parse_mpeg_audio_header(std::span<const u8, 4>(m_buf.data() + m_pos, 4));
        if (!hdr) {
            ++m_pos;
            ++m_skipped;
            continue;
        }
        if (m_buf.size() - m_pos < hdr->frame_bytes) return std::nullopt;
        std::vector<u8> frame(m_buf.begin() + static_cast<std::ptrdiff_t>(m_pos),
                              m_buf.begin() + static_cast<std::ptrdiff_t>(m_pos + hdr->frame_bytes));
        m_pos += hdr->frame_bytes;
        return frame;
    }
    return std::nullopt;
}

bool MpegAudioFramer::header_ready() const {
    if (m_buf.size() - m_pos < 4) return false;
    return parse_mpeg_audio_header(std::span<const u8, 4>(m_buf.data() + m_pos, 4)).has_value();
}

void MpegAudioFramer::reset() {
    m_buf.clear();
    m_pos = 0;
    m_skipped = 0;
}

}  // namespace vitreo::media::codec
