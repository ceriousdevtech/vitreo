// SPDX-License-Identifier: LGPL-2.1-only

#include "media/codec/hevc_ps.hpp"

#include "media/codec/annexb.hpp"

#include <algorithm>
#include <vector>

namespace vitreo::media::codec {

namespace {

// Level 6.2 (Table A.8): MaxLumaPs 35651584; A.4.1: pic_width/height <=
// Sqrt(MaxLumaPs * 8) = 16888.
constexpr u32 kMaxSide = 16888;
constexpr u64 kMaxLumaPs = 35651584;

// 7.3.3 profile_tier_level(1, maxNumSubLayersMinus1).
bool parse_ptl(BitReader& b, u32 max_sub_layers_minus1, HevcSps& s) {
    b.u(2);  // general_profile_space
    s.tier = static_cast<u8>(b.u(1));
    s.profile_idc = static_cast<u8>(b.u(5));
    b.u(32);  // general_profile_compatibility_flag[32]
    s.progressive_source = b.flag();
    s.interlaced_source = b.flag();
    b.u(1);   // general_non_packed_constraint_flag
    b.u(1);   // general_frame_only_constraint_flag
    b.skip(43);
    b.u(1);   // general_inbld_flag / reserved
    s.level_idc = static_cast<u8>(b.u(8));
    bool profile_present[8] = {}, level_present[8] = {};
    for (u32 i = 0; i < max_sub_layers_minus1; ++i) {
        profile_present[i] = b.flag();
        level_present[i] = b.flag();
    }
    if (max_sub_layers_minus1 > 0)
        for (u32 i = max_sub_layers_minus1; i < 8; ++i) b.u(2);  // reserved_zero_2bits
    for (u32 i = 0; i < max_sub_layers_minus1; ++i) {
        if (profile_present[i]) b.skip(88);
        if (level_present[i]) b.skip(8);
    }
    return !b.overrun();
}

// 7.3.4 scaling_list_data().
bool skip_scaling_list_data(BitReader& b) {
    for (u32 size_id = 0; size_id < 4; ++size_id) {
        for (u32 matrix_id = 0; matrix_id < 6; matrix_id += (size_id == 3) ? 3 : 1) {
            if (!b.flag()) {  // scaling_list_pred_mode_flag
                const u32 delta = b.ue();  // scaling_list_pred_matrix_id_delta
                if (delta > (size_id == 3 ? matrix_id / 3 : matrix_id)) return false;
            } else {
                const u32 coef = std::min(64u, 1u << (4 + (size_id << 1)));
                if (size_id > 1) {
                    const i32 dc = b.se();  // scaling_list_dc_coef_minus8
                    if (dc < -7 || dc > 247) return false;
                }
                for (u32 i = 0; i < coef; ++i) {
                    const i32 d = b.se();  // scaling_list_delta_coef
                    if (d < -128 || d > 127) return false;
                }
            }
            if (b.overrun()) return false;
        }
    }
    return true;
}

// 7.3.7 st_ref_pic_set(stRpsIdx) as it appears in the SPS; num_delta_pocs
// collects NumDeltaPocs[] (7.4.8) for inter-RPS prediction.
bool skip_st_ref_pic_set(BitReader& b, u32 idx, std::vector<u32>& num_delta_pocs) {
    bool inter = false;
    if (idx != 0) inter = b.flag();  // inter_ref_pic_set_prediction_flag
    if (inter) {
        // In the SPS delta_idx_minus1 is absent (inferred 0): RefRpsIdx = idx - 1.
        b.u(1);                      // delta_rps_sign
        if (b.ue() > 32767) return false;  // abs_delta_rps_minus1
        const u32 ref = num_delta_pocs[idx - 1];
        u32 count = 0;
        for (u32 j = 0; j <= ref; ++j) {
            const bool used = b.flag();
            bool use_delta = true;
            if (!used) use_delta = b.flag();
            if (used || use_delta) ++count;
        }
        if (count > 32) return false;
        num_delta_pocs.push_back(count);
    } else {
        const u32 neg = b.ue(), pos = b.ue();
        if (neg > 16 || pos > 16 || neg + pos > 16) return false;
        for (u32 i = 0; i < neg + pos && !b.overrun(); ++i) {
            if (b.ue() > 32767) return false;  // delta_poc_s0/s1_minus1
            b.u(1);                            // used_by_curr_pic_s0/s1_flag
        }
        num_delta_pocs.push_back(neg + pos);
    }
    return !b.overrun();
}

constexpr std::pair<u32, u32> kSar[17] = {{0, 0},   {1, 1},   {12, 11}, {10, 11}, {16, 11}, {40, 33},
                                          {24, 11}, {20, 11}, {32, 11}, {80, 33}, {18, 11}, {15, 11},
                                          {64, 33}, {160, 99}, {4, 3},  {3, 2},   {2, 1}};

// E.2.1 vui_parameters() through default_display_window: the fields a
// decoder's output format needs. Timing, HRD and bitstream_restriction
// follow and are not read.
bool parse_vui_head(BitReader& b, HevcSps& s) {
    if (b.flag()) {
        const u32 idc = b.u(8);
        if (idc == 255) {
            const u32 w = b.u(16), h = b.u(16);
            if (w && h) s.sar = {{w, h}};
        } else if (idc >= 1 && idc <= 16) {
            s.sar = kSar[idc];
        }
    }
    if (b.flag()) b.u(1);  // overscan_info_present_flag / overscan_appropriate_flag
    if (b.flag()) {
        s.color.signal_type_present = true;
        b.u(3);  // video_format
        s.color.full_range = b.flag();
        if (b.flag()) {
            s.color.description_present = true;
            s.color.primaries = static_cast<u8>(b.u(8));
            s.color.transfer = static_cast<u8>(b.u(8));
            s.color.matrix = static_cast<u8>(b.u(8));
        }
    }
    if (b.flag()) {
        const u32 top = b.ue(), bottom = b.ue();
        if (top > 5 || bottom > 5) return false;
        s.color.chroma_loc_top = static_cast<u8>(top);
    }
    b.u(1);  // neutral_chroma_indication_flag
    s.field_seq = b.flag();
    b.u(1);  // frame_field_info_present_flag
    if (b.flag()) {  // default_display_window_flag
        b.ue();
        b.ue();
        b.ue();
        b.ue();
    }
    return !b.overrun();
}

void sub_wh(u8 chroma, bool separate, u32& sw, u32& sh) {
    // Table 6-1.
    if (chroma == 0 || separate || chroma == 3) sw = sh = 1;
    else if (chroma == 1) sw = sh = 2;
    else sw = 2, sh = 1;
}

}  // namespace

std::optional<HevcSps> parse_hevc_sps(std::span<const u8> nal) {
    if (nal.size() < 4 || hevc_nal_type(nal) != 33) return std::nullopt;
    const auto r = rbsp_of(nal);
    BitReader b(r, 16);  // past nal_unit_header (2 bytes)
    HevcSps s;
    s.vps_id = b.u(4);
    const u32 max_sub_layers_minus1 = b.u(3);
    if (max_sub_layers_minus1 > 6) return std::nullopt;
    s.max_sub_layers = max_sub_layers_minus1 + 1;
    b.u(1);  // sps_temporal_id_nesting_flag
    if (!parse_ptl(b, max_sub_layers_minus1, s)) return std::nullopt;
    s.id = b.ue();
    if (s.id > 15) return std::nullopt;
    const u32 chroma = b.ue();
    if (chroma > 3) return std::nullopt;
    s.chroma_format_idc = static_cast<u8>(chroma);
    if (chroma == 3) s.separate_colour_plane = b.flag();
    s.pic_w = b.ue();
    s.pic_h = b.ue();
    if (b.overrun() || s.pic_w == 0 || s.pic_h == 0 || s.pic_w > kMaxSide || s.pic_h > kMaxSide ||
        u64{s.pic_w} * s.pic_h > kMaxLumaPs)
        return std::nullopt;
    u32 sw = 1, sh = 1;
    sub_wh(s.chroma_format_idc, s.separate_colour_plane, sw, sh);
    if (b.flag()) {  // conformance_window_flag
        s.conf_l = b.ue();
        s.conf_r = b.ue();
        s.conf_t = b.ue();
        s.conf_b = b.ue();
        if ((u64{s.conf_l} + s.conf_r) * sw >= s.pic_w || (u64{s.conf_t} + s.conf_b) * sh >= s.pic_h)
            return std::nullopt;
    }
    const u32 bdl = b.ue(), bdc = b.ue();
    if (bdl > 8 || bdc > 8) return std::nullopt;
    s.bit_depth_luma = static_cast<u8>(8 + bdl);
    s.bit_depth_chroma = static_cast<u8>(8 + bdc);
    const u32 log2_max_poc_lsb_minus4 = b.ue();
    if (log2_max_poc_lsb_minus4 > 12) return std::nullopt;
    s.log2_max_poc_lsb = log2_max_poc_lsb_minus4 + 4;
    const bool ordering_all = b.flag();  // sps_sub_layer_ordering_info_present_flag
    for (u32 i = ordering_all ? 0 : max_sub_layers_minus1; i <= max_sub_layers_minus1; ++i) {
        const u32 dec = b.ue() + 1, reorder = b.ue();
        b.ue();  // sps_max_latency_increase_plus1
        if (dec > 16 || reorder >= dec) return std::nullopt;
        s.max_dec_pic_buffering = dec;
        s.max_num_reorder_pics = reorder;
    }
    const u32 log2_min_cb_minus3 = b.ue(), log2_diff_cb = b.ue();
    const u32 log2_min_tb_minus2 = b.ue(), log2_diff_tb = b.ue();
    if (log2_min_cb_minus3 > 3 || log2_min_cb_minus3 + 3 + log2_diff_cb > 6 || log2_min_tb_minus2 > 3 ||
        log2_min_tb_minus2 + 2 + log2_diff_tb > 5)
        return std::nullopt;
    const u32 min_cb = 1u << (log2_min_cb_minus3 + 3);
    if (s.pic_w % min_cb || s.pic_h % min_cb) return std::nullopt;
    b.ue();  // max_transform_hierarchy_depth_inter
    b.ue();  // max_transform_hierarchy_depth_intra
    if (b.flag()) {                                                     // scaling_list_enabled_flag
        if (b.flag() && !skip_scaling_list_data(b)) return std::nullopt;  // sps_scaling_list_data_present_flag
    }
    b.u(1);  // amp_enabled_flag
    b.u(1);  // sample_adaptive_offset_enabled_flag
    if (b.flag()) {  // pcm_enabled_flag
        b.u(4);
        b.u(4);
        b.ue();
        b.ue();
        b.u(1);
    }
    const u32 num_st = b.ue();
    if (num_st > 64) return std::nullopt;
    std::vector<u32> num_delta_pocs;
    for (u32 i = 0; i < num_st; ++i)
        if (!skip_st_ref_pic_set(b, i, num_delta_pocs)) return std::nullopt;
    if (b.flag()) {  // long_term_ref_pics_present_flag
        const u32 n = b.ue();
        if (n > 32) return std::nullopt;
        for (u32 i = 0; i < n && !b.overrun(); ++i) {
            b.u(log2_max_poc_lsb_minus4 + 4);  // lt_ref_pic_poc_lsb_sps
            b.u(1);                            // used_by_curr_pic_lt_sps_flag
        }
    }
    b.u(1);  // sps_temporal_mvp_enabled_flag
    b.u(1);  // strong_intra_smoothing_enabled_flag
    s.vui_present = b.flag();
    if (s.vui_present && !parse_vui_head(b, s)) return std::nullopt;
    if (b.overrun()) return std::nullopt;
    return s;
}

std::optional<u32> parse_hevc_vps_id(std::span<const u8> nal) {
    if (nal.size() < 3 || hevc_nal_type(nal) != 32) return std::nullopt;
    return static_cast<u32>(nal[2] >> 4);
}

std::optional<HevcPpsIds> parse_hevc_pps_ids(std::span<const u8> nal) {
    if (nal.size() < 3 || hevc_nal_type(nal) != 34) return std::nullopt;
    const auto r = rbsp_of(nal);
    BitReader b(r, 16);
    HevcPpsIds ids;
    ids.pps_id = b.ue();
    ids.sps_id = b.ue();
    if (b.overrun() || ids.pps_id > 63 || ids.sps_id > 15) return std::nullopt;
    return ids;
}

std::optional<HevcPps> parse_hevc_pps(std::span<const u8> nal) {
    if (nal.size() < 3 || hevc_nal_type(nal) != 34) return std::nullopt;
    const auto r = rbsp_of(nal);
    BitReader b(r, 16);
    HevcPps p;
    p.pps_id = b.ue();
    p.sps_id = b.ue();
    if (b.overrun() || p.pps_id > 63 || p.sps_id > 15) return std::nullopt;
    p.dependent_slice_segments_enabled = b.flag();
    p.output_flag_present = b.flag();
    p.num_extra_slice_header_bits = b.u(3);
    if (b.overrun()) return std::nullopt;
    return p;
}

PictureFormat hevc_picture_format(const HevcSps& s) {
    PictureFormat f;
    u32 sw = 1, sh = 1;
    sub_wh(s.chroma_format_idc, s.separate_colour_plane, sw, sh);
    f.coded_width = s.pic_w;
    f.coded_height = s.pic_h;
    f.crop_left = s.conf_l * sw;
    f.crop_top = s.conf_t * sh;
    f.display_width = s.pic_w - (s.conf_l + s.conf_r) * sw;
    f.display_height = s.pic_h - (s.conf_t + s.conf_b) * sh;
    if (s.sar) {
        f.sar_num = s.sar->first;
        f.sar_den = s.sar->second;
    }
    f.bit_depth = s.bit_depth_luma;
    f.chroma_format_idc = s.chroma_format_idc;
    f.progressive = !s.field_seq;
    f.color = s.color;
    return f;
}

u32 hevc_reorder_depth(const HevcSps& s, bool low_latency) { return low_latency ? 0 : s.max_num_reorder_pics; }

}  // namespace vitreo::media::codec
