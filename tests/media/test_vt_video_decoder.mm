// SPDX-License-Identifier: LGPL-2.1-only
//
// IVideoDecoder on VTDecompressionSession, over the in-tree test media
// (tests/media/mf_test_media).

#include "media/mf_test_media.hpp"

#include "media/apple/vt_video_decoder.hpp"
#include "media/codec/annexb.hpp"
#include "media/contracts/video_decoder.hpp"

#include <gtest/gtest.h>

#include <cmath>

using namespace vitreo;
using namespace vitreo::media;
using vitreo::mediatest::cached;
using vitreo::mediatest::EsStream;

namespace {

constexpr i64 kFrameHns = 333333;

bool is_hevc(const std::string& n) { return n.rfind("hevc", 0) == 0; }

VideoInput input_of(const EsStream& s, usize i) {
    VideoInput in;
    in.annexb = std::span<const u8>(s.bytes.data() + s.aus[i].offset, s.aus[i].size);
    in.pts = s.aus[i].pts;
    in.dts = s.aus[i].dts;
    in.duration = kFrameHns;
    in.has_pts = in.has_dts = in.has_duration = true;
    in.index = i;
    return in;
}

int barcode(const DecodedPicture& p) {
    const DecodedImage& img = *p.image;
    return mediatest::read_barcode(img.plane(0), img.pitch(0), img.width(), img.bytes_per_sample() == 2);
}

void collect(IVideoDecoder& d, std::vector<DecodedPicture>& out) {
    while (d.output_due())
        if (auto p = d.next_output(true)) out.push_back(std::move(*p));
}

std::vector<DecodedPicture> decode_all(IVideoDecoder& d, const EsStream& s) {
    std::vector<DecodedPicture> out;
    for (usize i = 0; i < s.aus.size(); ++i) {
        EXPECT_EQ(d.decode(input_of(s, i)), DecodeStatus::Accepted) << "AU " << i;
        collect(d, out);
    }
    d.drain();
    collect(d, out);
    return out;
}

TEST(VtVideoDecoder, AvailableOnThisMac) {
    EXPECT_TRUE(video_decoder_available(VideoCodec::H264, 8));
    EXPECT_TRUE(video_decoder_available(VideoCodec::Hevc, 8));
    EXPECT_TRUE(video_decoder_available(VideoCodec::Hevc, 10));
    EXPECT_FALSE(video_decoder_available(VideoCodec::H264, 10));
}

TEST(VtVideoDecoder, DecodesGeneratedStreamsInPtsOrder) {
    const std::vector<std::pair<std::string, int>> streams = {
        {"h264_a", 24}, {"h264_b", 12}, {"h264_1080", 4}, {"h264_vui", 6}, {"h264_change", 24},
        {"hevc_a", 24}, {"hevc_b", 12}, {"hevc_1080", 4}, {"hevc_main10", 12}, {"hevc_change", 24},
        {"hevc_main10_change", 24},
    };
    for (const auto& [name, split] : streams) {
        SCOPED_TRACE(name);
        const EsStream& s = cached(name);
        auto d = create_video_decoder(is_hevc(name) ? VideoCodec::Hevc : VideoCodec::H264);
        auto pics = decode_all(*d, s);
        ASSERT_EQ(pics.size(), s.aus.size());
        for (usize i = 0; i < pics.size(); ++i) {
            const int want = static_cast<int>(i) < split ? static_cast<int>(i) : static_cast<int>(i) - split;
            EXPECT_EQ(barcode(pics[i]), want) << "picture " << i;
            EXPECT_EQ(pics[i].pts, static_cast<i64>(i) * kFrameHns);
            EXPECT_TRUE(pics[i].has_pts);
            EXPECT_FALSE(pics[i].corrupt);
        }
        EXPECT_EQ(d->held(), 0u);
    }
    auto d = create_video_decoder(VideoCodec::H264);
    auto pics = decode_all(*d, cached("h264_a"));
    ASSERT_FALSE(pics.empty());
    const PictureFormat& f = pics[0].format;
    EXPECT_EQ(f.coded_width, 192u);
    EXPECT_EQ(f.coded_height, 144u);
    EXPECT_EQ(f.display_width, 176u);
    EXPECT_EQ(f.display_height, 144u);
    // Host fact the decoder MFTs build on: VideoToolbox returns the cropped picture
    // (the H.264 frame cropping window), not the 192-wide coded picture, so
    // the MFT's coded-size output has to fill the padding columns itself.
    EXPECT_EQ(pics[0].image->width(), 176u);
    EXPECT_EQ(pics[0].image->height(), 144u);
    EXPECT_EQ(pics[0].image->bytes_per_sample(), 1);
    auto h10 = create_video_decoder(VideoCodec::Hevc);
    auto ten = decode_all(*h10, cached("hevc_main10"));
    ASSERT_FALSE(ten.empty());
    EXPECT_EQ(ten[0].format.bit_depth, 10);
    EXPECT_EQ(ten[0].image->bytes_per_sample(), 2);
}

TEST(VtVideoDecoder, PixelExactnessAgainstSource) {
    for (const char* name : {"h264_a", "hevc_a"}) {
        SCOPED_TRACE(name);
        const auto* spec = mediatest::find_video_spec(name);
        auto d = create_video_decoder(is_hevc(name) ? VideoCodec::Hevc : VideoCodec::H264);
        auto pics = decode_all(*d, cached(name));
        ASSERT_EQ(pics.size(), 24u);
        for (usize i = 0; i < pics.size(); ++i) {
            const DecodedImage& img = *pics[i].image;
            double se = 0;
            u64 n = 0;
            for (u32 y = 16; y < pics[i].format.display_height; ++y)
                for (u32 x = 0; x < pics[i].format.display_width; ++x) {
                    const double diff =
                        double(img.plane(0)[u64{y} * img.pitch(0) + x]) - mediatest::source_luma(*spec, u32(i), x, y);
                    se += diff * diff;
                    ++n;
                }
            const double mse = se / double(n);
            const double psnr = mse == 0 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse);
            EXPECT_GE(psnr, 30.0) << "picture " << i;
            EXPECT_EQ(barcode(pics[i]), static_cast<int>(i));
        }
    }
}

