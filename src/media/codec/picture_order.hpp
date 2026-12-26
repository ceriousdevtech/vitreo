// SPDX-License-Identifier: LGPL-2.1-only

/// @file picture_order.hpp
/// @brief Picture order count from the slice headers: H.264 8.2.1 (types 0,
/// 1 and 2, with memory_management_control_operation 5) and HEVC 8.3.1
/// (prevTid0Pic, NoRaslOutputFlag). A decoder whose input carries no
/// presentation times outputs in this order (C.4.5.3 / C.5.2.2 bumping).

#pragma once

#include "media/codec/h264_ps.hpp"
#include "media/codec/hevc_ps.hpp"

#include <optional>
#include <span>
#include <vector>

namespace vitreo::media::codec {

/// The H.264 slice header fields 8.2.1 reads (7.3.3, 7.3.3.3).
struct H264SliceOrder {
    u8 nal_ref_idc{0};
    bool idr{false};
    u32 frame_num{0};
    bool field_pic{false}, bottom_field{false};
    u32 poc_lsb{0};
    i32 delta_poc_bottom{0};
    i32 delta_poc[2]{0, 0};
    bool mmco5{false};  // dec_ref_pic_marking() holds operation 5
    // dec_ref_pic_marking() (7.3.3.3), read by the DPB (8.2.5, C.4).
    bool no_output_of_prior_pics{false};  // IDR
    bool long_term_reference{false};      // IDR
    bool adaptive_marking{false};         // adaptive_ref_pic_marking_mode_flag
    struct Mmco {
        u32 op{0};
        u32 difference_of_pic_nums_minus1{0};  // ops 1, 3
        u32 long_term_pic_num{0};              // op 2
        u32 long_term_frame_idx{0};            // ops 3, 6
        u32 max_long_term_frame_idx_plus1{0};  // op 4
        bool operator==(const Mmco&) const = default;
    };
    std::vector<Mmco> mmco;  // in bitstream order, without the terminating 0
};

/// Parse the first slice of a picture (nal_unit_type 1 or 5) up to the end
/// of dec_ref_pic_marking(). nullopt when the slice does not parse.
[[nodiscard]] std::optional<H264SliceOrder> parse_h264_slice_order(std::span<const u8> nal, const H264Sps& sps,
                                                                   const H264Pps& pps);

/// 8.2.1 state across pictures in decoding order.
class H264PocState {
public:
    /// PicOrderCnt(CurrPic) (8-1): the frame's Min(TopFieldOrderCnt,
    /// BottomFieldOrderCnt) or the field's own count. After a picture with
    /// memory_management_control_operation 5 this is the value 8.2.1 sets
    /// after decoding it (tempPicOrderCnt subtracted, i.e. 0 for a frame).
    i64 next(const H264Sps& sps, const H264SliceOrder& s);
    void reset() { *this = H264PocState{}; }

private:
    // Type 0: the previous reference picture.
    i64 m_prev_msb{0};
    u32 m_prev_lsb{0};
    // Types 1 and 2: the previous picture.
    u32 m_prev_frame_num{0};
    i64 m_prev_frame_num_offset{0};
    // A picture with operation 5 stores its post-operation values here
    // (prevPicOrderCntMsb 0, prevPicOrderCntLsb its TopFieldOrderCnt or 0,
    // prevFrameNum 0, prevFrameNumOffset 0).
};

/// The HEVC slice segment header fields 8.3.1 reads (7.3.6.1).
struct HevcSliceOrder {
    u8 nal_type{0};
    u8 temporal_id{0};
    u32 poc_lsb{0};  // 0 for IDR
};

/// Parse the first slice segment of a picture (first_slice_segment_in_pic_flag
/// set). nullopt otherwise or when it does not parse.
[[nodiscard]] std::optional<HevcSliceOrder> parse_hevc_slice_order(std::span<const u8> nal, const HevcSps& sps,
                                                                   const HevcPps& pps);

/// 8.3.1 state across pictures in decoding order.
class HevcPocState {
public:
    /// PicOrderCntVal; no_rasl_output is NoRaslOutputFlag of an IRAP picture.
    i64 next(const HevcSps& sps, const HevcSliceOrder& s, bool no_rasl_output);
    void reset() { m_prev_tid0_poc = 0; }

private:
    i64 m_prev_tid0_poc{0};
};

}  // namespace vitreo::media::codec
