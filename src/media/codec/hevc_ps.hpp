// SPDX-License-Identifier: LGPL-2.1-only

/// @file hevc_ps.hpp
/// @brief HEVC VPS / SPS / PPS parsing (Rec. ITU-T H.265 7.3.2.1, 7.3.2.2.1,
/// 7.3.2.3.1, 7.3.3 profile_tier_level, 7.3.4 scaling_list_data, 7.3.7
/// st_ref_pic_set, E.2.1 VUI up to the default display window). Every syntax
/// element is bounds checked; an overrun or an out-of-range field (7.4.3.2.1)
/// yields nullopt.

#pragma once

#include "media/contracts/video_decoder.hpp"

#include <optional>
#include <span>
#include <utility>

namespace vitreo::media::codec {

struct HevcSps {
    u32 vps_id{0}, id{0};
    u32 max_sub_layers{1};
    u8 profile_idc{0}, tier{0}, level_idc{0};
    bool progressive_source{false}, interlaced_source{false};
    u8 chroma_format_idc{1};
    bool separate_colour_plane{false};
    u32 pic_w{0}, pic_h{0};
    u32 log2_max_poc_lsb{4};  // log2_max_pic_order_cnt_lsb_minus4 + 4
    u32 conf_l{0}, conf_r{0}, conf_t{0}, conf_b{0};
    u8 bit_depth_luma{8}, bit_depth_chroma{8};
    /// sps_max_dec_pic_buffering_minus1 + 1 / sps_max_num_reorder_pics at HighestTid.
    u32 max_dec_pic_buffering{1}, max_num_reorder_pics{0};
    bool vui_present{false};
    bool field_seq{false};
    std::optional<std::pair<u32, u32>> sar;
    ColorDescription color;
    bool operator==(const HevcSps&) const = default;
};

struct HevcPpsIds {
    u32 pps_id{0};
    u32 sps_id{0};
};

/// The PPS fields a slice segment header up to slice_pic_order_cnt_lsb
/// depends on (7.3.2.3.1).
struct HevcPps {
    u32 pps_id{0}, sps_id{0};
    bool dependent_slice_segments_enabled{false};
    bool output_flag_present{false};
    u32 num_extra_slice_header_bits{0};
    bool operator==(const HevcPps&) const = default;
};

[[nodiscard]] std::optional<HevcSps> parse_hevc_sps(std::span<const u8> nal);
[[nodiscard]] std::optional<u32> parse_hevc_vps_id(std::span<const u8> nal);
[[nodiscard]] std::optional<HevcPpsIds> parse_hevc_pps_ids(std::span<const u8> nal);
[[nodiscard]] std::optional<HevcPps> parse_hevc_pps(std::span<const u8> nal);
/// Coded size, conformance window (Table 6-1 SubWidthC / SubHeightC), SAR, colour.
[[nodiscard]] PictureFormat hevc_picture_format(const HevcSps& sps);
/// sps_max_num_reorder_pics[HighestTid]; 0 in low-latency mode.
[[nodiscard]] u32 hevc_reorder_depth(const HevcSps& sps, bool low_latency);
/// IRAP pictures: nal_unit_type 16..23 (BLA, IDR, CRA, reserved IRAP).
[[nodiscard]] inline bool hevc_is_irap(u8 nal_type) { return nal_type >= 16 && nal_type <= 23; }

}  // namespace vitreo::media::codec
