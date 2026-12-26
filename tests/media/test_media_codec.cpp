// SPDX-License-Identifier: LGPL-2.1-only
//
// The portable codec parsers in src/media/codec, against the in-tree
// generated streams (tests/media/mf_test_media) and hand-built bitstreams
// written from the specs.

#include "media/mf_test_media.hpp"

#include "media/codec/aac_config.hpp"
#include "media/codec/annexb.hpp"
#include "media/codec/h264_ps.hpp"
#include "media/codec/hevc_ps.hpp"
#include "media/codec/mpeg_audio.hpp"
#include "media/codec/pcm_mix.hpp"
#include "media/codec/picture_order.hpp"
#include "media/codec/reorder_queue.hpp"
#include "media/codec/yuv_convert.hpp"

#include <gtest/gtest.h>

#include <cstring>
#include <map>

using namespace vitreo;
using namespace vitreo::media;
using namespace vitreo::media::codec;
using vitreo::mediatest::cached;
using vitreo::mediatest::EsStream;

namespace {

class Bits {
public:
    void u(u32 v, u32 n) {
        for (u32 i = n; i-- > 0;) {
            if (m_bit % 8 == 0) m_out.push_back(0);
            if ((v >> i) & 1) m_out.back() |= static_cast<u8>(0x80 >> (m_bit % 8));
            ++m_bit;
        }
    }
    void ue(u32 v) {
        const u64 x = u64{v} + 1;
        u32 len = 0;
        while ((x >> len) > 1) ++len;
        u(0, len);
        u(static_cast<u32>(x), len + 1);
    }
    void se(i32 v) { ue(v > 0 ? static_cast<u32>(2 * v - 1) : static_cast<u32>(-2 * v)); }
    void trailing() {
        u(1, 1);
        while (m_bit % 8) u(0, 1);
    }
    std::vector<u8> rbsp() const { return m_out; }

private:
    std::vector<u8> m_out;
    usize m_bit{0};
};

// RBSP -> NAL payload with emulation prevention (7.4.1).
std::vector<u8> nal_of(u8 header, const std::vector<u8>& rbsp) {
    std::vector<u8> out{header};
    int zeros = 0;
    for (u8 b : rbsp) {
        if (zeros >= 2 && b <= 3) {
            out.push_back(3);
            zeros = 0;
        }
        out.push_back(b);
        zeros = b == 0 ? zeros + 1 : 0;
    }
    return out;
}

struct SpsOpts {
    u32 sps_id = 0, log2_frame_num_m4 = 0, width_m1 = 10, height_m1 = 8;
    bool vui = false, restriction = false;
    u32 reorder = 2;
};

// Baseline profile SPS (7.3.2.1.1), level 3.0, POC type 2.
std::vector<u8> make_sps(const SpsOpts& o) {
    Bits b;
    b.u(66, 8);
    b.u(0, 8);
    b.u(30, 8);
    b.ue(o.sps_id);
    b.ue(o.log2_frame_num_m4);
    b.ue(2);  // pic_order_cnt_type
    b.ue(1);  // max_num_ref_frames
    b.u(0, 1);
    b.ue(o.width_m1);
    b.ue(o.height_m1);
    b.u(1, 1);  // frame_mbs_only_flag
    b.u(1, 1);  // direct_8x8_inference_flag
    b.u(0, 1);  // frame_cropping_flag
    b.u(o.vui ? 1 : 0, 1);
    if (o.vui) {
        b.u(1, 1);  // aspect_ratio_info_present_flag
        b.u(1, 8);  // 1:1
        b.u(0, 1);  // overscan
        b.u(1, 1);  // video_signal_type_present_flag
        b.u(5, 3);
        b.u(1, 1);  // full range
        b.u(1, 1);  // colour_description_present_flag
        b.u(9, 8);
        b.u(16, 8);
        b.u(9, 8);
        b.u(0, 1);  // chroma_loc
        b.u(1, 1);  // timing_info_present_flag
        b.u(1001, 32);
        b.u(60000, 32);
        b.u(1, 1);
        b.u(0, 1);  // nal hrd
        b.u(0, 1);  // vcl hrd
        b.u(0, 1);  // pic_struct_present_flag
        b.u(o.restriction ? 1 : 0, 1);
        if (o.restriction) {
            b.u(1, 1);
            b.ue(2);
            b.ue(1);
            b.ue(16);
            b.ue(16);
            b.ue(o.reorder);
            b.ue(4);
        }
    }
    b.trailing();
    return nal_of(0x67, b.rbsp());
}

std::span<const u8> au_bytes(const EsStream& s, usize i) {
    return std::span<const u8>(s.bytes.data() + s.aus[i].offset, s.aus[i].size);
}

template <class F>
void for_each_nal(const EsStream& s, F f) {
    for (usize i = 0; i < s.aus.size(); ++i)
        for (auto nal : split_annexb(au_bytes(s, i))) f(nal);
}

std::optional<H264Sps> first_h264_sps(const EsStream& s) {
    std::optional<H264Sps> out;
    for_each_nal(s, [&](std::span<const u8> nal) {
        if (!out && h264_nal_type(nal) == 7) out = parse_h264_sps(nal);
    });
    return out;
}

std::optional<HevcSps> first_hevc_sps(const EsStream& s) {
    std::optional<HevcSps> out;
    for_each_nal(s, [&](std::span<const u8> nal) {
        if (!out && hevc_nal_type(nal) == 33) out = parse_hevc_sps(nal);
    });
    return out;
}

TEST(MediaH264Ps, GeneratedStreamsGeometry) {
    for (const char* name : {"h264_a", "h264_vui", "h264_change"}) {
        SCOPED_TRACE(name);
        auto sps = first_h264_sps(cached(name));
        ASSERT_TRUE(sps);
        auto f = h264_picture_format(*sps);
        EXPECT_EQ(f.coded_width, 192u);
        EXPECT_EQ(f.coded_height, 144u);
        EXPECT_EQ(f.display_width, 176u);
        EXPECT_EQ(f.display_height, 144u);
        EXPECT_EQ(f.crop_left, 0u);
        EXPECT_EQ(f.bit_depth, 8);
        EXPECT_TRUE(f.progressive);
        EXPECT_EQ(sps->profile_idc, 100) << "High";
    }
    auto b = first_h264_sps(cached("h264_b"));
    ASSERT_TRUE(b);
    EXPECT_EQ(h264_picture_format(*b).coded_width, 320u);
    EXPECT_EQ(h264_picture_format(*b).display_height, 240u);
    auto hd = first_h264_sps(cached("h264_1080"));
    ASSERT_TRUE(hd);
    auto f = h264_picture_format(*hd);
    EXPECT_EQ(f.coded_width, 1920u);
    EXPECT_EQ(f.coded_height, 1088u);
    EXPECT_EQ(f.display_height, 1080u);
    // h264_vui: the encoder was given BT.709 primaries / transfer / matrix
    // (H.273 code point 1 each) and full-range input.
    auto vui = first_h264_sps(cached("h264_vui"));
    ASSERT_TRUE(vui);
    EXPECT_TRUE(vui->color.signal_type_present);
    EXPECT_TRUE(vui->color.description_present);
    EXPECT_EQ(vui->color.primaries, 1);
    EXPECT_EQ(vui->color.transfer, 1);
    EXPECT_EQ(vui->color.matrix, 1);
    EXPECT_TRUE(vui->color.full_range);
    auto plain = first_h264_sps(cached("h264_a"));
    EXPECT_FALSE(plain->color.description_present);
}

TEST(MediaH264Ps, RejectsOutOfRangeSps) {
    auto ok = parse_h264_sps(make_sps({}));
    ASSERT_TRUE(ok);
    EXPECT_EQ(ok->width_mbs, 11u);
    EXPECT_EQ(ok->height_map_units, 9u);
    SpsOpts wide;
    wide.width_m1 = 1100;  // 1101 MBs > Sqrt(MaxFS * 8) = 1055 (A.3.1)
    EXPECT_FALSE(parse_h264_sps(make_sps(wide)));
    SpsOpts frame_num;
    frame_num.log2_frame_num_m4 = 13;  // 7.4.2.1.1: 0..12
    EXPECT_FALSE(parse_h264_sps(make_sps(frame_num)));
    SpsOpts id;
    id.sps_id = 32;  // 0..31
    EXPECT_FALSE(parse_h264_sps(make_sps(id)));
    SpsOpts vui;
    vui.vui = vui.restriction = true;
    auto full = make_sps(vui);
    ASSERT_TRUE(parse_h264_sps(full));
    std::vector<u8> cut(full.begin(), full.end() - 3);
    EXPECT_FALSE(parse_h264_sps(cut)) << "VUI running past the RBSP end";
    EXPECT_FALSE(parse_h264_sps({}));
    EXPECT_FALSE(parse_h264_sps(std::vector<u8>{0x67}));
    EXPECT_FALSE(parse_h264_sps(std::vector<u8>{0x68, 0xCE, 0x3C, 0x80})) << "a PPS is not an SPS";
}

TEST(MediaH264Ps, ReorderDepth) {
    SpsOpts r;
    r.vui = r.restriction = true;
    r.reorder = 2;
    auto with = parse_h264_sps(make_sps(r));
    ASSERT_TRUE(with);
    EXPECT_EQ(with->max_num_reorder_frames, 2u);
    EXPECT_EQ(h264_reorder_depth(*with, false), 2u);
    EXPECT_EQ(h264_reorder_depth(*with, true), 0u);
    r.reorder = 0;
    auto zero = parse_h264_sps(make_sps(r));
    ASSERT_TRUE(zero);
    EXPECT_EQ(h264_reorder_depth(*zero, false), 0u);
    // Without bitstream_restriction: MaxDpbFrames = Min(MaxDpbMbs /
    // (PicWidthInMbs * FrameHeightInMbs), 16); level 3.0 MaxDpbMbs 8100,
    // 11x9 = 99 MBs -> 81 -> 16.
    auto without = parse_h264_sps(make_sps({}));
    ASSERT_TRUE(without);
    EXPECT_EQ(h264_max_dpb_mbs(*without), 8100u);
    EXPECT_EQ(h264_reorder_depth(*without, false), 16u);
    SpsOpts big;
    big.width_m1 = 119;
    big.height_m1 = 67;  // 8160 MBs > 8100: MaxDpbFrames 0 -> 0
    auto hd = parse_h264_sps(make_sps(big));
    ASSERT_TRUE(hd);
    EXPECT_EQ(h264_reorder_depth(*hd, false), 0u);
}

TEST(MediaHevcPs, GeneratedStreamsGeometry) {
    auto a = first_hevc_sps(cached("hevc_a"));
    ASSERT_TRUE(a);
    auto fa = hevc_picture_format(*a);
    EXPECT_EQ(fa.coded_width, 176u);
    EXPECT_EQ(fa.coded_height, 144u);
    EXPECT_EQ(fa.display_width, 176u);
    EXPECT_EQ(fa.display_height, 144u);
    EXPECT_EQ(a->profile_idc, 1) << "Main";
    auto hd = first_hevc_sps(cached("hevc_1080"));
    ASSERT_TRUE(hd);
    auto fh = hevc_picture_format(*hd);
    EXPECT_EQ(fh.coded_height, 1088u);
    EXPECT_EQ(fh.display_height, 1080u);
    EXPECT_EQ(fh.display_width, 1920u);
    auto ten = first_hevc_sps(cached("hevc_main10"));
    ASSERT_TRUE(ten);
    EXPECT_EQ(ten->bit_depth_luma, 10);
    EXPECT_EQ(ten->profile_idc, 2) << "Main 10";
    EXPECT_EQ(hevc_picture_format(*ten).bit_depth, 10);
    // Every parameter set of every HEVC stream parses.
    for (const char* name : {"hevc_a", "hevc_b", "hevc_1080", "hevc_main10", "hevc_change"}) {
        SCOPED_TRACE(name);
        int vps = 0, sps = 0, pps = 0, irap = 0;
        for_each_nal(cached(name), [&](std::span<const u8> nal) {
            const u8 t = hevc_nal_type(nal);
            if (t == 32) vps += parse_hevc_vps_id(nal).has_value();
            if (t == 33) sps += parse_hevc_sps(nal).has_value();
            if (t == 34) pps += parse_hevc_pps_ids(nal).has_value();
            irap += hevc_is_irap(t);
        });
        EXPECT_GT(vps, 0);
        EXPECT_EQ(vps, sps);
        EXPECT_EQ(sps, pps);
        EXPECT_EQ(irap, sps) << "parameter sets precede every key frame";
    }
    EXPECT_FALSE(parse_hevc_sps({}));
    EXPECT_FALSE(parse_hevc_sps(std::vector<u8>{0x42, 0x01, 0x01}));
}

TEST(MediaAnnexB, SplitAndConvert) {
    const std::vector<u8> s = {0xAA, 0, 0, 1, 0x67, 1, 2, 0, 0, 0, 1, 0x68, 3, 0, 0, 1, 0x65, 0, 0, 3, 1, 9, 0, 0};
    auto nals = split_annexb(s);
    ASSERT_EQ(nals.size(), 3u);
    EXPECT_EQ(std::vector<u8>(nals[0].begin(), nals[0].end()), (std::vector<u8>{0x67, 1, 2}));
    EXPECT_EQ(std::vector<u8>(nals[1].begin(), nals[1].end()), (std::vector<u8>{0x68, 3}));
    EXPECT_EQ(std::vector<u8>(nals[2].begin(), nals[2].end()), (std::vector<u8>{0x65, 0, 0, 3, 1, 9}));
    EXPECT_EQ(rbsp_of(nals[2]), (std::vector<u8>{0x65, 0, 0, 1, 9}));
    EXPECT_TRUE(split_annexb(std::vector<u8>{1, 2, 3}).empty());
    // AVCC conversion of a generated key AU keeps the slices only and
    // round-trips back to the same NAL units.
    const EsStream& a = cached("h264_a");
    auto in = split_annexb(au_bytes(a, 0));
    auto avcc = annexb_to_length_prefixed(au_bytes(a, 0), 4, false, [](u8 t) { return t != 7 && t != 8; });
    std::vector<std::vector<u8>> back;
    for (usize o = 0; o + 4 <= avcc.size();) {
        u32 n = (u32{avcc[o]} << 24) | (u32{avcc[o + 1]} << 16) | (u32{avcc[o + 2]} << 8) | avcc[o + 3];
        o += 4;
        ASSERT_LE(o + n, avcc.size());
        back.emplace_back(avcc.begin() + static_cast<std::ptrdiff_t>(o),
                          avcc.begin() + static_cast<std::ptrdiff_t>(o + n));
        o += n;
    }
    std::vector<std::vector<u8>> want;
    for (auto n : in)
        if (h264_nal_type(n) != 7 && h264_nal_type(n) != 8) want.emplace_back(n.begin(), n.end());
    EXPECT_EQ(back, want);
    EXPECT_FALSE(want.empty());
    // Exp-Golomb reads.
    Bits b;
    b.ue(0);
    b.ue(5);
    b.se(-3);
    b.se(4);
    b.trailing();
    auto bytes = b.rbsp();
    BitReader r(bytes);
    EXPECT_EQ(r.ue(), 0u);
    EXPECT_EQ(r.ue(), 5u);
    EXPECT_EQ(r.se(), -3);
    EXPECT_EQ(r.se(), 4);
    EXPECT_FALSE(r.more_rbsp_data());
    EXPECT_FALSE(r.overrun());
    r.u(32);
    EXPECT_TRUE(r.overrun());
    const std::vector<u8> zeros(8, 0);
    BitReader z(zeros);
    z.ue();
    EXPECT_TRUE(z.overrun()) << "a code longer than 32 bits";
}

TEST(MediaAac, ConfigRoundTrip) {
    auto lc = parse_asc(cached("aac_lc48").config);
    ASSERT_TRUE(lc);
    EXPECT_EQ(lc->object_type, 2);
    EXPECT_EQ(lc->sample_rate, 48000u);
    EXPECT_EQ(lc->channel_configuration, 2);
    EXPECT_FALSE(lc->sbr);
    EXPECT_EQ(lc->frame_length, 1024u);
    auto he = parse_asc(cached("aac_he48").config);
    ASSERT_TRUE(he);
    EXPECT_EQ(he->object_type, 2);
    EXPECT_TRUE(he->sbr);
    EXPECT_FALSE(he->ps);
    EXPECT_FALSE(he->hierarchical);
    EXPECT_EQ(he->sample_rate, 24000u);
    EXPECT_EQ(he->extension_rate, 48000u);
    auto he2 = parse_asc(cached("aac_he2_48").config);
    ASSERT_TRUE(he2);
    EXPECT_TRUE(he2->sbr);
    EXPECT_TRUE(he2->ps);
    EXPECT_EQ(he2->channel_configuration, 1) << "PS codes a mono core";
    auto six = parse_asc(cached("aac_51").config);
    ASSERT_TRUE(six);
    EXPECT_EQ(six->channel_configuration, 6);
    for (const char* name : {"aac_lc48", "aac_lc44m", "aac_he48", "aac_he2_48", "aac_51"}) {
        SCOPED_TRACE(name);
        const auto& cfg = cached(name).config;
        auto c = parse_asc(cfg);
        ASSERT_TRUE(c);
        EXPECT_EQ(build_asc(*c), cfg);
    }
    // Hierarchical signalling (audioObjectType 5 first) parses to the same core.
    AudioSpecificConfig h = *he;
    h.hierarchical = true;
    auto hb = build_asc(h);
    auto hp = parse_asc(hb);
    ASSERT_TRUE(hp);
    EXPECT_EQ(hp->object_type, 2);
    EXPECT_TRUE(hp->sbr);
    EXPECT_EQ(hp->extension_rate, 48000u);
    EXPECT_EQ(build_asc(*hp), hb);
}

TEST(MediaAac, RejectsBadConfig) {
    // samplingFrequencyIndex 15 without its 24-bit escape value.
    EXPECT_FALSE(parse_asc(std::vector<u8>{0x17, 0x90}));
    EXPECT_FALSE(parse_asc(std::vector<u8>{0x12}));
    // audioObjectType escape (31) truncated.
    EXPECT_FALSE(parse_asc(std::vector<u8>{0xF8, 0x00}));
    // Non-GA object type (8 = CELP) is not delimited by this parser.
    EXPECT_FALSE(parse_asc(std::vector<u8>{0x41, 0x90}));
    // A well-formed escape parses: LC, index 15, 48000 in 24 bits, stereo.
    Bits b;
    b.u(2, 5);
    b.u(15, 4);
    b.u(48000, 24);
    b.u(2, 4);
    b.u(0, 3);
    auto c = parse_asc(b.rbsp());
    ASSERT_TRUE(c);
    EXPECT_EQ(c->sample_rate, 48000u);
    EXPECT_EQ(c->channel_configuration, 2);
    EXPECT_EQ(aac_sample_rate_index(48000), 3u);
    EXPECT_EQ(aac_sample_rate_index(47999), 15u);
}

TEST(MediaAac, AdtsAndLoas) {
    const EsStream& raw = cached("aac_lc48");
    const EsStream& adts = cached("aac_lc48.adts");
    for (usize i = 0; i < adts.aus.size(); ++i) {
        auto f = au_bytes(adts, i);
        auto h = parse_adts(f);
        ASSERT_TRUE(h) << i;
        EXPECT_EQ(h->frame_length, adts.aus[i].size);
        EXPECT_FALSE(h->crc);
        EXPECT_EQ(h->header_size, 7u);
        EXPECT_EQ(h->raw_blocks, 1);
        auto c = asc_from_adts(*h);
        EXPECT_EQ(build_asc(c), raw.config);
        auto p = adts_payloads(f, *h);
        ASSERT_TRUE(p);
        ASSERT_EQ(p->size(), 1u);
        auto want = au_bytes(raw, i);
        EXPECT_TRUE(std::equal((*p)[0].begin(), (*p)[0].end(), want.begin(), want.end()));
    }
    EXPECT_FALSE(parse_adts(std::vector<u8>{0xFF, 0xF7, 0x50, 0x80, 0, 0x1F, 0xFC})) << "layer != 0";
    EXPECT_FALSE(parse_adts(std::vector<u8>{0xFF, 0xF1, 0x7C, 0x80, 0, 0x1F, 0xFC})) << "sampling index 15";
    const EsStream& loas = cached("aac_lc48.loas");
    LoasMuxState st;
    auto payloads = loas_payloads(loas.bytes, st);
    ASSERT_TRUE(payloads);
    ASSERT_EQ(payloads->size(), raw.aus.size());
    for (usize i = 0; i < raw.aus.size(); ++i) {
        auto want = au_bytes(raw, i);
        EXPECT_EQ((*payloads)[i], std::vector<u8>(want.begin(), want.end())) << i;
    }
    ASSERT_TRUE(st.config);
    EXPECT_EQ(build_asc(*st.config), raw.config);
    LoasMuxState none;
    EXPECT_FALSE(loas_payloads(std::vector<u8>{0x56, 0xE0, 0x01, 0x80}, none)) << "useSameStreamMux before a config";
    EXPECT_FALSE(loas_payloads(std::vector<u8>{0x12, 0x34, 0x56}, none)) << "bad sync";
    // The ES_Descriptor cookie wraps the config (14496-1 7.2.6.5).
    auto cookie = es_descriptor_cookie(raw.config);
    ASSERT_GE(cookie.size(), 2 + 3 + 2 + 13 + 2 + 2u);
    EXPECT_EQ(cookie[0], 0x03);
    EXPECT_EQ(cookie[1], cookie.size() - 2);
    EXPECT_EQ(cookie[5], 0x04);
    EXPECT_EQ(cookie[7], 0x40);
    EXPECT_EQ(cookie[8], 0x15);
    EXPECT_EQ(cookie[20], 0x05);
    EXPECT_EQ(cookie[21], raw.config.size());
    EXPECT_EQ(std::vector<u8>(cookie.begin() + 22, cookie.begin() + 22 + 2), raw.config);
}

TEST(MediaAac, ChannelMaps) {
    auto m1 = aac_channel_map(1);
    ASSERT_TRUE(m1);
    EXPECT_EQ(m1->wave_mask, 0x4u);
    EXPECT_EQ(m1->order, (std::vector<u8>{0}));
    EXPECT_EQ(aac_channel_map(2)->wave_mask, 0x3u);
    auto m6 = aac_channel_map(6);
    ASSERT_TRUE(m6);
    EXPECT_EQ(m6->wave_mask, 0x3Fu);
    EXPECT_EQ(m6->order, (std::vector<u8>{1, 2, 0, 5, 3, 4}));
    EXPECT_EQ(aac_channel_map(7)->wave_mask, 0x63Fu);
    EXPECT_FALSE(aac_channel_map(0));
    EXPECT_FALSE(aac_channel_map(8));
    for (u8 c : std::initializer_list<u8>{1, 2, 3, 4, 5, 6, 7, 11, 12, 14}) {
        auto m = aac_channel_map(c);
        ASSERT_TRUE(m) << int(c);
        EXPECT_EQ(m->order.size(), aac_channel_count(c));
        EXPECT_EQ(static_cast<u32>(__builtin_popcount(m->wave_mask)), aac_channel_count(c));
    }
}

TEST(MediaMpegAudio, HeadersFromSpec) {
    struct Want {
        const char* name;
        u8 version, layer;
        u32 samples;
    };
    for (const Want& w : {Want{"mp3_44s", 1, 3, 1152}, Want{"mp3_22m", 2, 3, 576}, Want{"mp2_48s", 1, 2, 1152},
                          Want{"mp1_44s", 1, 1, 384}, Want{"mp2_24m", 2, 2, 1152}}) {
        SCOPED_TRACE(w.name);
        const EsStream& s = cached(w.name);
        std::vector<std::vector<u8>> frames;
        for (usize i = 0; i < s.aus.size(); ++i) {
            auto f = au_bytes(s, i);
            auto h = parse_mpeg_audio_header(std::span<const u8, 4>(f.data(), 4));
            ASSERT_TRUE(h) << i;
            EXPECT_EQ(h->frame_bytes, f.size());
            EXPECT_EQ(h->samples, w.samples);
            EXPECT_EQ(h->version, w.version);
            EXPECT_EQ(h->layer, w.layer);
            frames.emplace_back(f.begin(), f.end());
        }
        for (usize piece : {usize{200}, usize{1}}) {
            MpegAudioFramer fr;
            std::vector<std::vector<u8>> got;
            for (usize o = 0; o < s.bytes.size(); o += piece) {
                fr.push(std::span<const u8>(s.bytes.data() + o, std::min(piece, s.bytes.size() - o)));
                while (auto f = fr.next_frame()) got.push_back(std::move(*f));
            }
            EXPECT_EQ(got, frames) << "piece " << piece;
            EXPECT_EQ(fr.skipped(), 0u);
            EXPECT_EQ(fr.buffered(), 0u);
        }
    }
    // Garbage before the first frame is skipped.
    MpegAudioFramer fr;
    const std::vector<u8> junk = {1, 2, 3, 0xFF, 0x00};
    fr.push(junk);
    const EsStream& s = cached("mp3_44s");
    fr.push(au_bytes(s, 0));
    auto f = fr.next_frame();
    ASSERT_TRUE(f);
    EXPECT_EQ(f->size(), s.aus[0].size);
    EXPECT_EQ(fr.skipped(), junk.size());
}

TEST(MediaAac, TransportFramerReassembles) {
    // ADTS (13818-7 6.2) and LOAS (14496-3 1.7.3) streams fed in 1- and
    // 7-byte pieces reassemble into exactly the stream's frames; the next
    // frame's header is reported once its first bytes are in.
    for (const char* name : {"aac_lc48.adts", "aac_lc48.loas"}) {
        SCOPED_TRACE(name);
        const EsStream& s = cached(name);
        const auto kind = std::string(name).find("adts") != std::string::npos ? AacTransportFramer::Kind::Adts
                                                                                : AacTransportFramer::Kind::Loas;
        for (usize piece : {usize{1}, usize{7}, s.bytes.size()}) {
            AacTransportFramer f(kind);
            std::vector<std::vector<u8>> frames;
            for (usize off = 0; off < s.bytes.size(); off += piece) {
                f.push(std::span<const u8>(s.bytes.data() + off, std::min(piece, s.bytes.size() - off)));
                while (auto fr = f.next_frame()) frames.push_back(std::move(*fr));
            }
            ASSERT_EQ(frames.size(), s.aus.size()) << piece;
            for (usize i = 0; i < frames.size(); ++i) {
                ASSERT_EQ(frames[i].size(), s.aus[i].size) << i;
                EXPECT_EQ(std::memcmp(frames[i].data(), s.bytes.data() + s.aus[i].offset, frames[i].size()), 0) << i;
            }
            EXPECT_FALSE(f.header_ready());
        }
        // The header is known once it is whole: 7 bytes of ADTS header, the 3
        // bytes of syncword and audioMuxLengthBytes for LOAS.
        const usize header = kind == AacTransportFramer::Kind::Adts ? 7 : 3;
        AacTransportFramer f(kind);
        f.push(std::span<const u8>(s.bytes.data(), s.aus[0].size + header - 1));
        ASSERT_TRUE(f.next_frame().has_value());
        EXPECT_FALSE(f.header_ready());
        f.push(std::span<const u8>(s.bytes.data() + s.aus[0].size + header - 1, 1));
        EXPECT_TRUE(f.header_ready());
        EXPECT_FALSE(f.next_frame().has_value());
    }
    // Garbage before a header is skipped.
    AacTransportFramer g(AacTransportFramer::Kind::Adts);
    const EsStream& s = cached("aac_lc48.adts");
    const std::vector<u8> junk = {0x00, 0x12, 0xFF, 0x00};
    g.push(junk);
    g.push(std::span<const u8>(s.bytes.data(), s.aus[0].size));
    auto f0 = g.next_frame();
    ASSERT_TRUE(f0.has_value());
    EXPECT_EQ(f0->size(), s.aus[0].size);
}

TEST(MediaMpegAudio, HeaderReadyAfterFrame) {
    const EsStream& s = cached("mp3_44s");
    MpegAudioFramer f;
    f.push(std::span<const u8>(s.bytes.data(), s.aus[0].size));
    ASSERT_TRUE(f.next_frame().has_value());
    EXPECT_FALSE(f.header_ready());
    f.push(std::span<const u8>(s.bytes.data() + s.aus[1].offset, 3));
    EXPECT_FALSE(f.header_ready()) << "three bytes are not a header";
    f.push(std::span<const u8>(s.bytes.data() + s.aus[1].offset + 3, 1));
    EXPECT_TRUE(f.header_ready());
}

TEST(MediaPcmMix, ChannelCounts) {
    std::vector<float> out;
    // Mono to stereo duplicates.
    const std::vector<float> mono = {0.25f, -0.5f};
    ASSERT_TRUE(pcm_mix_float(mono, 2, 1, 0, 2, out));
    EXPECT_EQ(out, (std::vector<float>{0.25f, 0.25f, -0.5f, -0.5f}));
    // Stereo to mono averages (L + R scaled to keep full scale, then halved).
    const std::vector<float> st = {1.0f, 0.0f, 0.5f, 0.5f};
    ASSERT_TRUE(pcm_mix_float(st, 2, 2, 0x3, 1, out));
    ASSERT_EQ(out.size(), 2u);
    EXPECT_FLOAT_EQ(out[0], 0.5f);
    EXPECT_FLOAT_EQ(out[1], 0.5f);
    // 5.1 (WAVE L R C LFE Ls Rs) to stereo by BS.775: LFE omitted, C and the
    // surrounds at -3 dB, scaled by 1 / (1 + 2 x 0.7071).
    const float k = 0.70710678f, n = 1.0f / (1.0f + 2 * k);
    const std::vector<float> s51 = {1, 0, 0, 1, 0, 0,   // L only (+ LFE, dropped)
                                    0, 0, 1, 0, 0, 0,   // C only
                                    0, 0, 0, 0, 0, 1};  // Rs only
    ASSERT_TRUE(pcm_mix_float(s51, 3, 6, 0x3F, 2, out));
    ASSERT_EQ(out.size(), 6u);
    EXPECT_NEAR(out[0], n, 1e-6);
    EXPECT_NEAR(out[1], 0, 1e-6);
    EXPECT_NEAR(out[2], k * n, 1e-6);
    EXPECT_NEAR(out[3], k * n, 1e-6);
    EXPECT_NEAR(out[4], 0, 1e-6);
    EXPECT_NEAR(out[5], k * n, 1e-6);
    // Unsupported: more than two output channels from another count.
    EXPECT_FALSE(pcm_mix_float(s51, 3, 6, 0x3F, 4, out));
    EXPECT_FALSE(pcm_mix_float(mono, 3, 1, 0, 2, out)) << "short input";
}

TEST(MediaPcmMix, SampleFormats) {
    const std::vector<float> v = {0.0f, 1.0f, -1.0f, 2.0f, 0.5f};
    std::vector<u8> s16, u8s, f32;
    pcm_from_float(v, PcmFormat::S16, s16);
    ASSERT_EQ(s16.size(), 10u);
    auto at = [&](usize i) { return static_cast<i16>(s16[2 * i] | (s16[2 * i + 1] << 8)); };
    EXPECT_EQ(at(0), 0);
    EXPECT_EQ(at(1), 32767);
    EXPECT_EQ(at(2), -32767);
    EXPECT_EQ(at(3), 32767) << "clamped";
    EXPECT_EQ(at(4), 16384);
    pcm_from_float(v, PcmFormat::U8, u8s);
    EXPECT_EQ(u8s, (std::vector<u8>{128, 255, 1, 255, 192}));  // WAVE_FORMAT_PCM 8-bit: unsigned, silence 0x80
    pcm_from_float(v, PcmFormat::F32, f32);
    ASSERT_EQ(f32.size(), 20u);
    float back;
    std::memcpy(&back, f32.data() + 16, 4);
    EXPECT_EQ(back, 0.5f);
}

TEST(MediaMpegAudio, RejectsBadHeaders) {
    auto parse = [](std::array<u8, 4> h) { return parse_mpeg_audio_header(std::span<const u8, 4>(h)); };
    EXPECT_TRUE(parse({0xFF, 0xFB, 0x90, 0x00}));
    EXPECT_FALSE(parse({0xFF, 0x1B, 0x90, 0x00})) << "sync missing";
    EXPECT_FALSE(parse({0xFF, 0xF9, 0x90, 0x00})) << "layer 00 reserved";
    EXPECT_FALSE(parse({0xFF, 0xEB, 0x90, 0x00})) << "version 01 reserved";
    EXPECT_FALSE(parse({0xFF, 0xFB, 0xF0, 0x00})) << "bitrate index 15";
    EXPECT_FALSE(parse({0xFF, 0xFB, 0x9C, 0x00})) << "sampling index 3";
    EXPECT_FALSE(parse({0xFF, 0xFB, 0x00, 0x00})) << "free format";
    EXPECT_FALSE(parse({0xFF, 0xFB, 0x90, 0x02})) << "emphasis 10 reserved";
    EXPECT_FALSE(parse({0xFF, 0xFD, 0x14, 0x00})) << "Layer II 32 kbit/s stereo not allowed";
    EXPECT_TRUE(parse({0xFF, 0xFD, 0x14, 0xC0})) << "Layer II 32 kbit/s single channel";
    auto v25 = parse({0xFF, 0xE3, 0x80, 0xC0});
    ASSERT_TRUE(v25);
    EXPECT_EQ(v25->version, 25);
    EXPECT_EQ(v25->sample_rate, 11025u);
    EXPECT_EQ(v25->bitrate, 64000u);
    EXPECT_EQ(v25->samples, 576u);
}

class TestImage final : public DecodedImage {
public:
    TestImage(u32 w, u32 h, u8 bps) : m_w(w), m_h(h), m_bps(bps) {
        m_y.resize(u64{w} * h * bps);
        m_c.resize(u64{(w + 1) / 2} * 2 * ((h + 1) / 2) * bps);
    }
    const u8* plane(u32 i) const override { return i ? m_c.data() : m_y.data(); }
    u32 pitch(u32 i) const override { return i ? (m_w + 1) / 2 * 2 * m_bps : m_w * m_bps; }
    u32 width() const override { return m_w; }
    u32 height() const override { return m_h; }
    u8 bytes_per_sample() const override { return m_bps; }
    std::vector<u8> m_y, m_c;

private:
    u32 m_w, m_h;
    u8 m_bps;
};

std::vector<u8> write(const DecodedImage& img, u32 w, u32 h, YuvTarget t, i64 pitch) {
    std::vector<u8> out(yuv_image_bytes(t, static_cast<u64>(pitch), h), 0xEE);
    EXPECT_TRUE(yuv_write(img, w, h, t, out.data(), pitch, h));
    return out;
}

TEST(MediaYuv, EveryTargetLayout) {
    TestImage img(4, 2, 1);
    img.m_y = {10, 20, 30, 40, 50, 60, 70, 80};
    img.m_c = {100, 200, 110, 210};  // Cb Cr per 2x2 block
    EXPECT_EQ(write(img, 4, 2, YuvTarget::Nv12, 4), (std::vector<u8>{10, 20, 30, 40, 50, 60, 70, 80, 100, 200, 110, 210}));
    EXPECT_EQ(write(img, 4, 2, YuvTarget::Yv12, 4), (std::vector<u8>{10, 20, 30, 40, 50, 60, 70, 80, 200, 210, 100, 110}));
    EXPECT_EQ(write(img, 4, 2, YuvTarget::Iyuv, 4), (std::vector<u8>{10, 20, 30, 40, 50, 60, 70, 80, 100, 110, 200, 210}));
    EXPECT_EQ(write(img, 4, 2, YuvTarget::Yuy2, 8),
              (std::vector<u8>{10, 100, 20, 200, 30, 110, 40, 210, 50, 100, 60, 200, 70, 110, 80, 210}));
    EXPECT_EQ(write(img, 4, 2, YuvTarget::Ayuv, 16),
              (std::vector<u8>{200, 100, 10, 255, 200, 100, 20, 255, 210, 110, 30, 255, 210, 110, 40, 255,
                               200, 100, 50, 255, 200, 100, 60, 255, 210, 110, 70, 255, 210, 110, 80, 255}));
    auto p010 = write(img, 4, 2, YuvTarget::P010, 8);
    ASSERT_EQ(p010.size(), 24u);
    EXPECT_EQ(p010[0], 0);
    EXPECT_EQ(p010[1], 10);  // 8-bit v -> v << 8, little-endian
    EXPECT_EQ(p010[17], 100);
    EXPECT_EQ(p010[19], 200);
    auto y210 = write(img, 4, 2, YuvTarget::Y210, 16);
    EXPECT_EQ((std::vector<u8>(y210.begin(), y210.begin() + 8)), (std::vector<u8>{0, 10, 0, 100, 0, 20, 0, 200}));
    auto y410 = write(img, 4, 2, YuvTarget::Y410, 16);
    u32 px = 0;
    std::memcpy(&px, y410.data(), 4);
    EXPECT_EQ(px, (100u << 2) | ((10u << 2) << 10) | ((200u << 2) << 20) | (3u << 30));
    // Larger destination pitch: padding bytes untouched.
    auto padded = write(img, 4, 2, YuvTarget::Nv12, 6);
    EXPECT_EQ(padded, (std::vector<u8>{10, 20, 30, 40, 0xEE, 0xEE, 50, 60, 70, 80, 0xEE, 0xEE, 100, 200, 110, 210, 0xEE, 0xEE}));
    // Odd width: ceil(w / 2) chroma samples.
    TestImage odd(3, 2, 1);
    odd.m_y = {1, 2, 3, 4, 5, 6};
    odd.m_c = {7, 8, 9, 10};
    EXPECT_EQ(write(odd, 3, 2, YuvTarget::Nv12, 4), (std::vector<u8>{1, 2, 3, 0xEE, 4, 5, 6, 0xEE, 7, 8, 9, 10}));
    // Bottom-up (negative pitch): row r at dst + r * pitch.
    std::vector<u8> buf(12, 0xEE);
    ASSERT_TRUE(yuv_write(img, 4, 2, YuvTarget::Nv12, buf.data() + 8, -4, 2));
    EXPECT_EQ(buf, (std::vector<u8>{100, 200, 110, 210, 50, 60, 70, 80, 10, 20, 30, 40}));
    // A 10-bit source to an 8-bit target rounds (v + 2) >> 2.
    TestImage ten(2, 2, 2);
    auto put = [](std::vector<u8>& v, usize i, u16 x) {
        v[2 * i] = static_cast<u8>(x << 6);
        v[2 * i + 1] = static_cast<u8>((x << 6) >> 8);
    };
    put(ten.m_y, 0, 1023);
    put(ten.m_y, 1, 6);
    put(ten.m_y, 2, 400);
    put(ten.m_y, 3, 1);
    put(ten.m_c, 0, 512);
    put(ten.m_c, 1, 513);
    auto t8 = write(ten, 2, 2, YuvTarget::Nv12, 2);
    EXPECT_EQ(t8, (std::vector<u8>{255, 2, 100, 0, 128, 128}));
    // Refusals.
    std::vector<u8> small(64);
    EXPECT_FALSE(yuv_write(img, 5, 2, YuvTarget::Nv12, small.data(), 8, 2));
    EXPECT_FALSE(yuv_write(img, 4, 2, YuvTarget::Yuy2, small.data(), 7, 2));
    EXPECT_FALSE(yuv_write(img, 0, 2, YuvTarget::Nv12, small.data(), 8, 2));
}

TEST(MediaReorder, PtsOrder) {
    ReorderQueue<int> q;
    q.set_depth(2);
    std::vector<int> popped;
    for (int pts : {0, 3, 1, 2}) {
        q.push(pts, pts);
        while (auto v = q.pop_if_due()) popped.push_back(*v);
    }
    EXPECT_EQ(popped, (std::vector<int>{0, 1}));
    while (auto v = q.pop_any()) popped.push_back(*v);
    EXPECT_EQ(popped, (std::vector<int>{0, 1, 2, 3}));
    q.set_depth(0);
    q.push(7, 5);
    q.push(8, 5);
    EXPECT_EQ(*q.pop_any(), 7) << "equal PTS keep insertion order";
    q.clear();
    EXPECT_TRUE(q.empty());
}

// --- Picture order count (H.264 8.2.1, HEVC 8.3.1) -------------------------

// Over the generated streams (B-frames, so decode order differs from display
// order), the picture order count of each picture orders the pictures of a
// coded video sequence exactly as their presentation times do.
TEST(MediaPictureOrder, GeneratedStreamsPocOrdersLikePts) {
    for (const char* name : {"h264_a", "h264_b", "h264_vui", "h264_change"}) {
        const EsStream& s = cached(name);
        std::map<u32, H264Sps> sps;
        std::map<u32, H264Pps> pps;
        H264PocState st;
        std::vector<std::pair<i64, i64>> seq;  // (poc, pts) of the current IDR period
        usize pictures = 0;
        auto check = [&] {
            for (usize i = 0; i < seq.size(); ++i)
                for (usize j = i + 1; j < seq.size(); ++j)
                    EXPECT_EQ(seq[i].first < seq[j].first, seq[i].second < seq[j].second) << name << " picture " << pictures;
            seq.clear();
        };
        for (usize i = 0; i < s.aus.size(); ++i) {
            bool done = false;
            for (auto nal : split_annexb(au_bytes(s, i))) {
                const u8 t = h264_nal_type(nal);
                if (t == 7) {
                    auto v = parse_h264_sps(nal);
                    ASSERT_TRUE(v);
                    sps[v->id] = *v;
                } else if (t == 8) {
                    auto v = parse_h264_pps(nal);
                    ASSERT_TRUE(v) << name;
                    pps[v->pps_id] = *v;
                } else if ((t == 1 || t == 5) && !done) {
                    done = true;
                    const H264Pps& p = pps.begin()->second;
                    auto so = parse_h264_slice_order(nal, sps.at(p.sps_id), p);
                    ASSERT_TRUE(so) << name << " AU " << i;
                    if (so->idr) check();
                    seq.push_back({st.next(sps.at(p.sps_id), *so), s.aus[i].pts});
                    ++pictures;
                }
            }
        }
        check();
        EXPECT_EQ(pictures, s.aus.size()) << name;
    }
    for (const char* name : {"hevc_a", "hevc_b", "hevc_main10", "hevc_change"}) {
        const EsStream& s = cached(name);
        std::map<u32, HevcSps> sps;
        std::map<u32, HevcPps> pps;
        HevcPocState st;
        std::vector<std::pair<i64, i64>> seq;
        usize pictures = 0;
        auto check = [&] {
            for (usize i = 0; i < seq.size(); ++i)
                for (usize j = i + 1; j < seq.size(); ++j)
                    EXPECT_EQ(seq[i].first < seq[j].first, seq[i].second < seq[j].second) << name << " picture " << pictures;
            seq.clear();
        };
        for (usize i = 0; i < s.aus.size(); ++i) {
            bool done = false;
            for (auto nal : split_annexb(au_bytes(s, i))) {
                const u8 t = hevc_nal_type(nal);
                if (t == 33) {
                    auto v = parse_hevc_sps(nal);
                    ASSERT_TRUE(v);
                    sps[v->id] = *v;
                } else if (t == 34) {
                    auto v = parse_hevc_pps(nal);
                    ASSERT_TRUE(v) << name;
                    pps[v->pps_id] = *v;
                } else if (t <= 21 && !done) {
                    done = true;
                    const HevcPps& p = pps.begin()->second;
                    auto so = parse_hevc_slice_order(nal, sps.at(p.sps_id), p);
                    ASSERT_TRUE(so) << name << " AU " << i;
                    const bool irap = hevc_is_irap(t);
                    if (irap && t != 21) check();
                    seq.push_back({st.next(sps.at(p.sps_id), *so, irap && (t != 21 || i == 0)), s.aus[i].pts});
                    ++pictures;
                }
            }
        }
        check();
        EXPECT_EQ(pictures, s.aus.size()) << name;
    }
}

// The 8.2.1 equations, value by value.
TEST(MediaPictureOrder, H264Equations) {
    H264Sps sps;
    // Type 0, MaxPicOrderCntLsb 16: the MSB steps at the wrap (8-3), and
    // only reference pictures become prevPicOrderCnt*.
    sps.pic_order_cnt_type = 0;
    sps.log2_max_poc_lsb = 4;
    {
        H264PocState st;
        auto pic = [&](bool idr, u8 ref, u32 lsb, bool mmco5 = false, i32 dbottom = 0) {
            H264SliceOrder s;
            s.idr = idr;
            s.nal_ref_idc = ref;
            s.poc_lsb = lsb;
            s.mmco5 = mmco5;
            s.delta_poc_bottom = dbottom;
            return st.next(sps, s);
        };
        EXPECT_EQ(pic(true, 1, 0), 0);
        EXPECT_EQ(pic(false, 1, 8), 8);
        EXPECT_EQ(pic(false, 0, 4), 4);
        EXPECT_EQ(pic(false, 1, 14), 14);
        EXPECT_EQ(pic(false, 1, 2), 18);   // wrapped: msb 16
        EXPECT_EQ(pic(false, 0, 14), 14);  // lsb - prevLsb > Max/2: msb 0
        EXPECT_EQ(pic(false, 1, 6), 22);
        // Operation 5: the picture is 0 after it, and the next reference
        // picture counts from TopFieldOrderCnt - tempPicOrderCnt = 0.
        EXPECT_EQ(pic(false, 1, 10, true), 0);
        EXPECT_EQ(pic(false, 1, 4), 4);
        // Frame with delta_pic_order_cnt_bottom < 0: PicOrderCnt is the
        // bottom field's count.
        EXPECT_EQ(pic(false, 1, 8, false, -2), 6);
        EXPECT_EQ(pic(true, 1, 0), 0);
    }
    // Type 2 (8.2.1.3), MaxFrameNum 16: 2 * (FrameNumOffset + frame_num),
    // minus 1 for non-reference pictures; FrameNumOffset steps at the wrap.
    sps.pic_order_cnt_type = 2;
    sps.log2_max_frame_num = 4;
    {
        H264PocState st;
        auto pic = [&](bool idr, u8 ref, u32 fn, bool mmco5 = false) {
            H264SliceOrder s;
            s.idr = idr;
            s.nal_ref_idc = ref;
            s.frame_num = fn;
            s.mmco5 = mmco5;
            return st.next(sps, s);
        };
        EXPECT_EQ(pic(true, 1, 0), 0);
        EXPECT_EQ(pic(false, 1, 1), 2);
        EXPECT_EQ(pic(false, 0, 2), 3);
        EXPECT_EQ(pic(false, 1, 2), 4);
        EXPECT_EQ(pic(false, 1, 15), 30);
        EXPECT_EQ(pic(false, 1, 0), 32);
        EXPECT_EQ(pic(false, 1, 1, true), 0);  // operation 5
        EXPECT_EQ(pic(false, 1, 1), 2);        // prevFrameNumOffset 0, prevFrameNum 0
    }
    // Type 1 (8.2.1.2): offset_for_ref_frame {4, 2}, offset_for_non_ref_pic
    // -3, offset_for_top_to_bottom_field 1.
    sps.pic_order_cnt_type = 1;
    sps.offset_for_ref_frame = {4, 2};
    sps.offset_for_non_ref_pic = -3;
    sps.offset_for_top_to_bottom_field = 1;
    {
        H264PocState st;
        auto pic = [&](bool idr, u8 ref, u32 fn, i32 d0 = 0, i32 d1 = 0) {
            H264SliceOrder s;
            s.idr = idr;
            s.nal_ref_idc = ref;
            s.frame_num = fn;
            s.delta_poc[0] = d0;
            s.delta_poc[1] = d1;
            return st.next(sps, s);
        };
        EXPECT_EQ(pic(true, 1, 0), 0);  // absFrameNum 0: expected 0; bottom 1
        EXPECT_EQ(pic(false, 1, 1), 4);   // abs 1: cycle 0, in-cycle 0 -> 4
        EXPECT_EQ(pic(false, 1, 2), 6);   // abs 2: in-cycle 1 -> 4 + 2
        EXPECT_EQ(pic(false, 1, 3), 10);  // abs 3: cycle 1 (6), in-cycle 0 -> 6 + 4
        EXPECT_EQ(pic(false, 0, 4), 7);   // non-reference: abs 4 - 1 = 3 -> 6 + 4, + (-3)
    }
}

// Slice headers written from 7.3.3 / 7.3.6.1 parse to the 8.2.1 / 8.3.1
// inputs, through ref_pic_list_modification, pred_weight_table and
// dec_ref_pic_marking.
TEST(MediaPictureOrder, SliceHeaders) {
    SpsOpts o;
    auto sps = parse_h264_sps(make_sps(o));  // POC type 2, MaxFrameNum 16
    ASSERT_TRUE(sps);
    H264Pps pps;
    pps.weighted_pred = true;
    {
        // P slice, reference, list modification, weights, MMCO 1 then 5.
        Bits b;
        b.ue(0);    // first_mb_in_slice
        b.ue(5);    // slice_type P (all slices)
        b.ue(0);    // pic_parameter_set_id
        b.u(7, 4);  // frame_num
        b.u(1, 1);  // num_ref_idx_active_override_flag
        b.ue(1);    // num_ref_idx_l0_active_minus1
        b.u(1, 1);  // ref_pic_list_modification_flag_l0
        b.ue(0);
        b.ue(3);  // abs_diff_pic_num_minus1
        b.ue(3);  // end
        b.ue(5);  // luma_log2_weight_denom
        b.ue(5);  // chroma_log2_weight_denom
        for (int i = 0; i < 2; ++i) {
            b.u(1, 1);
            b.se(-3);
            b.se(2);
            b.u(i == 0 ? 1 : 0, 1);
            if (i == 0)
                for (int j = 0; j < 4; ++j) b.se(1);
        }
        b.u(1, 1);  // adaptive_ref_pic_marking_mode_flag
        b.ue(1);
        b.ue(0);
        b.ue(5);
        b.ue(0);
        b.ue(26);  // slice_qp_delta (beyond what is parsed)
        b.trailing();
        auto s = parse_h264_slice_order(nal_of(0x41, b.rbsp()), *sps, pps);
        ASSERT_TRUE(s);
        EXPECT_EQ(s->frame_num, 7u);
        EXPECT_EQ(s->nal_ref_idc, 2u);
        EXPECT_FALSE(s->idr);
        EXPECT_TRUE(s->mmco5);
    }
    {
        // Non-reference B slice: no dec_ref_pic_marking.
        Bits b;
        b.ue(0);
        b.ue(1);  // B
        b.ue(0);
        b.u(3, 4);
        b.u(1, 1);  // direct_spatial_mv_pred_flag
        b.u(0, 1);  // no override
        b.u(0, 1);  // l0 modification
        b.u(0, 1);  // l1 modification
        b.ue(0);    // slice_qp_delta
        b.trailing();
        auto s = parse_h264_slice_order(nal_of(0x01, b.rbsp()), *sps, pps);
        ASSERT_TRUE(s);
        EXPECT_EQ(s->frame_num, 3u);
        EXPECT_EQ(s->nal_ref_idc, 0u);
        EXPECT_FALSE(s->mmco5);
    }
    {
        // Wrong pps id: refused.
        Bits b;
        b.ue(0);
        b.ue(7);
        b.ue(3);
        b.u(0, 4);
        b.trailing();
        EXPECT_FALSE(parse_h264_slice_order(nal_of(0x25, b.rbsp()), *sps, pps));
    }
    // HEVC: CRA (21) with two extra slice header bits, output flag, lsb 8 bits.
    HevcSps hs;
    hs.log2_max_poc_lsb = 8;
    HevcPps hp;
    hp.output_flag_present = true;
    hp.num_extra_slice_header_bits = 2;
    {
        Bits b;
        b.u(1, 1);  // first_slice_segment_in_pic_flag
        b.u(0, 1);  // no_output_of_prior_pics_flag
        b.ue(0);    // slice_pic_parameter_set_id
        b.u(0, 2);  // slice_reserved_flag x2
        b.ue(2);    // slice_type I
        b.u(1, 1);  // pic_output_flag
        b.u(200, 8);
        b.trailing();
        std::vector<u8> rbsp = b.rbsp();
        rbsp.insert(rbsp.begin(), 0x01);  // nuh_layer_id 0, TemporalId 0
        auto s = parse_hevc_slice_order(nal_of(21 << 1, rbsp), hs, hp);
        ASSERT_TRUE(s);
        EXPECT_EQ(s->poc_lsb, 200u);
        EXPECT_EQ(s->temporal_id, 0u);
        HevcPocState st;
        EXPECT_EQ(st.next(hs, *s, true), 200);
        // A TRAIL_R after it with lsb 10 wraps forward (8-39): 256 + 10.
        HevcSliceOrder t;
        t.nal_type = 1;
        t.poc_lsb = 10;
        EXPECT_EQ(st.next(hs, t, false), 266);
        // A sub-layer non-reference picture is not prevTid0Pic.
        t.nal_type = 0;
        t.poc_lsb = 140;
        EXPECT_EQ(st.next(hs, t, false), 140);
        t.nal_type = 1;
        t.poc_lsb = 12;
        EXPECT_EQ(st.next(hs, t, false), 268);
        // IDR: lsb absent, PicOrderCntVal 0.
        t.nal_type = 19;
        t.poc_lsb = 0;
        EXPECT_EQ(st.next(hs, t, true), 0);
    }
}

}  // namespace
