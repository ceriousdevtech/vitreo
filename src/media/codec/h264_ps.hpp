// SPDX-License-Identifier: LGPL-2.1-only

/// @file h264_ps.hpp
/// @brief H.264 sequence / picture parameter set parsing (Rec. ITU-T H.264
/// 7.3.2.1.1, 7.3.2.2, 7.4.2.1.1, Annex E.1.1 VUI, Annex A Table A-1).
/// Every syntax element is bounds checked; an overrun, a reserved value or a
/// field outside its 7.4.2.1.1 / A.3 range yields nullopt.

#pragma once

#include "media/contracts/video_decoder.hpp"

#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace vitreo::media::codec {

struct H264Sps {
    u32 id{0};
    u8 profile_idc{0}, constraint_flags{0}, level_idc{0};
    u8 chroma_format_idc{1};
    bool separate_colour_plane{false};
    u8 bit_depth_luma{8}, bit_depth_chroma{8};
    u32 log2_max_frame_num{4};
    u32 pic_order_cnt_type{0};
    // Picture order count fields (7.4.2.1.1), used by 8.2.1.
    u32 log2_max_poc_lsb{4};
    bool delta_pic_order_always_zero{false};
    i32 offset_for_non_ref_pic{0}, offset_for_top_to_bottom_field{0};
    std::vector<i32> offset_for_ref_frame;
    u32 max_num_ref_frames{0};
    bool gaps_in_frame_num_allowed{false};
    bool frame_mbs_only{true};
    u32 width_mbs{0}, height_map_units{0};
    u32 crop_l{0}, crop_r{0}, crop_t{0}, crop_b{0};
    bool vui_present{false};
    std::optional<std::pair<u32, u32>> sar;
    ColorDescription color;
    std::optional<u32> max_num_reorder_frames, max_dec_frame_buffering;
    bool operator==(const H264Sps&) const = default;
};

struct H264PpsIds {
    u32 pps_id{0};
    u32 sps_id{0};
};

/// The PPS fields a slice header up to dec_ref_pic_marking() depends on
/// (7.3.2.2).
struct H264Pps {
    u32 pps_id{0}, sps_id{0};
    bool entropy_coding_mode{false};
    bool bottom_field_pic_order_in_frame_present{false};
    u32 num_ref_idx_l0_default_active_minus1{0}, num_ref_idx_l1_default_active_minus1{0};
    bool weighted_pred{false};
    u32 weighted_bipred_idc{0};
    bool redundant_pic_cnt_present{false};
    bool operator==(const H264Pps&) const = default;
};

/// nal: one NAL unit (header byte included, emulation prevention intact).
[[nodiscard]] std::optional<H264Sps> parse_h264_sps(std::span<const u8> nal);
[[nodiscard]] std::optional<H264PpsIds> parse_h264_pps_ids(std::span<const u8> nal);
[[nodiscard]] std::optional<H264Pps> parse_h264_pps(std::span<const u8> nal);
/// Coded size, cropping window (7.4.2.1.1 CropUnitX/Y), SAR, colour.
[[nodiscard]] PictureFormat h264_picture_format(const H264Sps& sps);
/// Pictures held for output reordering: max_num_reorder_frames when coded
/// (E.2.1), else the inferred value (0 for the intra-only profiles with
/// constraint_set3_flag, else MaxDpbFrames from Table A-1 MaxDpbMbs);
/// 0 in low-latency mode.
[[nodiscard]] u32 h264_reorder_depth(const H264Sps& sps, bool low_latency);
/// Table A-1 MaxDpbMbs for level_idc (constraint_set3_flag selects level 1b
/// for level_idc 11 in the Baseline/Main/Extended profiles); 0 when unknown.
[[nodiscard]] u32 h264_max_dpb_mbs(const H264Sps& sps);
/// A.3.1 item h): MaxDpbFrames = Min(MaxDpbMbs / (PicWidthInMbs *
/// FrameHeightInMbs), 16); 16 when the level is unknown.
[[nodiscard]] u32 h264_max_dpb_frames(const H264Sps& sps);
[[nodiscard]] inline bool h264_is_idr(u8 nal_type) { return nal_type == 5; }

}  // namespace vitreo::media::codec
