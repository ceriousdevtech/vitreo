// SPDX-License-Identifier: LGPL-2.1-only

/// @file demuxer.hpp
/// @brief portable container demuxer contract. No Media Foundation type and
/// no guest address: bytes come through IByteSource, packets leave as host
/// vectors with 100 ns times. The MF layer (winapi/media/mfsrc) turns them
/// into IMFMediaSource objects.
///
/// Times follow what Windows' in-box sources deliver over the same files
/// (tests/oracle_data/mf_m5_source_probe*.expected): every tick value is
/// converted to 100 ns separately and truncated (value * 10^7 / timescale),
/// so a presentation time is hns(decode) + hns(composition offset) - hns(edit
/// shift), exactly as the recorded rows add up.

#pragma once

#include <vitreo/common.hpp>

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace vitreo::media {

enum class DemuxStatus : u8 { Ok, EndOfData, IoError, InvalidFormat, Unsupported, NotSeekable, OutOfRange };

class IByteSource {
public:
    virtual ~IByteSource() = default;
    /// Up to out.size() bytes at @p offset; @p got < size only at end of data.
    [[nodiscard]] virtual DemuxStatus read_at(u64 offset, std::span<u8> out, usize& got) = 0;
    /// nullopt: unknown length.
    [[nodiscard]] virtual std::optional<u64> length() = 0;
    [[nodiscard]] virtual bool seekable() const = 0;
};

enum class TrackKind : u8 { Video, Audio };

struct TrackInfo {
    u32 id{0};  // container track id (MP4 track_ID; 1 for single-track containers)
    TrackKind kind{TrackKind::Video};
    u32 entry_code{0};     // MP4 sample entry 4cc; 0 for other containers
    u32 current_entry{0};  // 0-based stsd entry of the first sample
    std::vector<u8> sample_description;  // whole stsd box (MP4 only)
    std::vector<u8> codec_config;        // avcC / hvcC payload, AudioSpecificConfig, WAVEFORMATEX (+ extra)
    std::vector<std::vector<u8>> parameter_sets;  // SPS/PPS (VPS first for HEVC), config order
    std::vector<u8> sequence_header;     // Annex B of parameter_sets (4-byte start codes)
    u32 width{0}, height{0}, par_num{1}, par_den{1}, fps_num{0}, fps_den{0};
    i32 rotation_degrees{0};  // clockwise, from the tkhd and mvhd matrices
    u32 nalu_length_size{0};  // in-file NAL length field size; 0: not NAL-framed
    bool parameter_sets_in_band{false};  // avc3 / hev1
    u32 sample_rate{0}, channels{0}, bits_per_sample{0}, block_align{0}, avg_bytes_per_sec{0}, channel_mask{0};
    u16 format_tag{0};  // WAVE / mapped MP4 audio
    u8 object_type{0};  // esds objectTypeIndication
    bool big_endian_pcm{false}, unsigned_pcm{false}, float_pcm{false};
    std::string language;  // ISO 639-2/T from mdhd, "" when "und"
    u32 timescale{0};
    i64 duration_hns{0};
    u64 avg_bitrate{0};
    u32 sample_count{0};
    u32 encoder_delay{0}, encoder_padding{0};
    /// MP4: an iTunSMPB gapless tag gave encoder_delay / encoder_padding.
    bool has_gapless_info{false};
    /// MPEG audio: file offset of the first frame (after an ID3v2 tag).
    u64 data_offset{0};
};

enum class ContainerKind : u8 { Unknown, IsoBmff, Adts, MpegAudio, Wave };

struct ContainerInfo {
    ContainerKind kind{ContainerKind::Unknown};
    u32 major_brand{0};
    i64 duration_hns{0};
    bool fragmented{false};
    bool variable_bitrate{false};
    std::vector<TrackInfo> tracks;
};

struct Packet {
    u32 track{0};  // index into ContainerInfo::tracks
    std::vector<u8> data;
    i64 pts_hns{0}, dts_hns{0}, duration_hns{0};
    bool key{false};
    bool discontinuity{false};
    bool has_dts{false};  // a composition offset applies (decode != presentation)
    bool has_duration{true};
    u32 entry_index{0};   // 0-based sample entry (MP4)
    u64 file_offset{~0ull};  // where the packet's bytes start in the file (~0: not one range)
    /// NAL unit sizes of @c data, each including its 4-byte start code.
    std::vector<u32> nalu_lengths;
    /// Leading NAL units of @c data that are the track's out-of-band
    /// parameter sets prepended to a sync sample (not in the file sample).
    u32 prepended_nalus{0};
};

class IDemuxer {
public:
    virtual ~IDemuxer() = default;
    [[nodiscard]] virtual const ContainerInfo& info() const = 0;
    /// Next packet of @p track (an index into info().tracks) in decode order;
    /// EndOfData after the last whole one.
    [[nodiscard]] virtual DemuxStatus read(u32 track, Packet& out) = 0;
    /// Positions every track at the last sync sample whose presentation
    /// time is at or before @p hns (Learn "Writing a Custom Media Source":
    /// delivery starts at the previous key frame); the next packet of each
    /// track carries discontinuity. OutOfRange past the duration.
    [[nodiscard]] virtual DemuxStatus seek(i64 hns) = 0;
    /// The sync samples at or before and after @p hns of the first video
    /// track (else the first track).
    [[nodiscard]] virtual DemuxStatus nearest_key_frames(i64 hns, i64& previous, i64& next) = 0;
};

/// Opens the demuxer for @p kind; @p src must outlive it.
[[nodiscard]] DemuxStatus open_demuxer(ContainerKind kind, IByteSource& src, std::unique_ptr<IDemuxer>& out);
/// Content sniffing (demux_sniff.cpp).
[[nodiscard]] ContainerKind sniff_container(IByteSource& src);

/// value * 10^7 / timescale, truncated toward zero (the recorded rounding).
[[nodiscard]] constexpr i64 ticks_to_hns(i64 value, u32 timescale) {
    if (!timescale) return 0;
    const __int128 v = static_cast<__int128>(value) * 10'000'000;
    return static_cast<i64>(v / timescale);
}

}  // namespace vitreo::media
