// SPDX-License-Identifier: LGPL-2.1-only
//
// Picture order count. Sources: ITU-T H.264 (08/2021) 7.3.3 slice_header(),
// 7.3.3.1 ref_pic_list_modification(), 7.3.3.2 pred_weight_table(), 7.3.3.3
// dec_ref_pic_marking(), 8.2.1.1-8.2.1.3; ITU-T H.265 (08/2021) 7.3.6.1
// slice_segment_header(), 8.3.1.

#include "media/codec/picture_order.hpp"

#include "media/codec/annexb.hpp"

#include <algorithm>

namespace vitreo::media::codec {

namespace {

// 8-3 / 8-39: PicOrderCntMsb from the previous (msb, lsb).
i64 poc_msb(u32 lsb, u32 prev_lsb, i64 prev_msb, u32 log2_max_lsb) {
    const i64 max = i64{1} << log2_max_lsb;
    const i64 l = lsb, pl = prev_lsb;
    if (l < pl && pl - l >= max / 2) return prev_msb + max;
    if (l > pl && l - pl > max / 2) return prev_msb - max;
    return prev_msb;
}

bool skip_ref_pic_list_modification(BitReader& b) {
    if (!b.flag()) return true;  // ref_pic_list_modification_flag_lX
    for (int n = 0; n < 34; ++n) {
        const u32 idc = b.ue();  // modification_of_pic_nums_idc
        if (b.overrun() || idc > 5) return false;
        if (idc == 3) return true;
        b.ue();  // abs_diff_pic_num_minus1 / long_term_pic_num / abs_diff_view_idx_minus1
    }
    return false;
}

void skip_weights(BitReader& b, u32 count, bool chroma) {
    for (u32 i = 0; i < count && !b.overrun(); ++i) {
        if (b.flag()) {  // luma_weight_lX_flag
            b.se();
            b.se();
        }
        if (chroma && b.flag()) {  // chroma_weight_lX_flag
            for (int j = 0; j < 2; ++j) {
                b.se();
                b.se();
            }
        }
    }
}

}  // namespace

namespace {

// The slice header is a short prefix of the slice: parse from the RBSP of
// the first kPrefix bytes, and only a header longer than that (many
// weighted references) reads the whole NAL.
constexpr usize kPrefix = 512;

template <class F>
auto with_header_rbsp(std::span<const u8> nal, F parse) -> decltype(parse(std::span<const u8>{})) {
    if (nal.size() > kPrefix) {
        const auto head = rbsp_of(nal.first(kPrefix));
        if (auto v = parse(std::span<const u8>(head))) return v;
    }
    const auto all = rbsp_of(nal);
    return parse(std::span<const u8>(all));
}

std::optional<H264SliceOrder> parse_h264_slice_rbsp(std::span<const u8> nal, std::span<const u8> r, const H264Sps& sps,
                                                    const H264Pps& pps) {
    const u8 type = h264_nal_type(nal);
    BitReader b(r, 8);
    H264SliceOrder s;
    s.nal_ref_idc = static_cast<u8>((nal[0] >> 5) & 3);
    s.idr = type == 5;
    b.ue();  // first_mb_in_slice
    const u32 slice_type = b.ue();
    if (b.overrun() || slice_type > 9) return std::nullopt;
    const u32 st = slice_type % 5;  // 0 P, 1 B, 2 I, 3 SP, 4 SI
    if (b.ue() != pps.pps_id) return std::nullopt;
    if (sps.separate_colour_plane) b.u(2);  // colour_plane_id
    s.frame_num = b.u(sps.log2_max_frame_num);
    if (!sps.frame_mbs_only) {
        s.field_pic = b.flag();
        if (s.field_pic) s.bottom_field = b.flag();
    }
    if (s.idr) b.ue();  // idr_pic_id
    if (sps.pic_order_cnt_type == 0) {
        s.poc_lsb = b.u(sps.log2_max_poc_lsb);
        if (pps.bottom_field_pic_order_in_frame_present && !s.field_pic) s.delta_poc_bottom = b.se();
    }
    if (sps.pic_order_cnt_type == 1 && !sps.delta_pic_order_always_zero) {
        s.delta_poc[0] = b.se();
        if (pps.bottom_field_pic_order_in_frame_present && !s.field_pic) s.delta_poc[1] = b.se();
    }
    if (pps.redundant_pic_cnt_present) b.ue();  // redundant_pic_cnt
    const bool p_like = st == 0 || st == 3, bslice = st == 1;
    if (bslice) b.u(1);  // direct_spatial_mv_pred_flag
    u32 l0 = pps.num_ref_idx_l0_default_active_minus1, l1 = pps.num_ref_idx_l1_default_active_minus1;
    if (p_like || bslice) {
        if (b.flag()) {  // num_ref_idx_active_override_flag
            l0 = b.ue();
            if (bslice) l1 = b.ue();
        }
        if (l0 > 31 || l1 > 31) return std::nullopt;
    }
    // ref_pic_list_modification() (nal_unit_type 1 / 5 are never 20 / 21).
    if (st != 2 && st != 4 && !skip_ref_pic_list_modification(b)) return std::nullopt;
    if (bslice && !skip_ref_pic_list_modification(b)) return std::nullopt;
    if ((pps.weighted_pred && p_like) || (pps.weighted_bipred_idc == 1 && bslice)) {
        const u32 chroma_array_type = sps.separate_colour_plane ? 0 : sps.chroma_format_idc;
        b.ue();                              // luma_log2_weight_denom
        if (chroma_array_type != 0) b.ue();  // chroma_log2_weight_denom
        skip_weights(b, l0 + 1, chroma_array_type != 0);
        if (bslice) skip_weights(b, l1 + 1, chroma_array_type != 0);
    }
    if (s.nal_ref_idc != 0) {
        if (s.idr) {
            s.no_output_of_prior_pics = b.flag();
            s.long_term_reference = b.flag();
        } else if (b.flag()) {  // adaptive_ref_pic_marking_mode_flag
            s.adaptive_marking = true;
            for (int n = 0; n < 72; ++n) {
                H264SliceOrder::Mmco m;
                m.op = b.ue();
                if (b.overrun() || m.op > 6) return std::nullopt;
                if (m.op == 0) break;
                if (m.op == 5) s.mmco5 = true;
                if (m.op == 1 || m.op == 3) m.difference_of_pic_nums_minus1 = b.ue();
                if (m.op == 2) m.long_term_pic_num = b.ue();
                if (m.op == 3 || m.op == 6) m.long_term_frame_idx = b.ue();
                if (m.op == 4) m.max_long_term_frame_idx_plus1 = b.ue();
                s.mmco.push_back(m);
            }
        }
    }
    if (b.overrun()) return std::nullopt;
    return s;
}

}  // namespace

std::optional<H264SliceOrder> parse_h264_slice_order(std::span<const u8> nal, const H264Sps& sps, const H264Pps& pps) {
    const u8 type = h264_nal_type(nal);
    if (nal.size() < 2 || (type != 1 && type != 5)) return std::nullopt;
    return with_header_rbsp(nal, [&](std::span<const u8> r) { return parse_h264_slice_rbsp(nal, r, sps, pps); });
}

i64 H264PocState::next(const H264Sps& sps, const H264SliceOrder& s) {
    i64 top = 0, bottom = 0;
    if (sps.pic_order_cnt_type == 0) {
        // 8.2.1.1
        i64 prev_msb = m_prev_msb;
        u32 prev_lsb = m_prev_lsb;
        if (s.idr) {
            prev_msb = 0;
            prev_lsb = 0;
        }
        const i64 msb = poc_msb(s.poc_lsb, prev_lsb, prev_msb, sps.log2_max_poc_lsb);
        top = msb + s.poc_lsb;
        bottom = s.field_pic ? msb + s.poc_lsb : top + s.delta_poc_bottom;
        if (s.nal_ref_idc != 0) {
            // The state the next picture reads as "the previous reference
            // picture"; after operation 5 its counts are relative to itself.
            if (s.mmco5) {
                m_prev_msb = 0;
                m_prev_lsb = s.field_pic && s.bottom_field
                                 ? 0
                                 : static_cast<u32>(s.field_pic ? 0 : top - std::min(top, bottom));
            } else {
                m_prev_msb = msb;
                m_prev_lsb = s.poc_lsb;
            }
        }
    } else {
        // 8.2.1.2 / 8.2.1.3: FrameNumOffset from the previous picture.
        const i64 max_frame_num = i64{1} << sps.log2_max_frame_num;
        i64 offset = 0;
        if (!s.idr) {
            offset = m_prev_frame_num > s.frame_num ? m_prev_frame_num_offset + max_frame_num : m_prev_frame_num_offset;
        }
        if (sps.pic_order_cnt_type == 1) {
            const i64 cycle = static_cast<i64>(sps.offset_for_ref_frame.size());
            i64 abs_frame_num = cycle != 0 ? offset + s.frame_num : 0;
            if (s.nal_ref_idc == 0 && abs_frame_num > 0) --abs_frame_num;
            i64 expected = 0;
            if (abs_frame_num > 0) {
                i64 delta_per_cycle = 0;
                for (i32 o : sps.offset_for_ref_frame) delta_per_cycle += o;
                const i64 cycle_cnt = (abs_frame_num - 1) / cycle;
                const i64 in_cycle = (abs_frame_num - 1) % cycle;
                expected = cycle_cnt * delta_per_cycle;
                for (i64 i = 0; i <= in_cycle; ++i) expected += sps.offset_for_ref_frame[static_cast<usize>(i)];
            }
            if (s.nal_ref_idc == 0) expected += sps.offset_for_non_ref_pic;
            if (!s.field_pic) {
                top = expected + s.delta_poc[0];
                bottom = top + sps.offset_for_top_to_bottom_field + s.delta_poc[1];
            } else if (!s.bottom_field) {
                top = bottom = expected + s.delta_poc[0];
            } else {
                top = bottom = expected + sps.offset_for_top_to_bottom_field + s.delta_poc[0];
            }
        } else {
            const i64 t = s.idr ? 0 : (s.nal_ref_idc == 0 ? 2 * (offset + s.frame_num) - 1 : 2 * (offset + s.frame_num));
            top = bottom = t;
        }
        // 7.4.3: after operation 5 the picture has frame_num 0, and 8.2.1.2
        // resets prevFrameNumOffset.
        m_prev_frame_num = s.mmco5 ? 0 : s.frame_num;
        m_prev_frame_num_offset = s.mmco5 ? 0 : offset;
    }
    if (s.mmco5) return 0;  // tempPicOrderCnt subtracted (8.2.1)
    if (!s.field_pic) return std::min(top, bottom);
    return s.bottom_field ? bottom : top;
}

std::optional<HevcSliceOrder> parse_hevc_slice_order(std::span<const u8> nal, const HevcSps& sps, const HevcPps& pps) {
    if (nal.size() < 3) return std::nullopt;
    const u8 type = hevc_nal_type(nal);
    if (type > 21 || (type > 9 && type < 16)) return std::nullopt;  // VCL types in use (7.4.2.2)
    const u8 tid_plus1 = nal[1] & 7;
    if (tid_plus1 == 0) return std::nullopt;
    return with_header_rbsp(nal, [&](std::span<const u8> r) -> std::optional<HevcSliceOrder> {
        BitReader b(r, 16);
        HevcSliceOrder s;
        s.nal_type = type;
        s.temporal_id = static_cast<u8>(tid_plus1 - 1);
        if (!b.flag()) return std::nullopt;   // first_slice_segment_in_pic_flag
        if (hevc_is_irap(type)) b.u(1);       // no_output_of_prior_pics_flag
        if (b.ue() != pps.pps_id) return std::nullopt;
        // A first slice segment is never dependent and has address 0.
        for (u32 i = 0; i < pps.num_extra_slice_header_bits; ++i) b.u(1);  // slice_reserved_flag
        if (b.ue() > 2) return std::nullopt;  // slice_type
        if (pps.output_flag_present) b.u(1);  // pic_output_flag
        if (sps.separate_colour_plane) b.u(2);  // colour_plane_id
        if (type != 19 && type != 20) s.poc_lsb = b.u(sps.log2_max_poc_lsb);
        if (b.overrun()) return std::nullopt;
        return s;
    });
}

i64 HevcPocState::next(const HevcSps& sps, const HevcSliceOrder& s, bool no_rasl_output) {
    i64 msb = 0;
    if (!(hevc_is_irap(s.nal_type) && no_rasl_output)) {
        const i64 max = i64{1} << sps.log2_max_poc_lsb;
        const u32 prev_lsb = static_cast<u32>(m_prev_tid0_poc & (max - 1));
        const i64 prev_msb = m_prev_tid0_poc - prev_lsb;
        msb = poc_msb(s.poc_lsb, prev_lsb, prev_msb, sps.log2_max_poc_lsb);
    }
    const i64 poc = msb + s.poc_lsb;
    // prevTid0Pic: TemporalId 0 and not RASL, RADL or a sub-layer
    // non-reference picture.
    const bool slnr = s.nal_type <= 14 && (s.nal_type % 2) == 0;
    const bool rasl_radl = s.nal_type >= 6 && s.nal_type <= 9;
    if (s.temporal_id == 0 && !slnr && !rasl_radl) m_prev_tid0_poc = poc;
    return poc;
}

}  // namespace vitreo::media::codec
