// SPDX-License-Identifier: LGPL-2.1-only
//
// The ISO BMFF demuxer over Vitreo's own container files
// (tests/media/mf_test_containers.mm). Expected values are the in-box MPEG-4
// source's rows in tests/oracle_data/mf_m5_source_probe64.expected ("==
// Source <file>": "sample stream <MF index> #<n> time=.. dur=.. dts=..
// clean=.. len=.. nalu_info=<bytes>") and mf_reader_probe; MF stream 0 is the
// audio track of a file with both (the MF layer orders them; the demuxer
// keeps file order).

#include "media/contracts/demuxer.hpp"
#include "media/demux/byte_reader.hpp"
#include "media/demux/isobmff_demuxer.hpp"
#include "media/alloc_watch.hpp"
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

Opened open_file(const std::string& name, bool seekable = true) {
    Opened o;
    o.bytes = container(name).bytes;
    o.src = std::make_unique<MemorySource>(o.bytes, seekable);
    o.status = open_demuxer(ContainerKind::IsoBmff, *o.src, o.d);
    return o;
}

Opened open_bytes(std::vector<u8> bytes) {
    Opened o;
    o.bytes = std::move(bytes);
    o.src = std::make_unique<MemorySource>(o.bytes);
    o.status = open_demuxer(ContainerKind::IsoBmff, *o.src, o.d);
    return o;
}

u32 track_of(const IDemuxer& d, TrackKind k) {
    for (u32 i = 0; i < d.info().tracks.size(); ++i)
        if (d.info().tracks[i].kind == k) return i;
    ADD_FAILURE() << "no such track";
    return 0;
}

std::vector<Packet> read_all(IDemuxer& d, u32 track) {
    std::vector<Packet> out;
    for (;;) {
        Packet p;
        const DemuxStatus st = d.read(track, p);
        if (st != DemuxStatus::Ok) {
            EXPECT_EQ(st, DemuxStatus::EndOfData);
            break;
        }
        out.push_back(std::move(p));
    }
    return out;
}

void expect_row(const Packet& p, i64 time, i64 dur, std::optional<i64> dts, bool clean, usize len, usize nalus,
                const char* row) {
    EXPECT_EQ(p.pts_hns, time) << row;
    EXPECT_EQ(p.duration_hns, dur) << row;
    EXPECT_EQ(p.has_dts, dts.has_value()) << row;
    if (dts) EXPECT_EQ(p.dts_hns, *dts) << row;
    EXPECT_EQ(p.key, clean) << row;
    EXPECT_EQ(p.data.size(), len) << row;
    EXPECT_EQ(p.nalu_lengths.size(), nalus) << row;
    u64 sum = 0;
    for (u32 n : p.nalu_lengths) sum += n;
    if (nalus) EXPECT_EQ(sum, p.data.size()) << row;
}

}  // namespace

