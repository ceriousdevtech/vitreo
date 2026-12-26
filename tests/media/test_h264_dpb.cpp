// SPDX-License-Identifier: LGPL-2.1-only
//
// The H.264 DPB of Annex C.4 with 8.2.5 marking
// (src/media/codec/h264_dpb.hpp). Hand-built picture sequences check each
// rule from the spec; the generated M7 streams replay winoracle-gpu's hold
// runs (tests/oracle_data/mf_m7_gpu_probe{64,32}.expected, "== M7 D3D video
// more"): the H.264 decoder's D3D11 output array has MaxDpbFrames + 7 slices,
// a slice is busy while the DPB or the application holds its picture, and
// ProcessOutput blocks when the next picture finds no free slice.

#include "media/mf_test_media.hpp"

#include "media/codec/annexb.hpp"
#include "media/codec/h264_decode_model.hpp"
#include "media/codec/h264_dpb.hpp"

#include <gtest/gtest.h>

#include <deque>
#include <fstream>
#include <map>
#include <set>
#include <string>

using namespace vitreo;
using namespace vitreo::media::codec;
using vitreo::mediatest::cached;
using vitreo::mediatest::EsStream;

namespace {

H264DpbPicture frame(u64 id, i64 poc, u32 frame_num, bool ref, bool idr = false) {
    H264DpbPicture p;
    p.id = id;
    p.poc = poc;
    p.slice.nal_ref_idc = ref ? 2 : 0;
    p.slice.idr = idr;
    p.slice.frame_num = frame_num;
    return p;
}

H264DpbPicture with_mmco(H264DpbPicture p, std::vector<H264SliceOrder::Mmco> ops) {
    p.slice.adaptive_marking = true;
    for (const auto& o : ops) p.slice.mmco5 |= o.op == 5;
    p.slice.mmco = std::move(ops);
    return p;
}

H264DpbConfig config(u32 dpb, u32 refs, bool gaps = false) {
    H264DpbConfig c;
    c.dpb_size = dpb;
    c.max_num_ref_frames = refs;
    c.log2_max_frame_num = 4;
    c.gaps_in_frame_num_allowed = gaps;
    return c;
}

std::vector<u64> run(H264Dpb& d, std::initializer_list<H264DpbPicture> pics) {
    std::vector<u64> out;
    for (const auto& p : pics) d.decode(p, out);
    return out;
}

TEST(MediaH264Dpb, SlidingWindowMarksTheOldestShortTermUnused) {
    // 8.2.5.3: Max(max_num_ref_frames, 1) = 2 references; the third P
    // marks frame 1 unused. C.4.5.1: the DPB (3) is full at P3, bumping
    // outputs frame 0 (not a reference since P2) and empties its buffer.
    H264Dpb d(config(3, 2));
    EXPECT_EQ(run(d, {frame(0, 0, 0, true, true), frame(1, 2, 1, true), frame(2, 4, 2, true)}), std::vector<u64>{});
    EXPECT_EQ(run(d, {frame(3, 6, 3, true)}), std::vector<u64>{0});
    EXPECT_FALSE(d.holds(0));
    EXPECT_TRUE(d.holds(1));  // needed for output, no longer a reference
    EXPECT_EQ(d.fullness(), 3u);
    std::vector<u64> out;
    d.flush(out);
    EXPECT_EQ(out, (std::vector<u64>{1, 2, 3}));
    EXPECT_EQ(d.fullness(), 0u);
}

TEST(MediaH264Dpb, NonReferencePictureBumpsOnlyWhatPrecedesItThenOutputsAtOnce) {
    // C.4.5.3 / C.4.5.2: DPB of 2 holding I0 and P8 (both references): the
    // non-reference b2 bumps I0 (which precedes it; I0 stays as a
    // reference), the DPB is still full and nothing else precedes b2, so b2
    // is output at once and never stored.
    H264Dpb d(config(2, 2));
    EXPECT_EQ(run(d, {frame(0, 0, 0, true, true), frame(8, 8, 1, true)}), std::vector<u64>{});
    EXPECT_EQ(run(d, {frame(2, 2, 2, false)}), (std::vector<u64>{0, 2}));
    EXPECT_FALSE(d.holds(2));
    EXPECT_TRUE(d.holds(0));
    std::vector<u64> out;
    d.flush(out);
    EXPECT_EQ(out, std::vector<u64>{8});
}

TEST(MediaH264Dpb, NonReferencePictureIsStoredWhileABufferIsEmpty) {
    H264Dpb d(config(3, 2));
    EXPECT_EQ(run(d, {frame(0, 0, 0, true, true), frame(8, 8, 1, true), frame(2, 2, 2, false)}), std::vector<u64>{});
    EXPECT_TRUE(d.holds(2));
}

TEST(MediaH264Dpb, Mmco1MarksAShortTermFrameUnused) {
    // 8.2.5.4.1: picNumX = CurrPicNum - (difference_of_pic_nums_minus1 + 1)
    // = 2 - 2 = 0: the IDR frame. At P3 bumping outputs it and its buffer
    // empties.
    H264Dpb d(config(3, 4));
    EXPECT_EQ(run(d, {frame(0, 0, 0, true, true), frame(1, 2, 1, true),
                      with_mmco(frame(2, 4, 2, true), {{.op = 1, .difference_of_pic_nums_minus1 = 1}}),
                      frame(3, 6, 3, true)}),
              std::vector<u64>{0});
    EXPECT_EQ(d.fullness(), 3u);
    // Without the operation the three references keep every buffer: bumping
    // outputs them all and the current frame is stored over the size.
    H264Dpb e(config(3, 4));
    EXPECT_EQ(run(e, {frame(0, 0, 0, true, true), frame(1, 2, 1, true), frame(2, 4, 2, true), frame(3, 6, 3, true)}),
              (std::vector<u64>{0, 1, 2}));
}

TEST(MediaH264Dpb, Mmco3ThenMmco2) {
    // 8.2.5.4.3: picNumX 0 (the IDR frame) becomes long-term index 0;
    // 8.2.5.4.2: LongTermPicNum 0 marks it unused.
    H264Dpb d(config(3, 4));
    EXPECT_EQ(run(d, {frame(0, 0, 0, true, true),
                      with_mmco(frame(1, 2, 1, true),
                                {{.op = 4, .max_long_term_frame_idx_plus1 = 1},
                                 {.op = 3, .difference_of_pic_nums_minus1 = 0, .long_term_frame_idx = 0}}),
                      with_mmco(frame(2, 4, 2, true), {{.op = 2, .long_term_pic_num = 0}}), frame(3, 6, 3, true)}),
              std::vector<u64>{0});
}

TEST(MediaH264Dpb, Mmco6ThenMmco4) {
    // 8.2.5.4.6: P1 itself becomes long-term index 0; 8.2.5.4.4 with
    // max_long_term_frame_idx_plus1 0 then marks every long-term unused.
    H264Dpb d(config(3, 4));
    EXPECT_EQ(run(d, {frame(0, 0, 0, true, true),
                      with_mmco(frame(1, 2, 1, true),
                                {{.op = 4, .max_long_term_frame_idx_plus1 = 1}, {.op = 6, .long_term_frame_idx = 0}}),
                      with_mmco(frame(2, 4, 2, true), {{.op = 4, .max_long_term_frame_idx_plus1 = 0}}),
                      frame(3, 6, 3, true)}),
              (std::vector<u64>{0, 1}));  // I0 stays a reference; P1 (unused now) empties its buffer
    EXPECT_TRUE(d.holds(0));
    EXPECT_FALSE(d.holds(1));
}

TEST(MediaH264Dpb, Mmco5EmptiesTheDpbByBumping) {
    // C.4.4: operation 5 (no_output_of_prior_pics_flag inferred 0) outputs
    // every prior picture first; the picture itself then has frame_num 0
    // and the POC its caller passes (8.2.1: 0 for a frame).
    H264Dpb d(config(4, 4));
    EXPECT_EQ(run(d, {frame(0, 0, 0, true, true), frame(4, 4, 1, true), frame(2, 2, 2, false),
                      with_mmco(frame(9, 0, 3, true), {{.op = 5}})}),
              (std::vector<u64>{0, 2, 4}));
    EXPECT_EQ(d.held(), std::vector<u64>{9});
    // The next picture's frame_num 1 follows PrevRefFrameNum 0 (no gap).
    EXPECT_EQ(run(d, {frame(10, 2, 1, true)}), std::vector<u64>{});
    EXPECT_EQ(d.fullness(), 2u);
}

TEST(MediaH264Dpb, IdrOutputsOrDiscardsPriorPictures) {
    // C.4.4: an IDR picture empties the DPB, by bumping, or without output
    // when no_output_of_prior_pics_flag is 1.
    H264Dpb d(config(4, 4));
    EXPECT_EQ(run(d, {frame(0, 0, 0, true, true), frame(4, 4, 1, true), frame(2, 2, 2, false),
                      frame(5, 0, 0, true, true)}),
              (std::vector<u64>{0, 2, 4}));
    H264Dpb e(config(4, 4));
    H264DpbPicture idr = frame(5, 0, 0, true, true);
    idr.slice.no_output_of_prior_pics = true;
    EXPECT_EQ(run(e, {frame(0, 0, 0, true, true), frame(4, 4, 1, true), frame(2, 2, 2, false), idr}),
              std::vector<u64>{});
    EXPECT_EQ(e.held(), std::vector<u64>{5});
}

TEST(MediaH264Dpb, GapsInFrameNumInferNonExistingFrames) {
    // 8.2.5.2 / C.4.2: frame_num 0 then 3 with gaps allowed: non-existing
    // frames 1 and 2 enter by the sliding window (2 references: frame 2
    // marks the IDR unused, the current P marks frame 1 unused), take frame
    // buffers and are never output.
    H264Dpb d(config(3, 2, true));
    EXPECT_EQ(run(d, {frame(0, 0, 0, true, true), frame(3, 6, 3, true)}), std::vector<u64>{});
    EXPECT_EQ(d.fullness(), 3u);  // I0 (output), non-existing 2, P3
    EXPECT_EQ(d.held(), (std::vector<u64>{0, 3}));
    std::vector<u64> out;
    d.flush(out);
    EXPECT_EQ(out, (std::vector<u64>{0, 3}));
    // Without gaps allowed nothing is inferred.
    H264Dpb e(config(3, 2, false));
    EXPECT_EQ(run(e, {frame(0, 0, 0, true, true), frame(3, 6, 3, true)}), std::vector<u64>{});
    EXPECT_EQ(e.fullness(), 2u);
}

TEST(MediaH264Dpb, ComplementaryFieldPairSharesOneFrameBuffer) {
    // C.4.5.1: the second field of a complementary reference field pair is
    // stored in its first field's frame buffer; the pair is output together
    // (C.4.5.3).
    H264Dpb d(config(2, 2));
    H264DpbPicture top = frame(1, 0, 0, true, true);
    top.slice.field_pic = true;
    H264DpbPicture bottom = frame(2, 1, 0, true);
    bottom.slice.field_pic = true;
    bottom.slice.bottom_field = true;
    EXPECT_EQ(run(d, {top, bottom}), std::vector<u64>{});
    EXPECT_EQ(d.fullness(), 1u);
    EXPECT_EQ(d.held(), (std::vector<u64>{1, 2}));
    std::vector<u64> out;
    d.flush(out);
    EXPECT_EQ(out, (std::vector<u64>{1, 2}));
}

TEST(MediaH264Dpb, ConfigFromTheSps) {
    // A.3.1 h: MaxDpbFrames = Min(MaxDpbMbs / (PicWidthInMbs *
    // FrameHeightInMbs), 16); level 3.1 at 1280x720 = 18000 / 3600 = 5,
    // level 4.0 at 1920x1088 = 32768 / 8160 = 4 (recorded arrays 12 and 11
    // = MaxDpbFrames + 7).
    for (const auto& [name, size] : {std::pair{"h264_m7_720", 5u}, std::pair{"h264_m7_1080", 4u}}) {
        const EsStream& s = cached(name);
        bool found = false;
        for (auto nal : split_annexb(std::span<const u8>(s.bytes))) {
            if (h264_nal_type(nal) != 7) continue;
            auto sps = parse_h264_sps(nal);
            ASSERT_TRUE(sps);
            EXPECT_EQ(h264_dpb_config(*sps).dpb_size, size) << name;
            found = true;
            break;
        }
        EXPECT_TRUE(found);
    }
}

// ---- winoracle-gpu hold runs (H264DecodeModel) ------------------------------

/// The probe's traced hold run (mf_m7_d3d_probe.c t_hold): each AU in, then
/// ProcessOutput until it needs input; every output is kept; a ProcessOutput
/// that blocks gets the oldest kept output released and, when it is still
/// blocked 2 s later, the run ends ("stays blocked"). The decoder is the
/// model: one ProcessOutput decodes (a free slice each) until it has an
/// output; it blocks while no slice is free.
struct SimRun {
    std::vector<std::string> rows;
    usize outputs{0};
};
SimRun hold_sim(const char* name, std::optional<u32> min) {
    const EsStream& s = cached(name);
    H264DecodeModel model;
    std::deque<u64> held;
    SimRun r;
    u32 slices = 0;
    const auto fits = [&] {
        std::set<u64> busy = model.occupied();
        busy.insert(held.begin(), held.end());
        return busy.size() + 1 <= slices;
    };
    bool draining = false;
    // false: the run ended.
    const auto pulls = [&](const std::string& at) {
        for (int pull = 0; pull < 64; ++pull) {
            bool blocked = false;
            while (model.needs_decode(draining)) {
                if (slices == 0) {
                    model.decode_next();  // the array is made at the first decode
                    slices = h264_d3d_array_slices(model.max_dpb_frames(), min);
                    continue;
                }
                if (!fits()) {
                    if (blocked) {
                        r.rows.push_back("stays blocked");
                        return false;
                    }
                    blocked = true;
                    r.rows.push_back(at + "blocks outputs=" + std::to_string(r.outputs) +
                                     " held=" + std::to_string(held.size()));
                    held.pop_front();
                    if (!fits()) {
                        r.rows.push_back("stays blocked");
                        return false;
                    }
                }
                model.decode_next();
            }
            auto id = model.take_output(draining);
            if (!id) return true;
            held.push_back(*id);
            ++r.outputs;
        }
        return true;
    };
    for (usize i = 0; i < s.aus.size(); ++i) {
        model.input(std::span<const u8>(s.bytes.data() + s.aus[i].offset, s.aus[i].size));
        if (!pulls("AU " + std::to_string(i) + " ")) return r;
    }
    draining = true;
    for (int k = 0; k < 40; ++k) {
        const usize before = r.outputs;
        if (!pulls("drain ")) return r;
        if (r.outputs == before) break;
    }
    r.rows.push_back("end outputs=" + std::to_string(r.outputs));
    return r;
}

/// The recorded rows of one traced run, in the simulator's words.
std::vector<std::string> recorded_trace(const std::string& file, const std::string& tag) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/" + file, std::ios::binary);
    EXPECT_TRUE(in.good()) << file;
    std::vector<std::string> rows;
    std::string line, at;
    const std::string pre = "trace " + tag + " ";
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind(pre, 0) != 0) continue;
        const std::string rest = line.substr(pre.size());
        if (rest.rfind("AU ", 0) == 0) {
            at = rest.substr(0, rest.find(" key=")) + " ";
        } else if (rest.rfind("drain ->", 0) == 0) {
            at = "drain ";
        } else if (auto b = rest.find("blocks outputs="); b != std::string::npos) {
            rows.push_back(at + rest.substr(b));
        } else if (rest.find("stays blocked") != std::string::npos) {
            rows.push_back("stays blocked");
        } else if (rest.rfind("end outputs=", 0) == 0) {
            rows.push_back(rest);
        }
    }
    return rows;
}