TEST(VtVideoDecoder, FormatChangeKeepsOldPictures) {
    {
        auto d = create_video_decoder(VideoCodec::H264);
        auto pics = decode_all(*d, cached("h264_change"));
        ASSERT_EQ(pics.size(), 36u);
        for (usize i = 0; i < 24; ++i) EXPECT_EQ(pics[i].format.coded_width, 192u) << i;
        for (usize i = 24; i < 36; ++i) {
            EXPECT_EQ(pics[i].format.coded_width, 320u) << i;
            EXPECT_EQ(pics[i].format.display_height, 240u) << i;
        }
    }
    {
        auto d = create_video_decoder(VideoCodec::Hevc);
        auto pics = decode_all(*d, cached("hevc_main10_change"));
        ASSERT_EQ(pics.size(), 36u);
        for (usize i = 0; i < 24; ++i) {
            EXPECT_EQ(pics[i].format.bit_depth, 8) << i;
            EXPECT_EQ(pics[i].image->bytes_per_sample(), 1) << i;
        }
        for (usize i = 24; i < 36; ++i) {
            EXPECT_EQ(pics[i].format.bit_depth, 10) << i;
            EXPECT_EQ(pics[i].image->bytes_per_sample(), 2) << i;
        }
    }
}

TEST(VtVideoDecoder, FlushRequiresRandomAccess) {
    for (const char* name : {"h264_a", "hevc_a"}) {
        SCOPED_TRACE(name);
        const EsStream& s = cached(name);
        auto d = create_video_decoder(is_hevc(name) ? VideoCodec::Hevc : VideoCodec::H264);
        std::vector<DecodedPicture> out;
        for (usize i = 0; i < 8; ++i) ASSERT_EQ(d->decode(input_of(s, i)), DecodeStatus::Accepted);
        d->flush();
        EXPECT_EQ(d->held(), 0u);
        EXPECT_FALSE(d->output_due());
        for (usize i = 5; i < s.aus.size(); ++i) {
            const DecodeStatus st = d->decode(input_of(s, i));
            if (s.aus[i].pts < 12 * kFrameHns) EXPECT_EQ(st, DecodeStatus::SkippedUntilRandomAccess) << i;
            else EXPECT_EQ(st, DecodeStatus::Accepted) << i;
            collect(*d, out);
        }
        d->drain();
        collect(*d, out);
        ASSERT_EQ(out.size(), 12u);
        for (usize i = 0; i < out.size(); ++i) EXPECT_EQ(barcode(out[i]), static_cast<int>(12 + i));
    }
}