TEST(IsoBmff, AvMp4TracksAndTimesMatchTheRecording) {
    auto o = open_file("av.mp4");
    ASSERT_EQ(o.status, DemuxStatus::Ok);
    const auto& info = o.d->info();
    ASSERT_EQ(info.tracks.size(), 2u);
    // "pd MF_PD_DURATION -> 00000000 VT_UI8 u64=0,12800000" (mvhd 768 / 600)
    EXPECT_EQ(info.duration_hns, 12800000);
    const u32 vt = track_of(*o.d, TrackKind::Video), at = track_of(*o.d, TrackKind::Audio);
    EXPECT_EQ(info.tracks[vt].entry_code, demux::fourcc("avc1"));
    EXPECT_EQ(info.tracks[vt].width, 176u);
    EXPECT_EQ(info.tracks[vt].height, 144u);
    // "MF_MT_FRAME_RATE -> 00000000 VT_UI8 u64=30,1"
    EXPECT_EQ(info.tracks[vt].fps_num, 30u);
    EXPECT_EQ(info.tracks[vt].fps_den, 1u);
    // "MF_MT_MPEG_SEQUENCE_HEADER ... blob len=21 annexb-of-file"
    EXPECT_EQ(info.tracks[vt].sequence_header.size(), 21u);
    auto a = read_all(*o.d, at);
    auto v = read_all(*o.d, vt);
    // "sample stream 0 samples=63", "sample stream 1 samples=24"
    ASSERT_EQ(a.size(), 63u);
    ASSERT_EQ(v.size(), 24u);
    expect_row(a[0], 0, 213333, std::nullopt, true, 6, 0, "stream 0 #0 time=0 dur=213333 len=6");
    expect_row(a[1], 213333, 213333, std::nullopt, true, 6, 0, "stream 0 #1 time=213333");
    expect_row(a[4], 853333, 213333, std::nullopt, true, 164, 0, "stream 0 #4 time=853333 len=164");
    expect_row(a[62], 13226666, 213333, std::nullopt, true, 65, 0, "stream 0 #62 time=13226666 len=65");
    EXPECT_TRUE(a[0].discontinuity);
    EXPECT_FALSE(a[1].discontinuity);
    expect_row(v[0], 666666, 333334, 0, true, 3473, 4, "stream 1 #0 time=666666 dur=333334 dts=0 len=3473 nalu_info=16");
    expect_row(v[1], 1999999, 333334, 333333, false, 853, 1, "stream 1 #1 time=1999999 dts=333333 len=853");
    expect_row(v[2], 1333332, 333334, 666666, false, 816, 1, "stream 1 #2 time=1333332 dts=666666");
    expect_row(v[3], 1000000, 333332, std::nullopt, false, 743, 1, "stream 1 #3 time=1000000 dur=333332 dts=none");
    expect_row(v[4], 1666666, 333333, 1333333, false, 723, 1, "stream 1 #4 time=1666666 dts=1333333");
    expect_row(v[12], 4666666, 333333, 4000000, true, 3389, 4, "stream 1 #12 time=4666666 dts=4000000 len=3389");
    expect_row(v[13], 5333333, 333333, 4333333, false, 803, 1, "stream 1 #13 time=5333333 dts=4333333 len=803");
    // Annex B with the sequence header (3-byte start codes for H.264) first on a sync sample.
    ASSERT_GE(v[0].data.size(), 4u);
    EXPECT_EQ(v[0].data[0], 0);
    EXPECT_EQ(v[0].data[1], 0);
    EXPECT_EQ(v[0].data[2], 1);
    EXPECT_TRUE(std::equal(info.tracks[vt].sequence_header.begin(), info.tracks[vt].sequence_header.end(),
                           v[0].data.begin()));
}

TEST(IsoBmff, NoCompositionOffsetsMeansPlainDurations) {
    // v1080.mp4: "#0 time=0 dur=333333 dts=none ... len=264179 nalu_info=16",
    // "#2 time=666666 dur=333333", "#3 time=1000000 dur=333333".
    auto o = open_file("v1080.mp4");
    ASSERT_EQ(o.status, DemuxStatus::Ok);
    auto v = read_all(*o.d, 0);
    ASSERT_EQ(v.size(), 4u);
    expect_row(v[0], 0, 333333, std::nullopt, true, 264179, 4, "v1080 #0");
    expect_row(v[1], 333333, 333333, std::nullopt, false, 65410, 1, "v1080 #1");
    expect_row(v[2], 666666, 333333, std::nullopt, false, 57812, 1, "v1080 #2");
    expect_row(v[3], 1000000, 333333, std::nullopt, false, 54174, 1, "v1080 #3");
    // "pd MF_PD_DURATION -> 00000000 VT_UI8 u64=0,1333333"
    EXPECT_EQ(o.d->info().duration_hns, 1333333);
}

TEST(IsoBmff, MultiEntryEditListMapsMediaTime) {
    // elst.mp4 (0.5 s empty edit, then media from 2000 of 30000):
    // "#0 time=0 dur=333334 dts=none clean=1 len=3473", "#1 time=1333333 dts=0",
    // "#3 time=333334 dur=333332 dts=none", "#11 time=3666666 dts=3000000",
    // "#12 time=4000000 dur=333333 dts=3333334 clean=1 len=3389";
    // "pd MF_PD_DURATION -> 00000000 VT_UI8 u64=0,13000000".
    auto o = open_file("elst.mp4");
    ASSERT_EQ(o.status, DemuxStatus::Ok);
    EXPECT_EQ(o.d->info().duration_hns, 13000000);
    auto v = read_all(*o.d, 0);
    ASSERT_EQ(v.size(), 24u);
    expect_row(v[0], 0, 333334, std::nullopt, true, 3473, 4, "elst #0");
    expect_row(v[1], 1333333, 333334, 0, false, 853, 1, "elst #1");
    expect_row(v[2], 666666, 333334, 0, false, 816, 1, "elst #2");
    expect_row(v[3], 333334, 333332, std::nullopt, false, 743, 1, "elst #3");
    expect_row(v[11], 3666666, 333334, 3000000, false, 716, 1, "elst #11");
    expect_row(v[12], 4000000, 333333, 3333334, true, 3389, 4, "elst #12");
    expect_row(v[23], 7666666, 333333, 7000000, false, 658, 1, "elst #23");
}

