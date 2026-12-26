// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_source_types.hpp
/// @brief what an in-box media source exposes for a parsed container: the
/// MIME type and characteristics, the presentation and stream descriptor
/// attributes, the native media type of each track, the stream order, and how
/// packets become MF samples (grouping, flags, buffer split).
///
/// Contract sources: Learn "MPEG-4 File Source" (subtype mapping, the
/// MF_MT_MPEG4_* attributes), "AAC Media Types" (HEAACWAVEINFO user data,
/// payload type, profile), MPEGLAYER3WAVEFORMAT (mmreg.h / Learn),
/// MFInitMediaTypeFromWaveFormatEx (WAVE), "Presentation Descriptor
/// Attributes", "Stream Descriptor Attributes"; every attribute set, order
/// rule and value Learn leaves open from
/// tests/oracle_data/mf_m5_source_probe{64,32}.expected ("== Source <file>")
/// and mf_m5_rawguid_probe{64,32}.expected (the raw GUIDs behind the
/// "unnamed" keys and values: MF_PROGRESSIVE_CODING_CONTENT, FORMAT_*,
/// MFMPEG4Format_Base, MFSampleExtension_Token).
///
/// Not reproduced: the fragmented-file PD attribute
/// {8910e321-4bbf-4c25-a760-6191b6f087c4} (no SDK name).

#pragma once

#include <vitreo/common.hpp>
#include "media/contracts/demuxer.hpp"
#include "winapi/media/mfplat/mf_media_type_convert.hpp"

#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline mfsrc {

struct MfContainerProfile {
    vitreo::media::ContainerKind kind{vitreo::media::ContainerKind::Unknown};
    std::u16string mime;
    u32 characteristics{0};
    /// The stream descriptor's current type is set to the native type
    /// (recorded "sd 0 current -> 00000000 same"; ADTS "c00d36b6 none").
    bool sets_current_type{true};
};

/// MIME and characteristics of a parsed container (recorded per file).
[[nodiscard]] MfContainerProfile mf_container_profile(const vitreo::media::ContainerInfo& info);

/// Stream order: audio tracks before video tracks; stream identifiers are
/// 1..N in this order (recorded "== Source av.mp4": sd 0 id=1 is the AAC
/// track whose track_ID is 2). Indices into info.tracks.
[[nodiscard]] std::vector<u32> mf_stream_order(const vitreo::media::ContainerInfo& info);

/// The native media type of @p track (one per stream: recorded "types 1").
[[nodiscard]] mfconv::Items mf_track_type_items(const vitreo::media::ContainerInfo& info, const vitreo::media::TrackInfo& track);

/// Presentation descriptor attributes. @p last_modified: the byte stream's
/// MF_BYTESTREAM_LAST_MODIFIED_TIME blob, if it has one.
[[nodiscard]] mfconv::Items mf_pd_items(const vitreo::media::ContainerInfo& info, const MfContainerProfile& profile,
                                        std::optional<u64> file_size,
                                        const std::optional<std::vector<u8>>& last_modified);

/// Stream descriptor attributes.
[[nodiscard]] mfconv::Items mf_sd_items(const vitreo::media::ContainerInfo& info, const vitreo::media::TrackInfo& track);

/// How the source turns packets into MF samples for a container.
struct MfSamplePolicy {
    /// Frames grouped per MF sample up to this duration (0: one packet per
    /// sample). Recorded: ADTS up to 1 s, MPEG audio up to 0.5 s.
    i64 group_hns{0};
    /// MFSampleExtension_CleanPoint: on key packets / on the first group
    /// only (MPEG audio) / never (ADTS).
    enum class Clean : u8 { KeyPackets, FirstOnly, Never } clean{Clean::KeyPackets};
    /// MFSampleExtension_Discontinuity on the first sample after a start or
    /// seek (MP4 yes; ADTS, MPEG audio and WAVE no).
    bool discontinuity{true};
    /// H.264 / HEVC samples: one buffer for the prepended parameter sets,
    /// then a start-code buffer and a payload buffer per NAL unit.
    bool split_nal_units{false};
};
[[nodiscard]] MfSamplePolicy mf_sample_policy(const vitreo::media::ContainerInfo& info, const vitreo::media::TrackInfo& track);

}  // namespace vitreo::winapi::mfsrc
