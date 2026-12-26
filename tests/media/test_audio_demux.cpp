// SPDX-License-Identifier: LGPL-2.1-only
//
// The ADTS, MPEG audio and WAVE demuxers over Vitreo's own files. Expected
// values cite tests/oracle_data/mf_m5_source_probe64.expected ("== Source
// <file>"); the in-box ADTS / MP3 sources deliver groups of frames (up to 1 s
// / 0.5 s), so a recorded "#1 time=" is the time of the first frame of the
// second group.

#include "media/contracts/demuxer.hpp"
#include "media/memory_source.hpp"
#include "media/mf_test_containers.hpp"

#include <gtest/gtest.h>

using namespace vitreo;
using namespace vitreo::media;
using vitreo::mediatest::container;
using vitreo::mediatest::MemorySource;

namespace {

struct Opened {
    std::vector<u8> bytes;
    std::unique_ptr<MemorySource> src;
    std::unique_ptr<IDemuxer> d;
    DemuxStatus status{DemuxStatus::IoError};
};

Opened open_as(std::vector<u8> bytes, ContainerKind kind, bool known_length = true) {
    Opened o;
    o.bytes = std::move(bytes);
    o.src = std::make_unique<MemorySource>(o.bytes, true, known_length);
    o.status = open_demuxer(kind, *o.src, o.d);
    return o;
}

std::vector<Packet> read_all(IDemuxer& d) {
    std::vector<Packet> out;
    Packet p;
    while (d.read(0, p) == DemuxStatus::Ok) out.push_back(p);
    return out;
}

usize bytes_of(const std::vector<Packet>& v, usize from, usize n) {
    usize s = 0;
    for (usize i = from; i < from + n && i < v.size(); ++i) s += v[i].data.size();
    return s;
}

}  // namespace

TEST(AdtsDemux, FramesTimesAndConfig) {
    auto o = open_as(container("aac_lc48.aac").bytes, ContainerKind::Adts);
    ASSERT_EQ(o.status, DemuxStatus::Ok);
    const auto& t = o.d->info().tracks[0];
    // "MF_MT_AUDIO_SAMPLES_PER_SECOND u32=48000", "MF_MT_AUDIO_NUM_CHANNELS u32=2"
    EXPECT_EQ(t.sample_rate, 48000u);
    EXPECT_EQ(t.channels, 2u);
    EXPECT_EQ(t.object_type, 2);
    EXPECT_EQ(t.codec_config.size(), 2u);
    auto f = read_all(*o.d);
    ASSERT_EQ(f.size(), 60u);
    // "#0 time=0 dur=9813318 len=3437": 46 whole frames with their headers.
    EXPECT_EQ(bytes_of(f, 0, 46), 3437u);
    // "#1 time=9813318 dur=2986662 len=1055"
    EXPECT_EQ(f[46].pts_hns, 9813318);
    EXPECT_EQ(bytes_of(f, 46, 14), 1055u);
    EXPECT_EQ(f[0].duration_hns, 213333);
    EXPECT_EQ(f[0].data[0], 0xFF);  // the ADTS header stays (MF_MT_AAC_PAYLOAD_TYPE u32=1)
    EXPECT_TRUE(f[0].discontinuity);
}

TEST(AdtsDemux, HeAacIsTheCoreRate) {
    // aac_he.aac: "MF_MT_AUDIO_SAMPLES_PER_SECOND u32=24000", "#1 time=9813318 len=637" (23 frames of 426666).
    auto o = open_as(container("aac_he.aac").bytes, ContainerKind::Adts);
    ASSERT_EQ(o.status, DemuxStatus::Ok);
    EXPECT_EQ(o.d->info().tracks[0].sample_rate, 24000u);
    auto f = read_all(*o.d);
    ASSERT_EQ(f.size(), 30u);
    EXPECT_EQ(f[23].pts_hns, 9813318);
    EXPECT_EQ(bytes_of(f, 23, 7), 637u);
}