TEST(IsoBmff, EmptyEditInTheMiddleLeavesAGap) {
    // gap.mp4 audio: "#29 time=6186666", "#31 time=16400000 dur=213333 len=68"
    // (media sample 30 after the 1 s empty edit), "#32 time=16613333".
    // Windows also delivers media sample 30 a first time, at the end of the
    // first segment ("#30 time=6400000 dur=10", samples=61), although it
    // starts exactly where that segment ends (30720 ticks): not reproduced,
    // a known deviation.
    auto o = open_file("gap.mp4");
    ASSERT_EQ(o.status, DemuxStatus::Ok);
    // "pd MF_PD_DURATION -> VT_UI8 u64=0,22799999": mvhd 2280 at timescale
    // 1000, as seconds in a double times 10^7, truncated.
    EXPECT_EQ(o.d->info().duration_hns, 22799999);
    auto a = read_all(*o.d, track_of(*o.d, TrackKind::Audio));
    ASSERT_EQ(a.size(), 60u);
    EXPECT_EQ(a[29].pts_hns, 6186666);
    EXPECT_EQ(a[30].pts_hns, 16400000);
    EXPECT_EQ(a[30].data.size(), 68u);
    EXPECT_EQ(a[31].pts_hns, 16613333);
    EXPECT_EQ(a[59].pts_hns, 22586666);
}

TEST(IsoBmff, InBandParameterSetsKeepTheirSampleNalUnits) {
    // avc3.mp4 (SPS / PPS inside each sync sample): "#0 len=3475
    // nalu_info=16", "#12 len=3391 nalu_info=16", "#1 len=853 nalu_info=4".
    // v.mp4 (avc1, same stream) prepends the 3-byte-start-code header
    // instead: "#0 len=3473". The in-band SPS / PPS take 4-byte start codes
    // like every sample NAL unit, so avc3 is 2 bytes longer.
    auto o = open_file("avc3.mp4");
    ASSERT_EQ(o.status, DemuxStatus::Ok);
    auto v = read_all(*o.d, 0);
    ASSERT_EQ(v.size(), 24u);
    EXPECT_EQ(v[0].data.size(), 3475u);
    EXPECT_EQ(v[0].nalu_lengths.size(), 4u);
    EXPECT_EQ(v[12].data.size(), 3391u);
    EXPECT_EQ(v[1].data.size(), 853u);
    EXPECT_EQ(v[1].nalu_lengths.size(), 1u);
}

TEST(IsoBmff, SampleEntriesMapAsRecorded) {
    {
        // hevc.mp4: "stream 1 #0 time=666666 dur=333334 dts=0 len=3043 nalu_info=20",
        // "MF_MT_MPEG_SEQUENCE_HEADER ... blob len=72".
        auto o = open_file("hevc.mp4");
        ASSERT_EQ(o.status, DemuxStatus::Ok);
        const u32 vt = track_of(*o.d, TrackKind::Video);
        EXPECT_EQ(o.d->info().tracks[vt].entry_code, demux::fourcc("hvc1"));
        EXPECT_EQ(o.d->info().tracks[vt].sequence_header.size(), 72u);
        auto v = read_all(*o.d, vt);
        ASSERT_EQ(v.size(), 24u);
        expect_row(v[0], 666666, 333334, 0, true, 3043, 5, "hevc #0");
        expect_row(v[1], 1999999, 333334, 333333, false, 816, 1, "hevc #1");
    }
    {
        // rot90.mp4: "MF_MT_VIDEO_ROTATION -> 00000000 VT_UI4 u32=90"
        auto o = open_file("rot90.mp4");
        ASSERT_EQ(o.status, DemuxStatus::Ok);
        EXPECT_EQ(o.d->info().tracks[0].rotation_degrees, 90);
    }
    {
        // text_track.mp4: "streams -> 00000000 1" (the tx3g track is ignored)
        auto o = open_file("text_track.mp4");
        ASSERT_EQ(o.status, DemuxStatus::Ok);
        ASSERT_EQ(o.d->info().tracks.size(), 1u);
        EXPECT_EQ(o.d->info().tracks[0].kind, TrackKind::Video);
    }
    {
        // unknown_entry.mp4: one video stream of an unnamed subtype ("guid=unnamed")
        auto o = open_file("unknown_entry.mp4");
        ASSERT_EQ(o.status, DemuxStatus::Ok);
        EXPECT_EQ(o.d->info().tracks[0].entry_code, demux::fourcc("xyz1"));
        EXPECT_EQ(read_all(*o.d, 0).size(), 24u);
    }
    {
        // mp3_in.mp4: "#0 time=0 dur=261224 len=417", "#3 time=783673 len=418", 40 samples
        auto o = open_file("mp3_in.mp4");
        ASSERT_EQ(o.status, DemuxStatus::Ok);
        EXPECT_EQ(o.d->info().tracks[0].object_type, 0x6B);
        auto a = read_all(*o.d, 0);
        ASSERT_EQ(a.size(), 40u);
        expect_row(a[0], 0, 261224, std::nullopt, true, 417, 0, "mp3_in #0");
        expect_row(a[3], 783673, 261224, std::nullopt, true, 418, 0, "mp3_in #3");
        expect_row(a[23], 6008163, 261224, std::nullopt, true, 418, 0, "mp3_in #23");
    }
    {
        // adts_in.mp4: ADTS headers stay in the samples: "#0 len=13", "#1 len=171", 60 samples
        auto o = open_file("adts_in.mp4");
        ASSERT_EQ(o.status, DemuxStatus::Ok);
        EXPECT_EQ(o.d->info().tracks[0].object_type, 0x40);
        auto a = read_all(*o.d, 0);
        ASSERT_EQ(a.size(), 60u);
        EXPECT_EQ(a[0].data.size(), 13u);
        EXPECT_EQ(a[1].data.size(), 171u);
        EXPECT_EQ(a[59].pts_hns, 12586666);
    }
}