TEST(VtVideoDecoder, DrainRequiresRandomAccess) {
    const EsStream& s = cached("h264_a");
    auto d = create_video_decoder(VideoCodec::H264);
    std::vector<DecodedPicture> out;
    for (usize i = 0; i < 8; ++i) ASSERT_EQ(d->decode(input_of(s, i)), DecodeStatus::Accepted);
    d->drain();
    EXPECT_TRUE(d->output_due());
    collect(*d, out);
    ASSERT_EQ(out.size(), 8u);
    std::vector<int> bc;
    for (auto& p : out) bc.push_back(barcode(p));
    std::vector<int> want;
    for (usize i = 0; i < 8; ++i) want.push_back(static_cast<int>(s.aus[i].pts / kFrameHns));
    std::sort(want.begin(), want.end());
    EXPECT_EQ(bc, want);
    EXPECT_FALSE(s.aus[8].key);
    EXPECT_EQ(d->decode(input_of(s, 8)), DecodeStatus::SkippedUntilRandomAccess);
    EXPECT_EQ(d->decode(input_of(s, 12)), DecodeStatus::Accepted);
}

TEST(VtVideoDecoder, LowLatencyEmitsWithoutReorderDelay) {
    const EsStream& s = cached("h264_1080");
    auto d = create_video_decoder(VideoCodec::H264);
    d->set_low_latency(true);
    for (usize i = 0; i < s.aus.size(); ++i) {
        ASSERT_EQ(d->decode(input_of(s, i)), DecodeStatus::Accepted);
        EXPECT_TRUE(d->output_due()) << i;
        auto p = d->next_output(true);
        ASSERT_TRUE(p) << i;
        EXPECT_EQ(barcode(*p), static_cast<int>(i));
        EXPECT_EQ(d->held(), 0u);
    }
    // Without low latency an IDR is due at once (H.264 8.2.1: first in
    // output order of its sequence), and so is a picture whose PTS continues
    // the last output's PTS + duration; a picture after a PTS gap waits for
    // the reorder window.
    auto r = create_video_decoder(VideoCodec::H264);
    ASSERT_EQ(r->decode(input_of(s, 0)), DecodeStatus::Accepted);
    EXPECT_TRUE(r->output_due());
    ASSERT_TRUE(r->next_output(true));
    ASSERT_EQ(r->decode(input_of(s, 1)), DecodeStatus::Accepted);
    EXPECT_TRUE(r->output_due()) << "PTS continues the last output";
    ASSERT_TRUE(r->next_output(true));
    ASSERT_EQ(r->decode(input_of(s, 3)), DecodeStatus::Accepted);
    EXPECT_FALSE(r->output_due()) << "PTS gap (AU 2 not fed): held for reordering";
}

TEST(VtVideoDecoder, GarbageIsBadDataNotCrash) {
    const EsStream& s = cached("h264_a");
    const EsStream& g = cached("garbage");
    auto d = create_video_decoder(VideoCodec::H264);
    VideoInput junk;
    junk.annexb = g.bytes;
    EXPECT_NE(d->decode(junk), DecodeStatus::Accepted);
    std::vector<DecodedPicture> out;
    for (usize i = 0; i < 12; ++i) {
        (void)d->decode(input_of(s, i));
        collect(*d, out);
        if (i == 3) {
            (void)d->decode(junk);
            VideoInput half = input_of(s, 4);
            half.annexb = half.annexb.first(half.annexb.size() / 2);
            (void)d->decode(half);
        }
    }
    for (usize i = 12; i < s.aus.size(); ++i) {
        EXPECT_EQ(d->decode(input_of(s, i)), DecodeStatus::Accepted) << i;
        collect(*d, out);
    }
    d->drain();
    collect(*d, out);
    std::vector<int> late;
    for (auto& p : out)
        if (p.pts >= 12 * kFrameHns) late.push_back(barcode(p));
    std::vector<int> want;
    for (int i = 12; i < 24; ++i) want.push_back(i);
    EXPECT_EQ(late, want) << "decoding recovers at the next IDR";
    EXPECT_EQ(d->decode(VideoInput{}), DecodeStatus::BadData);
}