TEST(AdtsDemux, UnknownLengthSourceStillReads) {
    auto o = open_as(container("aac_lc48.aac").bytes, ContainerKind::Adts, false);
    ASSERT_EQ(o.status, DemuxStatus::Ok);
    EXPECT_EQ(read_all(*o.d).size(), 60u);
}

TEST(MpegAudioDemux, CbrDurationAndFrames) {
    // mp3_44s.mp3: "MF_PD_DURATION u64=0,10448750", "MF_PD_AUDIO_ISVARIABLEBITRATE u32=0",
    // "MF_PD_AUDIO_ENCODING_BITRATE u32=128000", "#0 len=7941", "#1 time=4963256".
    auto o = open_as(container("mp3_44s.mp3").bytes, ContainerKind::MpegAudio);
    ASSERT_EQ(o.status, DemuxStatus::Ok);
    EXPECT_EQ(o.d->info().duration_hns, 10448750);
    EXPECT_FALSE(o.d->info().variable_bitrate);
    EXPECT_EQ(o.d->info().tracks[0].avg_bitrate, 128000u);
    EXPECT_EQ(o.d->info().tracks[0].sample_rate, 44100u);
    auto f = read_all(*o.d);
    ASSERT_EQ(f.size(), 40u);
    EXPECT_EQ(bytes_of(f, 0, 19), 7941u);
    EXPECT_EQ(f[19].pts_hns, 4963256);
    EXPECT_EQ(f[0].duration_hns, 261224);
}

TEST(MpegAudioDemux, XingInfoVbriAndId3) {
    {
        // mp3_xing.mp3 (Info + LAME): "MF_PD_DURATION u64=0,10709375" (17135 * 8 / 128000),
        // "ISVARIABLEBITRATE u32=0", "#0 len=7940" (the Info frame is delivered).
        auto o = open_as(container("mp3_xing.mp3").bytes, ContainerKind::MpegAudio);
        ASSERT_EQ(o.status, DemuxStatus::Ok);
        EXPECT_EQ(o.d->info().duration_hns, 10709375);
        EXPECT_FALSE(o.d->info().variable_bitrate);
        auto f = read_all(*o.d);
        ASSERT_EQ(f.size(), 41u);
        EXPECT_EQ(bytes_of(f, 0, 19), 7940u);
        // LAME tag fields as the generator wrote them (mf_test_containers.mm).
        EXPECT_EQ(o.d->info().tracks[0].encoder_delay, 576u);
        EXPECT_EQ(o.d->info().tracks[0].encoder_padding, 576u);
    }
    {
        // mp3_vbri.mp3: "MF_PD_DURATION u64=0,10448979" (40 frames), "ISVARIABLEBITRATE u32=1", "#0 len=7940".
        auto o = open_as(container("mp3_vbri.mp3").bytes, ContainerKind::MpegAudio);
        ASSERT_EQ(o.status, DemuxStatus::Ok);
        EXPECT_EQ(o.d->info().duration_hns, 10448979);
        EXPECT_TRUE(o.d->info().variable_bitrate);
        auto f = read_all(*o.d);
        EXPECT_EQ(bytes_of(f, 0, 19), 7940u);
    }
    {
        // mp3_id3.mp3: "MF_PD_DURATION u64=0,10448750", "#0 len=7941" (tags excluded).
        auto o = open_as(container("mp3_id3.mp3").bytes, ContainerKind::MpegAudio);
        ASSERT_EQ(o.status, DemuxStatus::Ok);
        EXPECT_EQ(o.d->info().duration_hns, 10448750);
        auto f = read_all(*o.d);
        ASSERT_EQ(f.size(), 40u);
        EXPECT_EQ(bytes_of(f, 0, 19), 7941u);
    }
}

TEST(MpegAudioDemux, Id3SizeBeyondFileIsNotAFrame) {
    auto b = container("mp3_44s.mp3").bytes;
    std::vector<u8> tag = {'I', 'D', '3', 4, 0, 0, 0x7F, 0x7F, 0x7F, 0x7F};  // 256 MiB tag body
    tag.insert(tag.end(), b.begin(), b.end());
    auto o = open_as(tag, ContainerKind::MpegAudio);
    EXPECT_EQ(o.status, DemuxStatus::InvalidFormat);
}