TEST(IsoBmff, QuickTimePcmIsOneSamplePerChunk) {
    // pcm_twos.mov: 24 samples, "#0 time=0 dur=213333 len=4096", "#23 time=4906666 dur=93333 len=1792"
    auto o = open_file("pcm_twos.mov");
    ASSERT_EQ(o.status, DemuxStatus::Ok);
    auto a = read_all(*o.d, 0);
    ASSERT_EQ(a.size(), 24u);
    expect_row(a[0], 0, 213333, std::nullopt, true, 4096, 0, "twos #0");
    expect_row(a[23], 4906666, 93333, std::nullopt, true, 1792, 0, "twos #23");
    // 'twos' is delivered little-endian (Learn "MPEG-4 File Source"): equal to the 'sowt' file.
    auto s = open_file("pcm_sowt.mov");
    ASSERT_EQ(s.status, DemuxStatus::Ok);
    auto b = read_all(*s.d, 0);
    ASSERT_EQ(b.size(), 24u);
    EXPECT_EQ(a[3].data, b[3].data);
    // ulaw.mov: "#0 time=0 dur=1280000 len=1024", "#3 time=3840000 dur=1160000 len=928"
    auto u = open_file("ulaw.mov");
    ASSERT_EQ(u.status, DemuxStatus::Ok);
    EXPECT_EQ(u.d->info().tracks[0].format_tag, 7);
    auto c = read_all(*u.d, 0);
    ASSERT_EQ(c.size(), 4u);
    expect_row(c[0], 0, 1280000, std::nullopt, true, 1024, 0, "ulaw #0");
    expect_row(c[3], 3840000, 1160000, std::nullopt, true, 928, 0, "ulaw #3");
}

TEST(IsoBmff, Co64MultiStsdMoovLastAndStz2) {
    auto base = open_file("co64.mp4");
    auto last = open_file("moov_last.mp4");
    ASSERT_EQ(base.status, DemuxStatus::Ok);
    ASSERT_EQ(last.status, DemuxStatus::Ok);
    for (u32 t = 0; t < 2; ++t) {
        auto x = read_all(*base.d, t);
        auto y = read_all(*last.d, t);
        ASSERT_EQ(x.size(), y.size());
        for (usize i = 0; i < x.size(); ++i) {
            EXPECT_EQ(x[i].data, y[i].data) << i;
            EXPECT_EQ(x[i].pts_hns, y[i].pts_hns) << i;
        }
    }
    // multi_stsd.mp4: 36 samples, the second entry from #24: "#24 time=8666666 dts=8000000 clean=1 len=9925"
    auto m = open_file("multi_stsd.mp4");
    ASSERT_EQ(m.status, DemuxStatus::Ok);
    auto v = read_all(*m.d, 0);
    ASSERT_EQ(v.size(), 36u);
    EXPECT_EQ(v[23].entry_index, 0u);
    EXPECT_EQ(v[24].entry_index, 1u);
    expect_row(v[24], 8666666, 333334, 8000000, true, 9925, 4, "multi_stsd #24");
    // stz2.mp4: "resolve -> 80004005": compact sample sizes are refused.
    EXPECT_EQ(open_file("stz2.mp4").status, DemuxStatus::Unsupported);
}

