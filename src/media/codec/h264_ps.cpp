// SPDX-License-Identifier: LGPL-2.1-only

#include "media/codec/h264_ps.hpp"

#include "media/codec/annexb.hpp"

#include <algorithm>

namespace vitreo::media::codec {

namespace {

// Level 6.2 is the largest level of Table A-1: MaxFS 139264 macroblocks and
// A.3.1 item (f)/(g): PicWidthInMbs, FrameHeightInMbs <= Sqrt(MaxFS * 8).
constexpr u32 kMaxFrameMbs = 139264;
constexpr u32 kMaxSideMbs = 1055;

// 7.3.2.1.1 scaling_list(): delta_scale se(v) in -128..127 (7.4.2.1.1).
bool skip_scaling_list(BitReader& b, int size) {
    int last = 8, next = 8;
    for (int j = 0; j < size; ++j) {
        if (next != 0) {
            const i32 delta = b.se();
            if (delta < -128 || delta > 127) return false;
            next = (last + delta + 256) % 256;
        }
        last = next == 0 ? last : next;
    }
    return !b.overrun();
}

// E.1.2 hrd_parameters().
bool skip_hrd(BitReader& b) {
    const u32 cpb_cnt = b.ue() + 1;
    if (cpb_cnt > 32) return false;
    b.u(4);  // bit_rate_scale
    b.u(4);  // cpb_size_scale
    for (u32 i = 0; i < cpb_cnt && !b.overrun(); ++i) {
        b.ue();  // bit_rate_value_minus1
        b.ue();  // cpb_size_value_minus1
        b.u(1);  // cbr_flag
    }
    b.u(5);  // initial_cpb_removal_delay_length_minus1
    b.u(5);  // cpb_removal_delay_length_minus1
    b.u(5);  // dpb_output_delay_length_minus1
    b.u(5);  // time_offset_length
    return !b.overrun();
}

// Table E-1 aspect_ratio_idc 1..16.
constexpr std::pair<u32, u32> kSar[17] = {{0, 0},   {1, 1},   {12, 11}, {10, 11}, {16, 11}, {40, 33},
                                          {24, 11}, {20, 11}, {32, 11}, {80, 33}, {18, 11}, {15, 11},
                                          {64, 33}, {160, 99}, {4, 3},  {3, 2},   {2, 1}};

// E.1.1 vui_parameters().
bool parse_vui(BitReader& b, H264Sps& s) {
    if (b.flag()) {  // aspect_ratio_info_present_flag
        const u32 idc = b.u(8);
        if (idc == 255) {
            const u32 w = b.u(16), h = b.u(16);
            if (w && h) s.sar = {{w, h}};
        } else if (idc >= 1 && idc <= 16) {
            s.sar = kSar[idc];
        }  // 0 unspecified, 17..254 reserved: SAR unspecified
    }
    if (b.flag()) b.u(1);  // overscan_info_present_flag / overscan_appropriate_flag
    if (b.flag()) {        // video_signal_type_present_flag
        s.color.signal_type_present = true;
        b.u(3);  // video_format
        s.color.full_range = b.flag();
        if (b.flag()) {  // colour_description_present_flag
            s.color.description_present = true;
            s.color.primaries = static_cast<u8>(b.u(8));
            s.color.transfer = static_cast<u8>(b.u(8));
            s.color.matrix = static_cast<u8>(b.u(8));
        }
    }
    if (b.flag()) {  // chroma_loc_info_present_flag
        const u32 top = b.ue(), bottom = b.ue();
        if (top > 5 || bottom > 5) return false;
        s.color.chroma_loc_top = static_cast<u8>(top);
    }
    if (b.flag()) {  // timing_info_present_flag
        b.u(32);     // num_units_in_tick
        b.u(32);     // time_scale
        b.u(1);      // fixed_frame_rate_flag
    }
    const bool nal_hrd = b.flag();
    if (nal_hrd && !skip_hrd(b)) return false;
    const bool vcl_hrd = b.flag();
    if (vcl_hrd && !skip_hrd(b)) return false;
    if (nal_hrd || vcl_hrd) b.u(1);  // low_delay_hrd_flag
    b.u(1);                          // pic_struct_present_flag
    if (b.flag()) {                  // bitstream_restriction_flag
        b.u(1);                      // motion_vectors_over_pic_boundaries_flag
        const u32 bytes_denom = b.ue(), bits_denom = b.ue();
        const u32 mv_h = b.ue(), mv_v = b.ue();
        const u32 reorder = b.ue(), dec_buf = b.ue();
        // E.2.1 ranges (log2_max_mv_length_* 0..16 in the 2003 edition,
        // tightened to 15 later; the wider range is accepted).
        if (bytes_denom > 16 || bits_denom > 16 || mv_h > 16 || mv_v > 16) return false;
        if (dec_buf > 16 || reorder > dec_buf) return false;
        s.max_num_reorder_frames = reorder;
        s.max_dec_frame_buffering = dec_buf;
    }
    return !b.overrun();
}

bool is_high_family(u8 profile) {
    // 7.3.2.1.1: profiles that code chroma_format_idc and the bit depths.
    static constexpr u8 k[] = {100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135};
    return std::find(std::begin(k), std::end(k), profile) != std::end(k);
}

}  // namespace

std::optional<H264Sps> parse_h264_sps(std::span<const u8> nal) {
    if (nal.size() < 4 || h264_nal_type(nal) != 7) return std::nullopt;
    const auto r = rbsp_of(nal);
    BitReader b(r, 8);  // past nal_unit_header (1 byte)
    H264Sps s;
    s.profile_idc = static_cast<u8>(b.u(8));
    s.constraint_flags = static_cast<u8>(b.u(8));
    s.level_idc = static_cast<u8>(b.u(8));
    s.id = b.ue();
    if (s.id > 31) return std::nullopt;
    if (is_high_family(s.profile_idc)) {
        const u32 chroma = b.ue();
        if (chroma > 3) return std::nullopt;
        s.chroma_format_idc = static_cast<u8>(chroma);
        if (chroma == 3) s.separate_colour_plane = b.flag();
        const u32 bdl = b.ue(), bdc = b.ue();
        if (bdl > 6 || bdc > 6) return std::nullopt;
        s.bit_depth_luma = static_cast<u8>(8 + bdl);
        s.bit_depth_chroma = static_cast<u8>(8 + bdc);
        b.u(1);          // qpprime_y_zero_transform_bypass_flag
        if (b.flag()) {  // seq_scaling_matrix_present_flag
            for (int i = 0; i < (chroma != 3 ? 8 : 12); ++i)
                if (b.flag() && !skip_scaling_list(b, i < 6 ? 16 : 64)) return std::nullopt;
        }
    }
    const u32 log2_max_frame_num_minus4 = b.ue();
    if (log2_max_frame_num_minus4 > 12) return std::nullopt;
    s.log2_max_frame_num = log2_max_frame_num_minus4 + 4;
    s.pic_order_cnt_type = b.ue();
    if (s.pic_order_cnt_type > 2) return std::nullopt;
    if (s.pic_order_cnt_type == 0) {
        const u32 lsb_minus4 = b.ue();  // log2_max_pic_order_cnt_lsb_minus4
        if (lsb_minus4 > 12) return std::nullopt;
        s.log2_max_poc_lsb = lsb_minus4 + 4;
    } else if (s.pic_order_cnt_type == 1) {
        s.delta_pic_order_always_zero = b.flag();
        s.offset_for_non_ref_pic = b.se();
        s.offset_for_top_to_bottom_field = b.se();
        const u32 cycle = b.ue();  // num_ref_frames_in_pic_order_cnt_cycle
        if (cycle > 255) return std::nullopt;
        for (u32 i = 0; i < cycle && !b.overrun(); ++i) s.offset_for_ref_frame.push_back(b.se());
    }
    s.max_num_ref_frames = b.ue();
    if (s.max_num_ref_frames > 16) return std::nullopt;
    s.gaps_in_frame_num_allowed = b.flag();
    s.width_mbs = b.ue() + 1;
    s.height_map_units = b.ue() + 1;
    s.frame_mbs_only = b.flag();
    if (!s.frame_mbs_only) b.u(1);  // mb_adaptive_frame_field_flag
    b.u(1);                         // direct_8x8_inference_flag
    if (b.overrun()) return std::nullopt;
    const u32 frame_h_mbs = s.height_map_units * (s.frame_mbs_only ? 1 : 2);
    if (s.width_mbs > kMaxSideMbs || frame_h_mbs > kMaxSideMbs || s.width_mbs * frame_h_mbs > kMaxFrameMbs)
        return std::nullopt;
    if (b.flag()) {  // frame_cropping_flag
        s.crop_l = b.ue();
        s.crop_r = b.ue();
        s.crop_t = b.ue();
        s.crop_b = b.ue();
        // 7.4.2.1.1: the window stays inside the frame.
        const bool mono = s.chroma_format_idc == 0 || s.separate_colour_plane;
        const u32 cux = mono ? 1 : (s.chroma_format_idc == 3 ? 1 : 2);
        const u32 cuy = (mono ? 1 : (s.chroma_format_idc == 1 ? 2 : 1)) * (s.frame_mbs_only ? 1 : 2);
        const u64 cw = u64{s.crop_l} + s.crop_r, ch = u64{s.crop_t} + s.crop_b;
        if (cw * cux >= u64{s.width_mbs} * 16 || ch * cuy >= u64{frame_h_mbs} * 16) return std::nullopt;
    }
    s.vui_present = b.flag();
    if (s.vui_present && !parse_vui(b, s)) return std::nullopt;
    if (b.overrun()) return std::nullopt;
    return s;
}

std::optional<H264PpsIds> parse_h264_pps_ids(std::span<const u8> nal) {
    if (nal.size() < 2 || h264_nal_type(nal) != 8) return std::nullopt;
    const auto r = rbsp_of(nal);
    BitReader b(r, 8);
    H264PpsIds ids;
    ids.pps_id = b.ue();
    ids.sps_id = b.ue();
    if (b.overrun() || ids.pps_id > 255 || ids.sps_id > 31) return std::nullopt;
    return ids;
}

std::optional<H264Pps> parse_h264_pps(std::span<const u8> nal) {
    if (nal.size() < 2 || h264_nal_type(nal) != 8) return std::nullopt;
    const auto r = rbsp_of(nal);
    BitReader b(r, 8);
    H264Pps p;
    p.pps_id = b.ue();
    p.sps_id = b.ue();
    if (b.overrun() || p.pps_id > 255 || p.sps_id > 31) return std::nullopt;
    p.entropy_coding_mode = b.flag();
    p.bottom_field_pic_order_in_frame_present = b.flag();
    const u32 groups_minus1 = b.ue();
    if (groups_minus1 > 7) return std::nullopt;
    if (groups_minus1 > 0) {
        const u32 map_type = b.ue();
        if (map_type == 0) {
            for (u32 i = 0; i <= groups_minus1; ++i) b.ue();  // run_length_minus1
        } else if (map_type == 2) {
            for (u32 i = 0; i < groups_minus1; ++i) {
                b.ue();  // top_left
                b.ue();  // bottom_right
            }
        } else if (map_type >= 3 && map_type <= 5) {
            b.u(1);  // slice_group_change_direction_flag
            b.ue();  // slice_group_change_rate_minus1
        } else if (map_type == 6) {
            const u32 units = b.ue() + 1;  // pic_size_in_map_units_minus1
            if (units > kMaxFrameMbs) return std::nullopt;
            u32 bits = 0;
            while ((1u << bits) < groups_minus1 + 1) ++bits;  // Ceil(Log2(num_slice_groups_minus1 + 1))
            for (u32 i = 0; i < units && !b.overrun(); ++i) b.u(bits);
        } else if (map_type > 6) {
            return std::nullopt;
        }
    }
    p.num_ref_idx_l0_default_active_minus1 = b.ue();
    p.num_ref_idx_l1_default_active_minus1 = b.ue();
    if (p.num_ref_idx_l0_default_active_minus1 > 31 || p.num_ref_idx_l1_default_active_minus1 > 31) return std::nullopt;
    p.weighted_pred = b.flag();
    p.weighted_bipred_idc = b.u(2);
    if (p.weighted_bipred_idc > 2) return std::nullopt;
    b.se();  // pic_init_qp_minus26
    b.se();  // pic_init_qs_minus26
    b.se();  // chroma_qp_index_offset
    b.u(1);  // deblocking_filter_control_present_flag
    b.u(1);  // constrained_intra_pred_flag
    p.redundant_pic_cnt_present = b.flag();
    if (b.overrun()) return std::nullopt;
    return p;
}

PictureFormat h264_picture_format(const H264Sps& s) {
    PictureFormat f;
    const u32 frame_h_mbs = s.height_map_units * (s.frame_mbs_only ? 1 : 2);
    f.coded_width = s.width_mbs * 16;
    f.coded_height = frame_h_mbs * 16;
    // 7.4.2.1.1 CropUnitX / CropUnitY.
    const bool mono = s.chroma_format_idc == 0 || s.separate_colour_plane;
    const u32 cux = mono ? 1 : (s.chroma_format_idc == 3 ? 1 : 2);
    const u32 cuy = (mono ? 1 : (s.chroma_format_idc == 1 ? 2 : 1)) * (s.frame_mbs_only ? 1 : 2);
    f.crop_left = s.crop_l * cux;
    f.crop_top = s.crop_t * cuy;
    f.display_width = f.coded_width - (s.crop_l + s.crop_r) * cux;
    f.display_height = f.coded_height - (s.crop_t + s.crop_b) * cuy;
    if (s.sar) {
        f.sar_num = s.sar->first;
        f.sar_den = s.sar->second;
    }
    f.bit_depth = s.bit_depth_luma;
    f.chroma_format_idc = s.chroma_format_idc;
    f.progressive = s.frame_mbs_only;
    f.color = s.color;
    return f;
}

u32 h264_max_dpb_mbs(const H264Sps& s) {
    const bool level_1b = s.level_idc == 9 ||
                          (s.level_idc == 11 && (s.constraint_flags & 0x10) &&
                           (s.profile_idc == 66 || s.profile_idc == 77 || s.profile_idc == 88));
    if (level_1b) return 396;
    switch (s.level_idc) {
        case 10: return 396;
        case 11: return 900;
        case 12:
        case 13:
        case 20: return 2376;
        case 21: return 4752;
        case 22:
        case 30: return 8100;
        case 31: return 18000;
        case 32: return 20480;
        case 40:
        case 41: return 32768;
        case 42: return 34816;
        case 50: return 110400;
        case 51:
        case 52: return 184320;
        case 60:
        case 61:
        case 62: return 696320;
        default: return 0;
    }
}

u32 h264_reorder_depth(const H264Sps& s, bool low_latency) {
    if (low_latency) return 0;
    if (s.max_num_reorder_frames) return *s.max_num_reorder_frames;
    // E.2.1 inference: 0 for profile_idc 44, 86, 100, 110, 122, 244 with
    // constraint_set3_flag 1 (intra-only), else MaxDpbFrames.
    const bool set3 = (s.constraint_flags & 0x10) != 0;
    if (set3 && (s.profile_idc == 44 || s.profile_idc == 86 || s.profile_idc == 100 || s.profile_idc == 110 ||
                 s.profile_idc == 122 || s.profile_idc == 244))
        return 0;
    return h264_max_dpb_frames(s);
}

u32 h264_max_dpb_frames(const H264Sps& s) {
    // FrameHeightInMbs = (2 - frame_mbs_only_flag) * PicHeightInMapUnits (7-18).
    const u32 frame_mbs = s.width_mbs * s.height_map_units * (s.frame_mbs_only ? 1 : 2);
    const u32 max_dpb_mbs = h264_max_dpb_mbs(s);
    if (frame_mbs == 0 || max_dpb_mbs == 0) return 16;
    return std::min(max_dpb_mbs / frame_mbs, 16u);
}

}  // namespace vitreo::media::codec
