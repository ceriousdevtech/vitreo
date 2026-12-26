// SPDX-License-Identifier: LGPL-2.1-only

/// @file h264_decode_model.hpp
/// @brief When the Windows H.264 decoder MFT in D3D11 mode decodes and
/// outputs, and how many texture-array slices it needs: the back-pressure
/// model Vitreo's decoder MFT applies on top of its VideoToolbox decode.
///
/// Recorded on winoracle-gpu (RTX 4080 SUPER, mf_m7_gpu_probe and
/// mf_m7_hold_probe "== M7 hold trace" / "min array"):
///  - ProcessInput never refuses input (30 AUs in, no MF_E_NOTACCEPTING) and
///    the decoder runs behind its input: a picture is decoded only while
///    more than kInputLag (10) access units are waiting, every waiting one
///    at the drain. With that lag every recorded block row of the hold runs
///    replays exactly (feed and drain; h264_m7_720, h264_m7_1080, h264_a,
///    and with MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT 16 on a fresh decoder).
///    The first outputs' timing before the first block varies run to run on
///    Windows (a GPU pipeline); the lag puts them where the blocks need them.
///  - Decoding a picture takes a free slice of the output array; a slice is
///    busy while the DPB (H.264 C.4, h264_dpb.hpp), the decoder's output
///    queue or the application holds its picture. ProcessOutput blocks while
///    none is free; one ProcessOutput decodes until it has an output, so in
///    a drain a release that frees no slice leaves it blocked ("stays
///    blocked").
///  - The array has MaxDpbFrames (A.3.1 h) + 2 + max(5, N) slices, N =
///    MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT when 0..31 (32 and above, and unset,
///    count as 0), read when the array is first made (min 6 -> 13 at
///    1280x720, min 31 -> 38; the M4 runs that set it after the first
///    stream keep 23).

#pragma once

#include <vitreo/common.hpp>

#include "media/codec/h264_dpb.hpp"
#include "media/codec/h264_ps.hpp"
#include "media/codec/picture_order.hpp"

#include <deque>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <vector>

namespace vitreo::media::codec {

/// MaxDpbFrames + 2 + max(5, min) slices (min 0..31, else 0).
[[nodiscard]] u32 h264_d3d_array_slices(u32 max_dpb_frames, std::optional<u32> min_output_samples);

/// Parses access units into DPB pictures (one per primary coded picture:
/// a frame or a field; the second field of a pair keeps its first field's id
/// so a pair is one output).
class H264PictureParser {
public:
    struct Parsed {
        H264DpbPicture pic;
        H264DpbConfig config;
        u32 max_dpb_frames{0};
        bool second_field{false};
    };
    /// Every picture whose first slice (first_mb_in_slice 0) is in @p au.
    /// @p id is the id of the first picture; later ones count on.
    void parse(std::span<const u8> annexb, u64& next_id, std::vector<Parsed>& out);
    /// A discontinuity: the POC state and the open field are forgotten
    /// (parameter sets are kept).
    void reset();

private:
    std::map<u32, H264Sps> m_sps;
    std::map<u32, H264Pps> m_pps;
    H264PocState m_poc;
    // The previous picture when it was a first field (8.2.1: the next one may
    // be its second field).
    bool m_open_field{false};
    bool m_open_bottom{false};
    u32 m_open_frame_num{0};
    u64 m_open_id{0};
};

class H264DecodeModel {
public:
    static constexpr usize kInputLag = 10;

    /// One access unit the host decoder accepted.
    void input(std::span<const u8> annexb);
    /// Something is to decode before an output can come: no output queued,
    /// and more than kInputLag pictures waiting (any at a drain).
    [[nodiscard]] bool needs_decode(bool draining) const;
    /// The pictures holding a slice in the decoder (DPB and output queue).
    [[nodiscard]] std::set<u64> occupied() const;
    /// Decodes the next waiting picture (the caller found a free slice).
    void decode_next();
    /// The next picture to output (its id), or nullopt. At a drain with
    /// nothing left to decode the DPB is flushed first.
    [[nodiscard]] std::optional<u64> take_output(bool draining);
    /// Undo one take_output (the output could not be delivered yet).
    void push_front_output(u64 id) { m_outq.push_front(id); }
    /// Nothing is left: no picture waits, none is queued or in the DPB.
    [[nodiscard]] bool empty() const;
    /// MaxDpbFrames of the active SPS (0 before one).
    [[nodiscard]] u32 max_dpb_frames() const { return m_max_dpb_frames; }
    /// Flush (MFT_MESSAGE_COMMAND_FLUSH): everything dropped.
    void clear();
    /// The drain ended: the next picture starts a new sequence.
    void end_drain();

private:
    H264PictureParser m_parser;
    std::deque<H264PictureParser::Parsed> m_waiting;
    std::deque<u64> m_outq;
    std::optional<H264Dpb> m_dpb;
    u64 m_next_id{1};
    u32 m_max_dpb_frames{0};
    bool m_flushed{false};
};

}  // namespace vitreo::media::codec