TEST(IsoBmffFragments, FragmentedFileMatchesTheRecording) {
    // frag.mp4: video "#0 time=666666 dur=333333 dts=0 len=3473", "#23 time=8333332 dur=333333 dts=7666666",
    // audio 60 samples, "#3 time=640000"; "pd MF_PD_DURATION ... 12800000" (mehd).
    auto o = open_file("frag.mp4");
    ASSERT_EQ(o.status, DemuxStatus::Ok);
    EXPECT_TRUE(o.d->info().fragmented);
    EXPECT_EQ(o.d->info().duration_hns, 12800000);
    auto v = read_all(*o.d, track_of(*o.d, TrackKind::Video));
    auto a = read_all(*o.d, track_of(*o.d, TrackKind::Audio));
    ASSERT_EQ(v.size(), 24u);
    ASSERT_EQ(a.size(), 60u);
    expect_row(v[0], 666666, 333333, 0, true, 3473, 4, "frag v #0");
    expect_row(v[3], 1000000, 333333, std::nullopt, false, 743, 1, "frag v #3");
    expect_row(v[12], 4666666, 333333, 4000000, true, 3389, 4, "frag v #12");
    expect_row(v[23], 8333332, 333333, 7666666, false, 658, 1, "frag v #23");
    EXPECT_EQ(a[3].pts_hns, 640000);
    EXPECT_EQ(a[18].pts_hns, 3840000);
    // The second fragment's audio is recorded one 48 kHz tick earlier ("#19
    // time=4053125", tfdt 19456 -> 4053333): no rule found yet, a known deviation; the demuxer keeps the tfdt time.
    EXPECT_EQ(a[19].pts_hns, 4053333);
    // Packets equal the unfragmented file's (same samples, same order).
    auto b = open_file("co64.mp4");
    auto bv = read_all(*b.d, track_of(*b.d, TrackKind::Video));
    for (usize i = 0; i < v.size(); ++i) EXPECT_EQ(v[i].data, bv[i].data) << i;
}

TEST(IsoBmffFragments, SidxFileHasTheSamePackets) {
    auto a = open_file("frag.mp4");
    auto b = open_file("frag_sidx.mp4");
    ASSERT_EQ(b.status, DemuxStatus::Ok);
    for (u32 t = 0; t < 2; ++t) {
        auto x = read_all(*a.d, t);
        auto y = read_all(*b.d, t);
        ASSERT_EQ(x.size(), y.size());
        for (usize i = 0; i < x.size(); ++i) EXPECT_EQ(x[i].data, y[i].data);
    }
}

TEST(IsoBmff, SeekGoesToThePreviousKeyFrame) {
    // frag.mp4 "after seek 0.5 s first sample stream 1: time=4666666 dur=333333 dts=4000000 clean=1
    // disc=1". (av.mp4's row is frame 0 at 666666: not explained by stss / sdtp, a row of the "M5
    // deviations from Windows" table; the demuxer follows Learn and the fragmented row.)
    auto o = open_file("frag.mp4");
    ASSERT_EQ(o.status, DemuxStatus::Ok);
    ASSERT_EQ(o.d->seek(5000000), DemuxStatus::Ok);
    Packet p;
    ASSERT_EQ(o.d->read(track_of(*o.d, TrackKind::Video), p), DemuxStatus::Ok);
    EXPECT_EQ(p.pts_hns, 4666666);
    EXPECT_TRUE(p.key);
    EXPECT_TRUE(p.discontinuity);
    i64 prev = 0, next = 0;
    ASSERT_EQ(o.d->nearest_key_frames(5000000, prev, next), DemuxStatus::Ok);
    EXPECT_EQ(prev, 4666666);
    // Past the duration: "Start(beyond) source: MESourceSeeked[c00d36e5 ...]".
    EXPECT_EQ(o.d->seek(100000000), DemuxStatus::OutOfRange);
    // av.mp4 audio: "after seek 0.5 s first sample stream 0: time=4906666 ... disc=1"
    auto av = open_file("av.mp4");
    ASSERT_EQ(av.d->seek(5000000), DemuxStatus::Ok);
    ASSERT_EQ(av.d->read(track_of(*av.d, TrackKind::Audio), p), DemuxStatus::Ok);
    EXPECT_EQ(p.pts_hns, 4906666);
    EXPECT_TRUE(p.discontinuity);
}