TEST(MediaH264DecodeModel, ArraySlices) {
    // mf_m7_hold_probe64 "min array": MaxDpbFrames 5 (h264_m7_720) and 16 (h264_a).
    EXPECT_EQ(h264_d3d_array_slices(5, std::nullopt), 12u);
    EXPECT_EQ(h264_d3d_array_slices(5, 0u), 12u);
    EXPECT_EQ(h264_d3d_array_slices(5, 5u), 12u);
    EXPECT_EQ(h264_d3d_array_slices(5, 6u), 13u);
    EXPECT_EQ(h264_d3d_array_slices(5, 16u), 23u);
    EXPECT_EQ(h264_d3d_array_slices(5, 31u), 38u);
    EXPECT_EQ(h264_d3d_array_slices(5, 32u), 12u);
    EXPECT_EQ(h264_d3d_array_slices(5, 0xffffffffu), 12u);
    EXPECT_EQ(h264_d3d_array_slices(16, std::nullopt), 23u);
    EXPECT_EQ(h264_d3d_array_slices(16, 24u), 42u);
}

TEST(MediaH264DecodeModel, HoldTracesReplayWinoracleGpu) {
    // Every block row of mf_m7_hold_probe{64,32} "== M7 hold trace", at the
    // same AU with the same output and held counts, the drains' "stays
    // blocked" included: mode 0 = after the d_codec prefix, mode 1 = a fresh
    // decoder, mode 2 = a fresh decoder with MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT 16.
    for (const char* bits : {"64", "32"}) {
        for (const char* name : {"h264_m7_720", "h264_m7_1080", "h264_a"}) {
            for (int mode = 0; mode < 3; ++mode) {
                const std::string tag = std::string(name) + " mode=" + std::to_string(mode);
                SCOPED_TRACE(tag + " " + bits);
                const auto want = recorded_trace(std::string("mf_m7_hold_probe") + bits + ".expected", tag);
                ASSERT_FALSE(want.empty());
                const auto got = hold_sim(name, mode == 2 ? std::optional<u32>(16u) : std::nullopt);
                EXPECT_EQ(got.rows, want);
            }
        }
    }
}