TEST(MpegAudioDemux, SeekGoesToTheFrameContainingTheTime) {
    auto o = open_as(container("mp3_44s.mp3").bytes, ContainerKind::MpegAudio);
    ASSERT_EQ(o.d->seek(5000000), DemuxStatus::Ok);
    Packet p;
    ASSERT_EQ(o.d->read(0, p), DemuxStatus::Ok);
    EXPECT_EQ(p.pts_hns, 19 * 261224);  // frame 19 spans 0.4963 .. 0.5224 s
    EXPECT_TRUE(p.discontinuity);
    EXPECT_EQ(o.d->seek(200000000), DemuxStatus::OutOfRange);
}

TEST(MpegAudioDemux, SeekWithAndWithoutXing) {
    // 1.0 s lies in frame 38 (38 * 261224 = 9926512 <= 10^7 < 39 * 261224):
    // both files' "#2 time=9926512" (the third grouped MF sample starts at
    // it). mp3_xing.mp3 delivers its Info frame first ("#0 len=7940", 41
    // frames), so the frame containing 1.0 s is its 40th packet. Seek to 0
    // starts at the first frame on both.
    for (const char* name : {"mp3_44s.mp3", "mp3_xing.mp3"}) {
        auto o = open_as(container(name).bytes, ContainerKind::MpegAudio);
        ASSERT_EQ(o.status, DemuxStatus::Ok) << name;
        auto all = read_all(*o.d);
        const usize info = std::string(name) == "mp3_xing.mp3" ? 1 : 0;
        ASSERT_EQ(o.d->seek(10000000), DemuxStatus::Ok) << name;
        Packet p;
        ASSERT_EQ(o.d->read(0, p), DemuxStatus::Ok) << name;
        EXPECT_EQ(p.pts_hns, 9926512) << name;
        EXPECT_TRUE(p.discontinuity) << name;
        EXPECT_EQ(p.data, all[38 + info].data) << name;
        ASSERT_EQ(o.d->seek(0), DemuxStatus::Ok) << name;
        ASSERT_EQ(o.d->read(0, p), DemuxStatus::Ok) << name;
        EXPECT_EQ(p.pts_hns, 0) << name;
        EXPECT_EQ(p.data, all[0].data) << name;
    }
}

TEST(MpegAudioDemux, LameDelayAndPadding) {
    // The LAME tag is read (mf_test_containers.mm writes delay 576, padding
    // 1152 - 576) but the in-box source does not trim with it: mp3_xing.mp3
    // has the same times as mp3_44s.mp3 ("#1 time=4963256" on both,
    // "#2 time=9926512") and its MF_PD_DURATION 10709375 is the byte
    // duration (17135 * 8 / 128000), not shortened by delay + padding.
    auto x = open_as(container("mp3_xing.mp3").bytes, ContainerKind::MpegAudio);
    ASSERT_EQ(x.status, DemuxStatus::Ok);
    EXPECT_EQ(x.d->info().tracks[0].encoder_delay, 576u);
    EXPECT_EQ(x.d->info().tracks[0].encoder_padding, 576u);
    EXPECT_EQ(x.d->info().duration_hns, 10709375);
    auto f = read_all(*x.d);
    ASSERT_EQ(f.size(), 41u);
    EXPECT_EQ(f[0].pts_hns, 0);
    EXPECT_EQ(f[19].pts_hns, 4963256);
    EXPECT_EQ(f[38].pts_hns, 9926512);
    EXPECT_EQ(f[0].duration_hns, 261224);
}

TEST(WaveDemux, SeekToTheDurationEndsTheStream) {
    // "-- pcm16.wav" (MF_PD_DURATION 5000000): "seek 0.5 s stream 0:
    // MEStreamSeeked[00000000 VT_I8=5000000] MEEndOfStream".
    auto o = open_as(container("pcm16.wav").bytes, ContainerKind::Wave);
    ASSERT_EQ(o.status, DemuxStatus::Ok);
    ASSERT_EQ(o.d->seek(5000000), DemuxStatus::Ok);
    Packet p;
    EXPECT_EQ(o.d->read(0, p), DemuxStatus::EndOfData);
    ASSERT_EQ(o.d->seek(4999999), DemuxStatus::Ok);
    ASSERT_EQ(o.d->read(0, p), DemuxStatus::Ok);
    EXPECT_TRUE(p.discontinuity);
    EXPECT_EQ(o.d->seek(5000001), DemuxStatus::OutOfRange);
}

