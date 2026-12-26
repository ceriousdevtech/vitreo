// SPDX-License-Identifier: LGPL-2.1-only

/// @file h264_dpb.hpp
/// @brief The H.264 decoded picture buffer of an output-order conforming
/// decoder (ITU-T H.264 Annex C.4) with its reference marking (8.2.5): which
/// decoded pictures occupy frame buffers, and when "bumping" (C.4.5.3)
/// outputs them. A decoder whose output pictures live in a fixed set of
/// surfaces (a D3D11 texture array) cannot reuse a surface while the DPB
/// still holds its picture, so this decides its back-pressure.
///
/// Sources: H.264 (08/2021) 8.2.4.1 (FrameNumWrap, PicNum, LongTermPicNum),
/// 8.2.5.1-8.2.5.4 (IDR marking, gaps in frame_num, sliding window,
/// memory_management_control_operation 1-6), C.4.2 (gaps), C.4.4 (removal
/// before insertion: IDR, no_output_of_prior_pics_flag, operation 5),
/// C.4.5.1-C.4.5.3 (storage of reference / non-reference pictures,
/// bumping), A.3.1 h) and E.2.1 (the DPB size: max_dec_frame_buffering, else
/// MaxDpbFrames).

#pragma once

#include <vitreo/common.hpp>

#include "media/codec/h264_ps.hpp"
#include "media/codec/picture_order.hpp"

#include <optional>
#include <vector>

namespace vitreo::media::codec {

struct H264DpbConfig {
    u32 dpb_size{16};           // frame buffers
    u32 max_num_ref_frames{16};
    u32 log2_max_frame_num{4};
    bool gaps_in_frame_num_allowed{false};
    bool operator==(const H264DpbConfig&) const = default;
};

/// dpb_size: max_dec_frame_buffering when the SPS's VUI codes it (E.2.1),
/// else MaxDpbFrames (A.3.1 h); never 0 (a 0-frame DPB still stores the
/// current reference picture: Max(1, ...), as max_num_ref_frames is in
/// 8.2.5.3).
[[nodiscard]] H264DpbConfig h264_dpb_config(const H264Sps& sps);

/// One decoded picture (a frame or a field), in decoding order.
struct H264DpbPicture {
    u64 id{0};
    /// PicOrderCnt (8.2.1): a frame's Min(Top, Bottom), a field's own; for a
    /// picture with operation 5 the value after it (H264PocState::next).
    i64 poc{0};
    H264SliceOrder slice;
};

class H264Dpb {
public:
    explicit H264Dpb(const H264DpbConfig& config) : m_config(config) {}

    /// A new SPS (a new coded video sequence): the next picture is an IDR.
    void configure(const H264DpbConfig& config) { m_config = config; }
    [[nodiscard]] const H264DpbConfig& config() const { return m_config; }

    /// C.4.2 / C.4.4 / C.4.5 for @p p: the marking, the removals, the
    /// bumping and the storage (or immediate output) of the current picture.
    /// Appends the ids output, in output order.
    void decode(const H264DpbPicture& p, std::vector<u64>& out);
    /// End of the bitstream: bumping until every picture is output (C.4.5.3).
    void flush(std::vector<u64>& out);
    /// A discontinuity (seek, MFT flush): every frame buffer emptied, nothing
    /// output.
    void clear();

    /// The DPB holds picture @p id (for reference or for output).
    [[nodiscard]] bool holds(u64 id) const;
    /// Frame buffers in use.
    [[nodiscard]] u32 fullness() const;
    /// Ids of the pictures held, frame buffer by frame buffer.
    [[nodiscard]] std::vector<u64> held() const;

private:
    struct Field {
        bool present{false};
        bool short_ref{false}, long_ref{false};
        bool output{false};  // needed for output
        u64 id{0};
        i64 poc{0};
        [[nodiscard]] bool ref() const { return short_ref || long_ref; }
    };
    struct Buffer {
        Field f[2];  // top, bottom; a frame fills both with one id
        bool frame{false};
        bool non_existing{false};  // C.4.2 inferred frame
        u32 frame_num{0};
        u32 long_term_frame_idx{0};
        [[nodiscard]] bool used() const;
        [[nodiscard]] bool any_short() const { return f[0].short_ref || f[1].short_ref; }
        [[nodiscard]] bool any_long() const { return f[0].long_ref || f[1].long_ref; }
        [[nodiscard]] bool needs_output() const { return f[0].output || f[1].output; }
    };

    [[nodiscard]] u32 max_frame_num() const { return 1u << m_config.log2_max_frame_num; }
    [[nodiscard]] i64 frame_num_wrap(const Buffer& b, u32 cur_frame_num) const;
    [[nodiscard]] bool full() const;
    void drop_unused();
    /// C.4.5.3: outputs the buffer with the smallest PicOrderCnt among the
    /// pictures needed for output; false when none is.
    bool bump(std::vector<u64>& out);
    void sliding_window();
    void adaptive_marking(const H264DpbPicture& p, std::optional<u32>& current_long_idx);
    void unmark_long_idx(u32 idx, const Buffer* keep_pair_of);
    void gaps(const H264SliceOrder& s, std::vector<u64>& out);

    H264DpbConfig m_config;
    std::vector<Buffer> m_buffers;
    /// MaxLongTermFrameIdx (8.2.5.1, 8.2.5.4.4): nullopt = "no long-term
    /// frame indices".
    std::optional<u32> m_max_long_term_frame_idx;
    u32 m_prev_ref_frame_num{0};
    /// The frame buffer of the previous picture when it was a first field
    /// (the next picture may be its second field), kImmediateField when that
    /// field was output without being stored, kNoField otherwise.
    static constexpr i32 kNoField = -1, kImmediateField = -2;
    static constexpr u64 kNonExisting = ~u64{0};
    i32 m_open_field{kNoField};
    bool m_open_ref{false};
    u32 m_open_frame_num{0}, m_open_parity{0};
    /// The frame_num FrameNumWrap is relative to (the current picture's, or
    /// the inferred frame's during 8.2.5.2).
    u32 m_wrap_base{0};
};

}  // namespace vitreo::media::codec