TEST(VtVideoDecoder, OutOfBandParameterSets) {
    for (const char* name : {"h264_a", "hevc_a"}) {
        SCOPED_TRACE(name);
        const bool hevc = is_hevc(name);
        const EsStream& s = cached(name);
        std::vector<u8> ps;
        std::vector<std::vector<u8>> stripped;
        for (usize i = 0; i < s.aus.size(); ++i) {
            std::vector<u8> au;
            for (auto nal : codec::split_annexb(std::span<const u8>(s.bytes.data() + s.aus[i].offset, s.aus[i].size))) {
                const u8 t = hevc ? codec::hevc_nal_type(nal) : codec::h264_nal_type(nal);
                const bool is_ps = hevc ? (t >= 32 && t <= 34) : (t == 7 || t == 8);
                std::vector<u8>& dst = is_ps ? ps : au;
                if (is_ps && i > 0) continue;
                dst.insert(dst.end(), {0, 0, 0, 1});
                dst.insert(dst.end(), nal.begin(), nal.end());
            }
            stripped.push_back(std::move(au));
        }
        auto d = create_video_decoder(hevc ? VideoCodec::Hevc : VideoCodec::H264);
        VideoInput first = input_of(s, 0);
        first.annexb = stripped[0];
        EXPECT_EQ(d->decode(first), DecodeStatus::NoParameterSets);
        d->set_out_of_band_parameter_sets(ps);
        std::vector<DecodedPicture> out;
        for (usize i = 0; i < s.aus.size(); ++i) {
            VideoInput in = input_of(s, i);
            in.annexb = stripped[i];
            EXPECT_EQ(d->decode(in), DecodeStatus::Accepted) << i;
            collect(*d, out);
        }
        d->drain();
        collect(*d, out);
        ASSERT_EQ(out.size(), 24u);
        for (usize i = 0; i < out.size(); ++i) EXPECT_EQ(barcode(out[i]), static_cast<int>(i));
    }
}

TEST(VtVideoDecoder, DestroyWithFramesInFlight) {
    const EsStream& s = cached("h264_a");
    const u64 before = apple::vt_late_callbacks();
    for (int rep = 0; rep < 50; ++rep) {
        auto d = create_video_decoder(VideoCodec::H264);
        for (usize i = 0; i < s.aus.size(); ++i) (void)d->decode(input_of(s, i));
        d.reset();
    }
    EXPECT_EQ(apple::vt_late_callbacks(), before);
}

TEST(VtVideoDecoder, ImageOutlivesDecoder) {
    const EsStream& s = cached("h264_a");
    std::shared_ptr<const DecodedImage> keep;
    {
        auto d = create_video_decoder(VideoCodec::H264);
        auto pics = decode_all(*d, s);
        ASSERT_EQ(pics.size(), 24u);
        keep = pics[5].image;
    }
    EXPECT_EQ(mediatest::read_barcode(keep->plane(0), keep->pitch(0), keep->width(), false), 5);
}

TEST(VtVideoDecoder, PushFrontUndoesNextOutput) {
    const EsStream& s = cached("h264_1080");
    auto d = create_video_decoder(VideoCodec::H264);
    d->set_low_latency(true);
    ASSERT_EQ(d->decode(input_of(s, 0)), DecodeStatus::Accepted);
    auto p = d->next_output(true);
    ASSERT_TRUE(p);
    d->push_front(*p);
    EXPECT_EQ(d->held(), 1u);
    EXPECT_TRUE(d->output_due());
    auto again = d->next_output(false);
    ASSERT_TRUE(again);
    EXPECT_EQ(again->image, p->image);
}

}  // namespace