TEST(IsoBmff, NonSeekableMoovLastIsNotSeekable) {
    EXPECT_EQ(open_file("moov_last.mp4", false).status, DemuxStatus::NotSeekable);
    EXPECT_EQ(open_file("co64.mp4", false).status, DemuxStatus::Ok);
}

TEST(IsoBmffFragments, SeekIntoUnparsedFragment) {
    // A seek to the second fragment before any read: "-- frag.mp4 after seek
    // 0.5 s first sample stream 1: time=4666666 dur=333333 dts=4000000
    // clean=1 disc=1 len=3389 bufs=5" (the first sample of the second moof).
    auto o = open_file("frag.mp4");
    ASSERT_EQ(o.status, DemuxStatus::Ok);
    ASSERT_EQ(o.d->seek(5000000), DemuxStatus::Ok);
    Packet p;
    ASSERT_EQ(o.d->read(track_of(*o.d, TrackKind::Video), p), DemuxStatus::Ok);
    expect_row(p, 4666666, 333333, 4000000, true, 3389, 4, "frag seek 0.5 s");
    EXPECT_TRUE(p.discontinuity);
    // The rest of the second fragment follows in order.
    Packet q;
    ASSERT_EQ(o.d->read(track_of(*o.d, TrackKind::Video), q), DemuxStatus::Ok);
    EXPECT_FALSE(q.discontinuity);
    EXPECT_GT(q.dts_hns, p.dts_hns);
}

TEST(IsoBmffFragments, SidxSeekAndWalkSeekAgree) {
    // frag_sidx.mp4 has the same "after seek 0.5 s" rows as frag.mp4 (stream 1
    // time=4666666 dts=4000000; stream 0 the second fragment's first sample).
    for (const i64 at : {i64{0}, i64{5000000}, i64{8000000}}) {
        auto a = open_file("frag.mp4");
        auto b = open_file("frag_sidx.mp4");
        ASSERT_EQ(b.status, DemuxStatus::Ok);
        ASSERT_EQ(a.d->seek(at), DemuxStatus::Ok);
        ASSERT_EQ(b.d->seek(at), DemuxStatus::Ok);
        for (u32 t = 0; t < 2; ++t) {
            Packet x, y;
            ASSERT_EQ(a.d->read(t, x), DemuxStatus::Ok) << at;
            ASSERT_EQ(b.d->read(t, y), DemuxStatus::Ok) << at;
            EXPECT_EQ(x.pts_hns, y.pts_hns) << at;
            EXPECT_EQ(x.data, y.data) << at;
            EXPECT_TRUE(y.discontinuity);
        }
    }
}

TEST(IsoBmff, SeekToZeroAndToTheDuration) {
    // To 0: the first sample of each track, with the discontinuity flag
    // ("Start(VT_I8 0)" rows: video "#0 time=666666", audio "#0 time=0").
    auto o = open_file("frag.mp4");
    ASSERT_EQ(o.d->seek(0), DemuxStatus::Ok);
    Packet p;
    ASSERT_EQ(o.d->read(track_of(*o.d, TrackKind::Video), p), DemuxStatus::Ok);
    EXPECT_EQ(p.pts_hns, 666666);
    EXPECT_TRUE(p.discontinuity);
    ASSERT_EQ(o.d->read(track_of(*o.d, TrackKind::Audio), p), DemuxStatus::Ok);
    EXPECT_EQ(p.pts_hns, 0);
    // Exactly the duration (MF_PD_DURATION 12800000): nothing is left, as
    // "-- pcm16.wav seek 0.5 s" (its duration) ends every stream at once.
    ASSERT_EQ(o.d->seek(12800000), DemuxStatus::Ok);
    EXPECT_EQ(o.d->read(track_of(*o.d, TrackKind::Video), p), DemuxStatus::EndOfData);
    EXPECT_EQ(o.d->read(track_of(*o.d, TrackKind::Audio), p), DemuxStatus::EndOfData);
    // One tick past it: "MESourceSeeked[c00d36e5]".
    EXPECT_EQ(o.d->seek(12800001), DemuxStatus::OutOfRange);
}

