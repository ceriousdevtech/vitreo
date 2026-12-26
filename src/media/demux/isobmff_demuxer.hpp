// SPDX-License-Identifier: LGPL-2.1-only

/// @file isobmff_demuxer.hpp
/// @brief ISO base media file demuxer (ISO/IEC 14496-12 including movie
/// fragments 8.8, sample entries of 14496-15 / 14496-14 and the QuickTime
/// sound descriptions). Packet framing, times and edit-list handling follow
/// the in-box MPEG-4 source as recorded in mf_m5_source_probe (see the
/// rules in isobmff_demuxer.cpp).

#pragma once

#include "media/contracts/demuxer.hpp"

namespace vitreo::media::demux {

/// Box header (14496-12 4.2): @p size 0 extends to the parent end, 1 is a
/// 64-bit largesize, "uuid" carries a 16-byte extended type.
struct Box {
    u32 type{0};
    u64 offset{0}, header{0}, size{0};
    [[nodiscard]] u64 body() const { return offset + header; }
    [[nodiscard]] u64 end() const { return offset + size; }
};

/// Reads the header at @p at inside [at, end). InvalidFormat for a size
/// below the header or past @p end; EndOfData when fewer than 8 bytes are left.
[[nodiscard]] DemuxStatus next_box(IByteSource& src, u64 at, u64 end, Box& out);

[[nodiscard]] DemuxStatus open_isobmff(IByteSource& src, std::unique_ptr<IDemuxer>& out);

/// Upper bound of one box read into memory (moov, moof): larger boxes are
/// InvalidFormat rather than an allocation sized from a file field.
inline constexpr u64 kMaxBoxInMemory = 64ull << 20;

/// Upper bound of the samples of one track (sample table plus fragments).
/// Every sample whose size is not listed one by one is also bounded by the
/// file bytes behind its data offset (one byte each at least), so a short
/// file can never ask for a large table; this cap bounds files of unknown
/// length. 2^24 samples is over 100 hours of 44.1 kHz AAC.
inline constexpr u64 kMaxSamplesPerTrack = 1ull << 24;

}  // namespace vitreo::media::demux
