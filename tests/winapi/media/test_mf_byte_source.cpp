// SPDX-License-Identifier: LGPL-2.1-only
// MfByteSource, the demuxers' byte source over Vitreo's own and guest
// IMFByteStreams. Rules from mf_m5_source_probe "== Resolver byte streams"
// ("probe stream ..." rows): BeginRead / EndRead after a SetCurrentPosition,
// one read per request (short reads not looped), MFBYTESTREAM_IS_SEEKABLE
// reported, GetLength failure = unknown length.
#include "fake_byte_stream.hpp"
#include "host_mf_file_io.hpp"
#include "media/mf_test_containers.hpp"
#include "winapi/media/mfsrc/mf_byte_source.hpp"

#include <filesystem>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

class MfByteSourceTest : public FakeByteStreamFixture {
protected:
    std::vector<u8> pattern(usize n) {
        std::vector<u8> b(n);
        for (usize i = 0; i < n; ++i) b[i] = static_cast<u8>(i * 13 + 5);
        return b;
    }
};

TEST_P(MfByteSourceTest, ReadsAVitreoFileStreamWithoutGuestCalls) {
    char tmpl[] = "/tmp/vitreo_mfbsrc_XXXXXX";
    ASSERT_NE(::mkdtemp(tmpl), nullptr);
    const std::string root = tmpl;
    auto io = std::make_shared<HostMfFileIo>(root);
    mgr.services().files = io;
    const std::vector<u8> bytes = pattern(200000);
    {
        FILE* f = std::fopen((root + "/src.bin").c_str(), "wb");
        ASSERT_NE(f, nullptr);
        std::fwrite(bytes.data(), 1, bytes.size(), f);
        std::fclose(f);
    }
    const GuestAddr po = out_ptr();
    ASSERT_EQ(mgr.byte_streams().create_file(marshaler, 1, 0, 0, put_wstr(u"C:\\src.bin"), po), S_OK_HR);
    const GuestAddr bs = static_cast<GuestAddr>(rd_ptr(po));
    const u32 calls_before = vtable_calls.load();
    {
        MfByteSource src(mgr.byte_streams(), marshaler, bs);
        EXPECT_EQ(src.open_hr(), S_OK_HR);
        EXPECT_TRUE(src.is_vitreo_stream());
        EXPECT_TRUE(src.seekable());
        ASSERT_TRUE(src.length().has_value());
        EXPECT_EQ(*src.length(), bytes.size());
        MfByteSource::Binding bind(src, marshaler);
        std::vector<u8> out(150000);
        usize got = 0;
        ASSERT_EQ(src.read_at(30000, out, got), vitreo::media::DemuxStatus::Ok);
        EXPECT_EQ(got, out.size());
        EXPECT_TRUE(std::equal(out.begin(), out.end(), bytes.begin() + 30000));
        // Past the end: what is left, then nothing.
        ASSERT_EQ(src.read_at(190000, out, got), vitreo::media::DemuxStatus::Ok);
        EXPECT_EQ(got, 10000u);
        ASSERT_EQ(src.read_at(200000, out, got), vitreo::media::DemuxStatus::Ok);
        EXPECT_EQ(got, 0u);
        src.close(marshaler, false);
    }
    EXPECT_EQ(vtable_calls.load(), calls_before);  // Vitreo's own stream: no vtable round trip
    EXPECT_EQ(mgr.table().release(marshaler, bs), 0u);
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST_P(MfByteSourceTest, GuestReadsUseBeginReadAfterSetCurrentPosition) {
    auto st = make_fake_stream(pattern(5000));
    MfByteSource src(mgr.byte_streams(), marshaler, st->cell);
    EXPECT_FALSE(src.is_vitreo_stream());
    EXPECT_EQ(st->calls(), "caps len pos");
    MfByteSource::Binding bind(src, marshaler);
    std::vector<u8> out(16);
    usize got = 0;
    ASSERT_EQ(src.read_at(0, out, got), vitreo::media::DemuxStatus::Ok);
    EXPECT_EQ(got, 16u);
    // The position already 0: no SetCurrentPosition before the first read.
    std::vector<u8> big(1024);
    ASSERT_EQ(src.read_at(100, big, got), vitreo::media::DemuxStatus::Ok);
    EXPECT_EQ(got, 1024u);
    EXPECT_TRUE(std::equal(big.begin(), big.end(), st->data.begin() + 100));
    // Sequential: the stream is already there.
    ASSERT_EQ(src.read_at(1124, out, got), vitreo::media::DemuxStatus::Ok);
    EXPECT_EQ(st->calls(), "caps len pos BR(0,16) ER setpos(100) BR(100,1024) ER BR(1124,16) ER");
    EXPECT_EQ(src.reads(), 3u);
    src.close(marshaler, true);
    EXPECT_TRUE(st->closed);
    EXPECT_EQ(fake_refs(st->cell), 1u);  // our one reference returned
}

// mf_m5_source_probe: "probe stream 1-byte reads co64.mp4 (moov first) ->
// c00d36c4 ... BR(0,16) ER setpos(0) caps seek(0,0) BR(0,1024) ER close":
// one read per request; the demuxer sees the short result.
TEST_P(MfByteSourceTest, ShortReadsAreNotLooped) {
    auto st = make_fake_stream(pattern(4096));
    st->max_read = 1;
    MfByteSource src(mgr.byte_streams(), marshaler, st->cell);
    MfByteSource::Binding bind(src, marshaler);
    std::vector<u8> out(1024);
    usize got = 0;
    ASSERT_EQ(src.read_at(0, out, got), vitreo::media::DemuxStatus::Ok);
    EXPECT_EQ(got, 1u);
    EXPECT_EQ(st->begin_reads, 1u);
    // A container opened over such a stream fails (an ISO BMFF header needs 8 bytes).
    std::unique_ptr<vitreo::media::IDemuxer> dmx;
    const auto& file = mediatest::container("co64.mp4");
    auto st2 = make_fake_stream(file.bytes);
    st2->max_read = 1;
    MfByteSource src2(mgr.byte_streams(), marshaler, st2->cell);
    MfByteSource::Binding bind2(src2, marshaler);
    EXPECT_NE(vitreo::media::open_demuxer(vitreo::media::ContainerKind::IsoBmff, src2, dmx), vitreo::media::DemuxStatus::Ok);
    src.close(marshaler, false);
    src2.close(marshaler, false);
}

// mf_m5_source_probe: "probe stream not seekable moov_last.mp4 -> c00d36ee":
// the capability is reported; a forward-only stream refuses a read behind
// (or ahead of) its position.
TEST_P(MfByteSourceTest, NonSeekableMoovAtEnd) {
    const auto& file = mediatest::container("moov_last.mp4");
    auto st = make_fake_stream(file.bytes);
    st->seekable = false;
    MfByteSource src(mgr.byte_streams(), marshaler, st->cell);
    EXPECT_FALSE(src.seekable());
    MfByteSource::Binding bind(src, marshaler);
    std::vector<u8> out(64);
    usize got = 0;
    EXPECT_EQ(src.read_at(0, out, got), vitreo::media::DemuxStatus::Ok);
    EXPECT_EQ(src.read_at(1000, out, got), vitreo::media::DemuxStatus::NotSeekable);
    EXPECT_EQ(src.read_at(0, out, got), vitreo::media::DemuxStatus::NotSeekable);
    std::unique_ptr<vitreo::media::IDemuxer> dmx;
    auto st2 = make_fake_stream(file.bytes);
    st2->seekable = false;
    MfByteSource src2(mgr.byte_streams(), marshaler, st2->cell);
    MfByteSource::Binding bind2(src2, marshaler);
    EXPECT_EQ(vitreo::media::open_demuxer(vitreo::media::ContainerKind::IsoBmff, src2, dmx), vitreo::media::DemuxStatus::NotSeekable);
    EXPECT_EQ(src2.last_hr(), S_OK_HR);
    src.close(marshaler, false);
    src2.close(marshaler, false);
}

// mf_m5_source_probe: "probe stream GetLength fails ... -> 80004005": the
// failure is kept, the length unknown; reads still work.
TEST_P(MfByteSourceTest, UnknownLength) {
    auto st = make_fake_stream(pattern(300));
    st->length_fails = true;
    MfByteSource src(mgr.byte_streams(), marshaler, st->cell);
    EXPECT_FALSE(src.length().has_value());
    EXPECT_EQ(src.length_hr(), 0x80004005u);
    EXPECT_EQ(src.last_hr(), 0x80004005u);
    MfByteSource::Binding bind(src, marshaler);
    std::vector<u8> out(500);
    usize got = 0;
    ASSERT_EQ(src.read_at(0, out, got), vitreo::media::DemuxStatus::Ok);
    EXPECT_EQ(got, 300u);
    src.close(marshaler, false);
}

TEST_P(MfByteSourceTest, UnboundReadsFailAndNullStreamIsRefused) {
    auto st = make_fake_stream(pattern(10));
    MfByteSource src(mgr.byte_streams(), marshaler, st->cell);
    std::vector<u8> out(4);
    usize got = 0;
    EXPECT_EQ(src.read_at(0, out, got), vitreo::media::DemuxStatus::IoError);  // no Marshaler bound
    src.close(marshaler, false);
    MfByteSource none(mgr.byte_streams(), marshaler, 0);
    EXPECT_EQ(none.open_hr(), E_POINTER_HR);
}

INSTANTIATE_TEST_SUITE_P(, MfByteSourceTest, ::testing::Bool(), bits_name);

}  // namespace