TEST(WaveDemux, FormatsAndPacketSizes) {
    struct Case { const char* file; u16 tag; u32 channels, mask; usize len, packets; i64 dur; i64 total; };
    // "== Source <file>": "#0 time=0 dur=<dur> len=<len>", samples=<packets>, MF_PD_DURATION.
    const Case cases[] = {
        {"pcm16.wav", 1, 2, 0, 17640, 5, 1000000, 5000000},
        {"pcm8.wav", 1, 1, 0, 2205, 5, 1000000, 5000000},
        {"pcm24.wav", 1, 2, 0, 28800, 5, 1000000, 5000000},
        {"float32.wav", 3, 2, 0, 38400, 5, 1000000, 5000000},
        {"ext51.wav", 1, 6, 63, 57600, 5, 1000000, 5000000},
        {"ima_adpcm.wav", 0x11, 1, 0, 1024, 6, 922522, 5073873},
        {"mp3.wav", 0x55, 2, 0, 1600, 11, 1000000, 10448750},
        {"odd_chunks.wav", 1, 1, 0, 2205, 5, 1000000, 5000000},
    };
    for (const auto& c : cases) {
        auto o = open_as(container(c.file).bytes, ContainerKind::Wave);
        ASSERT_EQ(o.status, DemuxStatus::Ok) << c.file;
        const auto& t = o.d->info().tracks[0];
        EXPECT_EQ(t.format_tag, c.tag) << c.file;
        EXPECT_EQ(t.channels, c.channels) << c.file;
        EXPECT_EQ(t.channel_mask, c.mask) << c.file;
        EXPECT_EQ(o.d->info().duration_hns, c.total) << c.file;
        auto f = read_all(*o.d);
        ASSERT_EQ(f.size(), c.packets) << c.file;
        EXPECT_EQ(f[0].data.size(), c.len) << c.file;
        EXPECT_EQ(f[0].duration_hns, c.dur) << c.file;
        EXPECT_TRUE(f[0].key) << c.file;
    }
    // ima_adpcm.wav "#1 time=922522 dur=922523"
    auto o = open_as(container("ima_adpcm.wav").bytes, ContainerKind::Wave);
    auto f = read_all(*o.d);
    EXPECT_EQ(f[1].pts_hns, 922522);
    EXPECT_EQ(f[1].duration_hns, 922523);
}

TEST(WaveDemux, DataLongerThanFileEndsAtFileEnd) {
    auto b = container("pcm16.wav").bytes;
    // data chunk size field at 40 (RIFF, fmt (16), data header)
    ASSERT_TRUE(std::equal(b.begin() + 36, b.begin() + 40, "data"));
    b[40] = b[41] = b[42] = 0xFF;
    b[43] = 0x7F;
    auto o = open_as(b, ContainerKind::Wave);
    ASSERT_EQ(o.status, DemuxStatus::Ok);
    auto f = read_all(*o.d);
    ASSERT_EQ(f.size(), 5u);
    EXPECT_EQ(bytes_of(f, 0, 5), 88200u);
}

TEST(WaveDemux, ZeroChannelsAndRf64AreRefused) {
    auto b = container("pcm16.wav").bytes;
    b[22] = b[23] = 0;  // nChannels
    EXPECT_EQ(open_as(b, ContainerKind::Wave).status, DemuxStatus::InvalidFormat);
    auto r = container("pcm16.wav").bytes;
    r[0] = 'R', r[1] = 'F', r[2] = '6', r[3] = '4';
    EXPECT_EQ(open_as(r, ContainerKind::Wave).status, DemuxStatus::Unsupported);
}