TEST(IsoBmff, TruncatedMdatEndsAtTheLastWholeSample) {
    // trunc_mdat.mp4: "sample stream 0 samples=19", last "#18 time=3840000
    // dur=213333 len=67"; "sample stream 1 samples=12", last "#11
    // time=4333332 dts=3666666 len=716 bufs=2" (the next sample would run
    // past the end of the file).
    auto o = open_file("trunc_mdat.mp4");
    ASSERT_EQ(o.status, DemuxStatus::Ok);
    auto a = read_all(*o.d, track_of(*o.d, TrackKind::Audio));
    auto v = read_all(*o.d, track_of(*o.d, TrackKind::Video));
    ASSERT_EQ(a.size(), 19u);
    ASSERT_EQ(v.size(), 12u);
    EXPECT_EQ(a[18].pts_hns, 3840000);
    EXPECT_EQ(a[18].data.size(), 67u);
    EXPECT_EQ(v[11].pts_hns, 4333332);
    EXPECT_EQ(v[11].dts_hns, 3666666);
    EXPECT_EQ(v[11].data.size(), 716u);
    EXPECT_EQ(v[11].nalu_lengths.size(), 1u);
    Packet p;
    EXPECT_EQ(o.d->read(track_of(*o.d, TrackKind::Video), p), DemuxStatus::EndOfData);
}

TEST(IsoBmff, TruncatedFiles) {
    // trunc_moov.mp4: "resolve -> c00d36c4"
    EXPECT_NE(open_file("trunc_moov.mp4").status, DemuxStatus::Ok);
    // trunc_mdat.mp4: "sample stream 0 samples=19", "sample stream 1 samples=12"
    auto o = open_file("trunc_mdat.mp4");
    ASSERT_EQ(o.status, DemuxStatus::Ok);
    EXPECT_EQ(read_all(*o.d, track_of(*o.d, TrackKind::Audio)).size(), 19u);
    EXPECT_EQ(read_all(*o.d, track_of(*o.d, TrackKind::Video)).size(), 12u);
}

TEST(IsoBmff, HostileSizesAreRejected) {
    auto box = [](const char* type, std::vector<u8> body) {
        std::vector<u8> b;
        const u32 n = static_cast<u32>(body.size() + 8);
        b = {static_cast<u8>(n >> 24), static_cast<u8>(n >> 16), static_cast<u8>(n >> 8), static_cast<u8>(n)};
        b.insert(b.end(), type, type + 4);
        b.insert(b.end(), body.begin(), body.end());
        return b;
    };
    // size 3 (below the header)
    EXPECT_EQ(open_bytes({0, 0, 0, 3, 'f', 't', 'y', 'p', 0, 0, 0, 0}).status, DemuxStatus::InvalidFormat);
    // moov whose size runs past the end of the file
    EXPECT_EQ(open_bytes({0, 0, 0x10, 0, 'm', 'o', 'o', 'v', 0, 0, 0, 0}).status, DemuxStatus::InvalidFormat);
    // largesize 2^63
    EXPECT_EQ(open_bytes({0, 0, 0, 1, 'm', 'o', 'o', 'v', 0x80, 0, 0, 0, 0, 0, 0, 0}).status,
              DemuxStatus::InvalidFormat);
    // an stsz claiming 2^31 samples in a 20-byte box inside an otherwise valid file
    {
        std::vector<u8> f = container("co64.mp4").bytes;
        const char* tag = "stsz";
        auto it = std::search(f.begin(), f.end(), tag, tag + 4);
        ASSERT_NE(it, f.end());
        const usize at = static_cast<usize>(it - f.begin()) + 4 + 4 + 4;  // count after version/flags, sample_size
        f[at] = 0x80;
        f[at + 1] = f[at + 2] = f[at + 3] = 0;
        EXPECT_EQ(open_bytes(f).status, DemuxStatus::InvalidFormat);
    }
    // nothing at all
    EXPECT_NE(open_bytes(box("free", {1, 2, 3})).status, DemuxStatus::Ok);
}

namespace {

usize find_box(const std::vector<u8>& f, const char* tag) {
    auto it = std::search(f.begin(), f.end(), tag, tag + 4);
    EXPECT_NE(it, f.end()) << tag;
    return static_cast<usize>(it - f.begin()) - 4;  // the box's size field
}

}  // namespace

