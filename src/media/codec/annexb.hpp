// SPDX-License-Identifier: LGPL-2.1-only

/// @file annexb.hpp
/// @brief Byte-stream NAL unit handling shared by H.264 and HEVC
/// (Rec. ITU-T H.264 Annex B and 7.3.1 / 7.4.1; Rec. ITU-T H.265 Annex B
/// and 7.3.1.1) and the Exp-Golomb bit reader of H.264 7.2 / 9.1.

#pragma once

#include <vitreo/common.hpp>

#include <functional>
#include <span>
#include <vector>

namespace vitreo::media::codec {

/// The NAL units of an Annex B byte stream (start code prefixes and the
/// trailing_zero_8bits / leading zero bytes removed). Bytes before the first
/// start code are not a NAL unit and are dropped.
[[nodiscard]] std::vector<std::span<const u8>> split_annexb(std::span<const u8> stream);

/// The NAL units of the stream, each prefixed by its big-endian length in
/// length_size (1, 2 or 4) bytes (ISO/IEC 14496-15 sample format), keeping
/// only NAL units whose type keep() accepts. The type is the H.264 nal_unit_type
/// when hevc is false, else the HEVC nal_unit_type. Returns empty when a
/// NAL unit does not fit length_size.
[[nodiscard]] std::vector<u8> annexb_to_length_prefixed(std::span<const u8> stream, u8 length_size, bool hevc,
                                                       const std::function<bool(u8 nal_type)>& keep);

[[nodiscard]] inline u8 h264_nal_type(std::span<const u8> nal) { return nal.empty() ? 0 : nal[0] & 0x1F; }
[[nodiscard]] inline u8 hevc_nal_type(std::span<const u8> nal) { return nal.empty() ? 0 : (nal[0] >> 1) & 0x3F; }

/// The RBSP of a NAL unit: emulation_prevention_three_byte removed (H.264 7.3.1).
[[nodiscard]] std::vector<u8> rbsp_of(std::span<const u8> nal);

/// Big-endian bit reader over an RBSP. Every read past the end sets
/// overrun() and yields 0; callers check overrun() before trusting a value.
class BitReader {
public:
    explicit BitReader(std::span<const u8> data, usize start_bit = 0) : m_data(data), m_bit(start_bit) {}
    /// u(n), n <= 32.
    u32 u(u32 n);
    bool flag() { return u(1) != 0; }
    /// ue(v) (9.1); a code longer than 32 bits is an overrun.
    u32 ue();
    /// se(v) (9.1.1).
    i32 se();
    void skip(usize n);
    /// more_rbsp_data() (7.2): data remains before the rbsp_stop_one_bit.
    [[nodiscard]] bool more_rbsp_data() const;
    [[nodiscard]] bool overrun() const { return m_overrun; }
    [[nodiscard]] usize position() const { return m_bit; }
    [[nodiscard]] usize bits_left() const { return m_bit >= m_data.size() * 8 ? 0 : m_data.size() * 8 - m_bit; }
    [[nodiscard]] bool byte_aligned() const { return m_bit % 8 == 0; }
    void align() { m_bit = (m_bit + 7) & ~usize{7}; }

private:
    std::span<const u8> m_data;
    usize m_bit{0};
    bool m_overrun{false};
};

}  // namespace vitreo::media::codec