std::vector<std::string> recorded_hold_blocks(const std::string& file, const char* name) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/" + file, std::ios::binary);
    EXPECT_TRUE(in.good()) << file;
    const std::string pre = std::string("H264 ") + name + " hold ";
    std::vector<std::string> rows;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind(pre, 0) != 0 || line.find("min=") != std::string::npos) continue;
        const std::string rest = line.substr(pre.size());
        const bool drain = rest.rfind("drain ", 0) == 0;
        if (auto b = rest.find("ProcessOutput after "); b != std::string::npos && rest.find(": blocks") != std::string::npos)
            rows.push_back(std::string(drain ? "drain " : "") + "blocks " + rest.substr(b + 20, rest.find(" outputs") - b - 20));
        else if (rest.find("stays blocked") != std::string::npos)
            rows.push_back("stays blocked");
    }
    return rows;
}

TEST(MediaH264DecodeModel, HoldRunsReplayWinoracleGpu) {
    // mf_m7_gpu_probe "== M7 D3D video more": "H264 h264_m7_720 hold
    // ProcessOutput after 8 outputs: blocks" ... "hold drain ProcessOutput
    // stays blocked"; mf_m4_d3d_video_probe "H264 h264_a hold drain
    // ProcessOutput after 12 outputs: blocks". Feed and drain rows replay.
    const std::pair<const char*, const char*> runs[] = {
        {"mf_m7_gpu_probe", "h264_m7_720"}, {"mf_m7_gpu_probe", "h264_m7_1080"}, {"mf_m4_d3d_video_probe", "h264_a"}};
    for (const char* bits : {"64", "32"}) {
        for (const auto& [file, name] : runs) {
            SCOPED_TRACE(std::string(name) + " " + bits);
            const auto want = recorded_hold_blocks(std::string(file) + bits + ".expected", name);
            ASSERT_FALSE(want.empty());
            std::vector<std::string> got;
            for (const auto& row : hold_sim(name, std::nullopt).rows) {
                if (row.rfind("end", 0) == 0) continue;
                if (row == "stays blocked") {
                    got.push_back(row);
                    continue;
                }
                const bool drain = row.rfind("drain ", 0) == 0;
                const auto o = row.find("outputs=") + 8;
                got.push_back(std::string(drain ? "drain " : "") + "blocks " + row.substr(o, row.find(' ', o) - o));
            }
            EXPECT_EQ(got, want);
        }
    }
}

}  // namespace