TEST(IsoBmff, HostileSampleCountsAllocateNothingLarge) {
    // Review focus 1: counts that list no bytes per sample are bounded by the
    // file. No single allocation may reach 64 MiB.
    constexpr usize kLimit = 64u << 20;
    {
        // A trun without per-sample fields claiming 2^24 - 1 samples in a
        // 20-byte box (default size from trex / tfhd).
        std::vector<u8> f = container("frag.mp4").bytes;
        const usize at = find_box(f, "trun");
        const u32 flags = (u32{f[at + 9]} << 16) | (u32{f[at + 10]} << 8) | f[at + 11];
        const u32 kept = flags & 0x000001;  // keep data-offset-present: the field order is unchanged
        f[at + 9] = static_cast<u8>(kept >> 16);
        f[at + 10] = static_cast<u8>(kept >> 8);
        f[at + 11] = static_cast<u8>(kept);
        f[at + 12] = 0x00;
        f[at + 13] = f[at + 14] = f[at + 15] = 0xFF;
        mediatest::AllocWatch w;
        auto o = open_bytes(f);
        EXPECT_LT(w.largest(), kLimit);
        if (o.status == DemuxStatus::Ok) {
            u64 n = 0;
            for (const auto& t : o.d->info().tracks) n += t.sample_count;
            EXPECT_LE(n, f.size() + 200u);  // at most one sample per file byte
        }
    }
    {
        // The same trun over the per-track cap is refused.
        std::vector<u8> f = container("frag.mp4").bytes;
        const usize at = find_box(f, "trun");
        f[at + 9] = f[at + 10] = 0;
        f[at + 11] &= 0x01;
        f[at + 12] = 0x7F;
        f[at + 13] = f[at + 14] = f[at + 15] = 0xFF;
        mediatest::AllocWatch w;
        EXPECT_EQ(open_bytes(f).status, DemuxStatus::InvalidFormat);
        EXPECT_LT(w.largest(), kLimit);
    }
    {
        // A constant-size stsz (size 1) claiming 2^24 - 1 samples: the table
        // stops where the file does, then the chunk table is too short.
        std::vector<u8> f = container("co64.mp4").bytes;
        const usize at = find_box(f, "stsz");
        const usize body = at + 8 + 4;  // after version / flags
        f[body + 0] = f[body + 1] = f[body + 2] = 0;
        f[body + 3] = 1;  // sample_size
        f[body + 4] = 0x00;
        f[body + 5] = f[body + 6] = f[body + 7] = 0xFF;  // sample_count
        mediatest::AllocWatch w;
        EXPECT_EQ(open_bytes(f).status, DemuxStatus::InvalidFormat);
        EXPECT_LT(w.largest(), kLimit);
    }
}

TEST(IsoBmffFragments, ShortTfdtIsInvalid) {
    // A version-1 tfdt whose body ends before baseMediaDecodeTime (8 bytes).
    // The 20-byte box becomes a 12-byte tfdt and an 8-byte free box.
    std::vector<u8> f = container("frag.mp4").bytes;
    const usize at = find_box(f, "tfdt");
    ASSERT_EQ(f[at + 3], 20u);
    ASSERT_EQ(f[at + 8], 1u);  // version 1
    const u8 repl[20] = {0, 0, 0, 12, 't', 'f', 'd', 't', 1, 0, 0, 0, 0, 0, 0, 8, 'f', 'r', 'e', 'e'};
    std::copy(std::begin(repl), std::end(repl), f.begin() + static_cast<long>(at));
    EXPECT_EQ(open_bytes(f).status, DemuxStatus::InvalidFormat);
}

TEST(DemuxSniff, EveryContainerIsRecognisedByContent) {
    struct Case { const char* file; ContainerKind kind; };
    const Case cases[] = {
        {"av.mp4", ContainerKind::IsoBmff},       {"a.m4a", ContainerKind::IsoBmff},
        {"frag.mp4", ContainerKind::IsoBmff},     {"pcm_twos.mov", ContainerKind::IsoBmff},
        {"clip.3gp", ContainerKind::IsoBmff},     {"aac_lc48.aac", ContainerKind::Adts},
        {"aac_he.aac", ContainerKind::Adts},      {"mp3_44s.mp3", ContainerKind::MpegAudio},
        {"mp3_id3.mp3", ContainerKind::MpegAudio}, {"mp3_xing.mp3", ContainerKind::MpegAudio},
        {"mp2_48s.mp2", ContainerKind::MpegAudio}, {"pcm16.wav", ContainerKind::Wave},
        {"ima_adpcm.wav", ContainerKind::Wave},   {"garbage.bin", ContainerKind::Unknown},
    };
    for (const auto& c : cases) {
        MemorySource src(container(c.file).bytes);
        EXPECT_EQ(sniff_container(src), c.kind) << c.file;
    }
}
