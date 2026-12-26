// SPDX-License-Identifier: LGPL-2.1-only
//
// D3D11 mode in the H.264 / HEVC decoder MFTs, on both
// bitnesses, over FakeD3D11Bridge devices and the real VideoToolbox decoder.
// Expectations follow mf_m4_d3d_video_probe{64,32} "== D3D video" and
// mf_m7_gpu_probe{64,32} "== M7 D3D video more" (winoracle-gpu, RTX 4080
// SUPER); rows are quoted at each test. Decoder timing (slice indices, which
// outputs land before the drain) is never pinned.
#include "fake_d3d11_bridge.hpp"
#include "mft_stream_driver.hpp"

#include "winapi/media/mfplat/mf_dxgi_exports.hpp"
#include "winapi/media/mfplat/mf_dxgi_manager.hpp"
#include "winapi/media/mft/mft_video_profile.hpp"

#include <deque>
#include <fstream>
#include <functional>
#include <tuple>
#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
namespace dx = vitreo::winapi::mfdxgi;

namespace {

class MfVideoDecoderD3D : public MftFixture {
protected:
    void SetUp() override {
        MftFixture::SetUp();
        mgr.runtime().staged_contracts = true;
        bridge = std::make_shared<FakeD3D11Bridge>(*this);
        mgr.services().d3d11 = bridge;
        dxe = create_mfplat_dxgi_exports(mgr);
        for (usize i = 0; i < dxe.entries.size(); ++i) dx_index[dxe.entries[i].name] = i;
        dev = bridge->make_device(1);
        manager = make_manager(dev, token);
    }
    void TearDown() override {
        for (auto& t : workers)
            if (t.joinable()) t.join();
        mgr.dxgi().shutdown(marshaler);
        MftFixture::TearDown();
    }
    GuestAddr make_manager(GuestAddr device, u32& tok) {
        auto it = dx_index.find("MFCreateDXGIDeviceManager");
        const GuestAddr t = alloc(4), out = out_ptr();
        place_args_on(cpu, {t, out});
        dxe.entries[it->second].handler(marshaler);
        tok = rd32(t);
        const GuestAddr mc = static_cast<GuestAddr>(rd_ptr(out));
        EXPECT_EQ(hr(MfIface::DxgiDeviceManager, mc, 7, {device, tok}), S_OK_HR);
        return mc;
    }
    const MftVideoProfile& profile_of(const std::string& stream) {
        return stream.rfind("hevc", 0) == 0 ? hevc_profile() : h264_profile();
    }
    /// A decoder in D3D mode with @p out_sub (NV12 / P010) for @p stream.
    GuestAddr d3d_mft(const std::string& stream, const MfGuid& out_sub, u32 w = 176, u32 h = 144) {
        const auto& p = profile_of(stream);
        const GuestAddr t = make_video_mft(p);
        EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, manager}), S_OK_HR);
        EXPECT_EQ(configure(t, p.inputs.front(), w, h, out_sub), S_OK_HR);
        return t;
    }
    /// ProcessOutput with pSample = @p in; {hr, the pSample written back}.
    std::pair<u32, GuestAddr> pull(GuestAddr t, GuestAddr in = 0) {
        const u32 sz = is64 ? 32 : 16;
        const GuestAddr db = alloc(sz);
        fill(db, sz, 0);
        EXPECT_TRUE(marshaler.write_ptr(db + (is64 ? 8 : 4), in).is_ok());
        const GuestAddr st = out_ptr();
        const u32 h = T(t, kTProcessOutput, {0, 1, db, st});
        return {h, static_cast<GuestAddr>(rd_ptr(db + (is64 ? 8 : 4)))};
    }
    /// Feeds @p s (AUs [first, last)) and pulls with NULL samples, renegotiating
    /// to @p out_sub on STREAM_CHANGE; keeps every output in @p outs.
    /// @p keep (when set) sees every output first; false releases it at once
    /// (the provided-sample cap is 12 for H.264, 11 for HEVC, so a stream
    /// longer than that cannot be held whole).
    void stream(GuestAddr t, const mediatest::EsStream& s, usize first, usize last, const MfGuid& out_sub,
                std::vector<GuestAddr>& outs, bool drain_at_end = true,
                std::function<bool(GuestAddr)> keep = {}) {
        const auto pull_all = [&] {
            for (int k = 0; k < 64; ++k) {
                auto [h, smp] = pull(t);
                if (h == kMfETransformStreamChange) {
                    EXPECT_EQ(set_output_subtype(t, &out_sub), S_OK_HR);
                    continue;
                }
                if (h != S_OK_HR) {
                    EXPECT_EQ(h, kMfETransformNeedMoreInput);
                    return;
                }
                if (!keep || keep(smp)) outs.push_back(smp);
                else (void)release(MfIface::Sample, smp);
            }
        };
        for (usize i = first; i < last; ++i) {
            const GuestAddr smp = au_sample(s, i, 333333);
            u32 h = process_input(t, smp);
            for (int k = 0; h == kMfENotAccepting && k < 8; ++k) {
                pull_all();
                h = process_input(t, smp);
            }
            EXPECT_EQ(h, S_OK_HR) << i;
            (void)release(MfIface::Sample, smp);
            pull_all();
        }
        if (drain_at_end) {
            EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageCommandDrain, 0}), S_OK_HR);
            pull_all();
        }
    }
    /// Feeds the whole stream and drains it, pulling with NULL samples only
    /// while fewer than @p limit outputs are held (a pull at the cap would wait).
    void feed_until(GuestAddr t, const mediatest::EsStream& s, usize limit, std::vector<GuestAddr>& outs) {
        const auto pull_some = [&] {
            while (outs.size() < limit) {
                auto [h, smp] = pull(t);
                if (h == kMfETransformStreamChange) {
                    EXPECT_EQ(set_output_subtype(t, &mft::MFVideoFormat_NV12), S_OK_HR);
                    continue;
                }
                if (h != S_OK_HR) return;
                outs.push_back(smp);
            }
        };
        for (usize i = 0; i < s.aus.size(); ++i) {
            const GuestAddr smp = au_sample(s, i, 333333);
            EXPECT_EQ(process_input(t, smp), S_OK_HR) << i;
            (void)release(MfIface::Sample, smp);
            pull_some();
        }
        EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageCommandDrain, 0}), S_OK_HR);
        pull_some();
    }
    struct OutFacts {
        u32 buffers{0};
        bool dxgi{false};
        u32 sub{~0u};
        GuestAddr texture{0};
        u32 cur{0}, max{0};
        bool tracked{false};
    };
    OutFacts facts(GuestAddr smp) {
        OutFacts f;
        auto s = mgr.samples().find(smp);
        if (!s) return f;
        f.buffers = static_cast<u32>(s->buffers().size());
        auto [ht, pt] = qi(MfIface::Sample, smp, dx::kIidIMFTrackedSample);
        f.tracked = ht == S_OK_HR;
        if (pt) (void)release(MfIface::TrackedSample, pt);
        if (f.buffers == 0) return f;
        const GuestAddr b = s->buffers()[0];
        auto [hd, pd] = qi(MfIface::MediaBuffer, b, dx::kIidIMFDXGIBuffer);
        f.dxgi = hd == S_OK_HR;
        if (pd) {
            const GuestAddr sub = alloc(4), to = out_ptr();
            (void)hr(MfIface::DxgiBuffer, pd, 4, {sub});
            f.sub = rd32(sub);
            (void)hr(MfIface::DxgiBuffer, pd, 3, {put_guid(dx::kIidID3D11Texture2D), to});
            f.texture = static_cast<GuestAddr>(rd_ptr(to));
            if (f.texture) --fake(f.texture).refs;
            (void)release(MfIface::DxgiBuffer, pd);
        }
        auto bo = mgr.buffers().find(b);
        f.cur = bo->current_length();
        f.max = bo->max_length();
        return f;
    }
    /// The barcode of the decoded picture a zero-copy texture aliases (the
    /// fake keeps the picture as the texture's keep-alive).
    int picture_barcode(GuestAddr texture, u32 slice = ~0u) {
        const auto& tex = bridge->texture(texture);
        std::shared_ptr<const void> keep = tex.keep_alive;
        if (slice != ~0u) {
            // An array slice (D1): the picture copied into it last.
            auto it = tex.slice_keep.find(slice);
            keep = it == tex.slice_keep.end() ? nullptr : it->second;
        }
        if (!keep) return -3;
        auto img = std::static_pointer_cast<const vitreo::media::DecodedImage>(keep);
        return mediatest::read_barcode(img->plane(0), img->pitch(0), img->width(), img->bytes_per_sample() == 2);
    }
    /// The barcode of the picture behind an output: its slice's for an array.
    int picture_barcode(const OutFacts& f) {
        if (f.texture == 0) return -4;
        return picture_barcode(f.texture, bridge->texture(f.texture).desc.array_size > 1 ? f.sub : ~0u);
    }
    const MftD3DOutput& d3d(GuestAddr t) { return mgr.table().find_as<MfVideoDecoderMft>(t)->d3d_output(); }
    u32 info_flags(GuestAddr t) {
        const GuestAddr info = alloc(12);
        fill(info, 12, 0);
        EXPECT_EQ(T(t, kTGetOutputStreamInfo, {0, info}), S_OK_HR);
        return rd32(info);
    }
    /// SetOutputType with a type built here (major, subtype, 176x144, 30/1),
    /// not one of the offered types.
    u32 set_output_direct(GuestAddr t, const MfGuid& sub, u32 flags = 0) {
        mfconv::Items items;
        mfconv::put_guid(items, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
        mfconv::put_guid(items, mfguid::MF_MT_SUBTYPE, sub);
        mfconv::put_u64(items, mfguid::MF_MT_FRAME_SIZE, (u64{176} << 32) | 144);
        mfconv::put_u64(items, mfguid::MF_MT_FRAME_RATE, (u64{30} << 32) | 1);
        const GuestAddr ty = new_type(items);
        const u32 h = T(t, kTSetOutputType, {0, ty, flags});
        (void)release(MfIface::MediaType, ty);
        return h;
    }
    void release_all(std::vector<GuestAddr>& outs) {
        for (GuestAddr s : outs) (void)release(MfIface::Sample, s);
        outs.clear();
    }

    std::shared_ptr<FakeD3D11Bridge> bridge;
    DllExports dxe;
    std::map<std::string, usize> dx_index;
    GuestAddr dev{0}, manager{0};
    u32 token{0};
    std::vector<std::thread> workers;
};

INSTANTIATE_TEST_SUITE_P(Bitness, MfVideoDecoderD3D, ::testing::Values(true, false), bits_name);

TEST_P(MfVideoDecoderD3D, SetD3DManagerWithAVitreoDeviceSucceeds) {
    // Learn "Supporting Direct3D 11 Video Decoding in Media Foundation":
    // QueryInterface(IMFDXGIDeviceManager), OpenDeviceHandle, GetVideoService(ID3D11Device).
    for (const char* stream : {"h264_a", "hevc_a"}) {
        SCOPED_TRACE(stream);
        const GuestAddr t = make_video_mft(profile_of(stream));
        const u32 before = mgr.table().find(manager)->object->refs.load();
        EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, manager}), S_OK_HR);
        EXPECT_EQ(mgr.table().find(manager)->object->refs.load(), before + 1);
        EXPECT_TRUE(d3d(t).active());
        EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, 0}), S_OK_HR);
        EXPECT_EQ(mgr.table().find(manager)->object->refs.load(), before);
        EXPECT_FALSE(d3d(t).active());
        (void)release(MfIface::Transform, t);
    }
    // A manager whose device is not Vitreo's keeps M3's refusal.
    const GuestAddr foreign = make_fake({dx::kIidID3D11Device});
    u32 tok = 0;
    const GuestAddr other = make_manager(foreign, tok);
    const GuestAddr t = make_video_mft(h264_profile());
    EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, other}), E_NOINTERFACE_HR);
    EXPECT_FALSE(d3d(t).active());
    (void)release(MfIface::Transform, t);
    (void)release(MfIface::DxgiDeviceManager, other);
}

TEST_P(MfVideoDecoderD3D, StreamInfoProvidesSamplesForEverySubtype) {
    const auto info = [&](GuestAddr t) {
        const GuestAddr i = alloc(12);
        fill(i, 12, 0);
        EXPECT_EQ(T(t, kTGetOutputStreamInfo, {0, i}), S_OK_HR);
        return std::pair<u32, u32>{rd32(i), rd32(i + 4)};
    };
    // "H264 h264_a with MFVideoFormat_<X> GetOutputStreamInfo -> 00000000
    // flags=...|MFT_OUTPUT_STREAM_PROVIDES_SAMPLES size=50688" for NV12, YV12,
    // IYUV, I420, YUY2; 1080p "size=4147200".
    for (const MfGuid* sub : {&mft::MFVideoFormat_NV12, &mft::MFVideoFormat_YV12, &mft::MFVideoFormat_IYUV,
                              &mft::MFVideoFormat_I420, &mft::MFVideoFormat_YUY2}) {
        const GuestAddr t = d3d_mft("h264_a", *sub);
        EXPECT_EQ(info(t), (std::pair<u32, u32>{0x107u, 50688u}));
        (void)release(MfIface::Transform, t);
    }
    {
        const GuestAddr t = d3d_mft("h264_a", mft::MFVideoFormat_NV12, 1920, 1080);
        EXPECT_EQ(info(t), (std::pair<u32, u32>{0x107u, 4147200u}));
        // "SET_D3D_MANAGER(0) mid-stream ... after clear GetOutputStreamInfo ... size=4177920"
        // is the coded size (1920x1088) of the output type after the stream change;
        // configured at 1920x1080 here, M3's rule gives that frame size.
        EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, 0}), S_OK_HR);
        EXPECT_EQ(info(t), (std::pair<u32, u32>{0x7u, 1920u * 1080u * 2u}));
        (void)release(MfIface::Transform, t);
    }
    // "HEVC hevc_a GetOutputStreamInfo -> ... |PROVIDES_SAMPLES size=38016".
    const GuestAddr t = d3d_mft("hevc_a", mft::MFVideoFormat_NV12);
    EXPECT_EQ(info(t), (std::pair<u32, u32>{0x107u, 38016u}));
    (void)release(MfIface::Transform, t);
}

TEST_P(MfVideoDecoderD3D, D3DOutputTypeLists) {
    const auto offered = [&](GuestAddr t) {
        std::vector<MfGuid> subs;
        for (u32 i = 0;; ++i) {
            const GuestAddr o = out_ptr();
            const u32 h = T(t, kTGetOutputAvailableType, {0, i, o});
            if (h != S_OK_HR) {
                EXPECT_EQ(h, 0xC00D36B9u);
                break;
            }
            const GuestAddr ty = static_cast<GuestAddr>(rd_ptr(o));
            subs.push_back(mfconv::get_guid(items_of(ty), mfguid::MF_MT_SUBTYPE).value_or(MfGuid{}));
            (void)release(MfIface::MediaType, ty);
        }
        return subs;
    };
    // "H264 h264_a output types -> c00d36b9 count=5 [NV12,YV12,IYUV,I420,YUY2]".
    const GuestAddr h = d3d_mft("h264_a", mft::MFVideoFormat_NV12);
    EXPECT_EQ(offered(h), (std::vector<MfGuid>{mft::MFVideoFormat_NV12, mft::MFVideoFormat_YV12, mft::MFVideoFormat_IYUV,
                                               mft::MFVideoFormat_I420, mft::MFVideoFormat_YUY2}));
    (void)release(MfIface::Transform, h);
    // "HEVC hevc_a output types -> c00d36b9 count=1 [NV12]"; "hevc_main10 before
    // the stream output types -> c00d36b9 count=1 [NV12]".
    for (const char* stream : {"hevc_a", "hevc_main10"}) {
        SCOPED_TRACE(stream);
        const GuestAddr t = d3d_mft(stream, mft::MFVideoFormat_NV12);
        EXPECT_EQ(offered(t), std::vector<MfGuid>{mft::MFVideoFormat_NV12});
        // "D3D mode MFVideoFormat_YV12 SetOutputType -> c00d36b9" (IYUV, I420, YUY2 alike).
        for (const MfGuid* sub : {&mft::MFVideoFormat_YV12, &mft::MFVideoFormat_IYUV, &mft::MFVideoFormat_I420,
                                  &mft::MFVideoFormat_YUY2})
            EXPECT_EQ(set_output_direct(t, *sub), 0xC00D36B9u);
        // "SetOutputType(P010 major+subtype+size+rate) before the stream -> 00000000",
        // "SetOutputType(P010) TEST_ONLY before the stream -> 00000000".
        EXPECT_EQ(set_output_direct(t, mft::MFVideoFormat_P010, kMftSetTypeTestOnly), S_OK_HR);
        EXPECT_EQ(set_output_direct(t, mft::MFVideoFormat_P010), S_OK_HR);
        (void)release(MfIface::Transform, t);
    }
}

TEST_P(MfVideoDecoderD3D, H264NonTextureSubtypesOutputNothing) {
    // "H264 h264_a D3D mode MFVideoFormat_YV12 SetOutputType -> 00000000",
    // "... first provided sample: none" after 8 AUs and a drain (no stream
    // change either); IYUV, I420, YUY2 alike.
    const auto& s = mediatest::cached("h264_a");
    for (const MfGuid* sub : {&mft::MFVideoFormat_YV12, &mft::MFVideoFormat_IYUV, &mft::MFVideoFormat_I420,
                              &mft::MFVideoFormat_YUY2}) {
        const GuestAddr t = d3d_mft("h264_a", *sub);
        int changes = 0, outputs = 0;
        for (usize i = 0; i < 8; ++i) {
            const GuestAddr smp = au_sample(s, i, 333333);
            EXPECT_EQ(process_input(t, smp), S_OK_HR) << i;
            (void)release(MfIface::Sample, smp);
            for (int k = 0; k < 4; ++k) {
                auto [h, o] = pull(t);
                if (h == kMfETransformStreamChange) ++changes;
                if (h == S_OK_HR) ++outputs;
                if (o) (void)release(MfIface::Sample, o);
                if (h == kMfETransformNeedMoreInput) break;
            }
        }
        EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageCommandDrain, 0}), S_OK_HR);
        auto [h, o] = pull(t);
        EXPECT_EQ(h, kMfETransformNeedMoreInput);
        EXPECT_EQ(o, 0u);
        EXPECT_EQ(changes, 0);
        EXPECT_EQ(outputs, 0);
        EXPECT_EQ(d3d(t).outstanding(), 0u);
        (void)release(MfIface::Transform, t);
    }
}

TEST_P(MfVideoDecoderD3D, H264OutputsAreSlicesOfOneArray) {
    // "H264 h264_a drain texture: 192x144 fmt=DXGI_FORMAT_NV12 array=23 mips=1
    // usage=D3D11_USAGE_DEFAULT bind=D3D11_BIND_DECODER misc=0 cpu=0",
    // "outputs=24 distinct_textures=1 subs=[...]" (which slice is decoder
    // timing, never pinned): one array of MaxDpbFrames + 7 slices, one GPU copy
    // per picture into a free slice, no CPU plane copy.
    const GuestAddr t = d3d_mft("h264_a", mft::MFVideoFormat_NV12);
    const u64 cpu_before = MfVideoDecoderMft::cpu_plane_copies();
    std::vector<GuestAddr> outs;
    const auto& s = mediatest::cached("h264_a");
    int index = 0;
    std::set<GuestAddr> textures;
    std::set<u32> held_slices;
    stream(t, s, 0, s.aus.size(), mft::MFVideoFormat_NV12, outs, true, [&](GuestAddr smp) {
        SCOPED_TRACE(index);
        const OutFacts f = facts(smp);
        EXPECT_TRUE(f.tracked);
        EXPECT_EQ(f.buffers, 1u);
        EXPECT_TRUE(f.dxgi);
        EXPECT_LT(f.sub, 23u);
        EXPECT_EQ(f.cur, f.max);
        EXPECT_EQ(f.max, 192u * 216u);
        EXPECT_NE(f.texture, 0u);
        if (f.texture == 0) return false;
        const MfTextureDesc want{192, 144, 1, 23, dx::kDxgiFormatNV12, dx::kUsageDefault, dx::kBindDecoder, 0, 0};
        EXPECT_EQ(bridge->texture(f.texture).desc, want);
        EXPECT_EQ(picture_barcode(f), index);
        textures.insert(f.texture);
        auto o = mgr.samples().find(smp);
        EXPECT_EQ(o->sample_time().value_or(-1), static_cast<i64>(index) * 333333);
        EXPECT_EQ(o->attrs.get_u32(mft::MFSampleExtension_CleanPoint).value_or(9), 1u);
        ++index;
        if (index > 4) return false;  // hold the first four, release the rest at once
        EXPECT_TRUE(held_slices.insert(f.sub).second);  // a held slice is never written again
        return true;
    });
    EXPECT_EQ(index, 24);
    EXPECT_EQ(textures.size(), 1u);
    EXPECT_EQ(d3d(t).array_texture(), *textures.begin());
    EXPECT_EQ(d3d(t).slice_outputs(), 24u);
    EXPECT_EQ(d3d(t).zero_copy_outputs(), 0u);
    EXPECT_EQ(bridge->calls.copy_slice, 24u);
    EXPECT_EQ(MfVideoDecoderMft::cpu_plane_copies(), cpu_before);
    // The held slices still hold their pictures after 20 more copies.
    for (usize i = 0; i < outs.size(); ++i) EXPECT_EQ(picture_barcode(facts(outs[i])), static_cast<int>(i));
    EXPECT_TRUE(eventually([&] { return d3d(t).outstanding() == 4; }));
    release_all(outs);
    EXPECT_TRUE(eventually([&] { return d3d(t).outstanding() == 0; }));
    (void)release(MfIface::Transform, t);
    // "H264 h264_1080 drain texture: 1920x1088 fmt=DXGI_FORMAT_NV12 array=11".
    const GuestAddr t1 = d3d_mft("h264_1080", mft::MFVideoFormat_NV12, 1920, 1080);
    stream(t1, mediatest::cached("h264_1080"), 0, mediatest::cached("h264_1080").aus.size(), mft::MFVideoFormat_NV12,
           outs, true, [&](GuestAddr smp) {
               const OutFacts f = facts(smp);
               const MfTextureDesc& d = bridge->texture(f.texture).desc;
               EXPECT_EQ(d.array_size, 11u);
               EXPECT_EQ(d.width, 1920u);
               EXPECT_EQ(d.height, 1088u);
               EXPECT_LT(f.sub, 11u);
               return false;
           });
    EXPECT_GT(d3d(t1).slice_outputs(), 0u);
    (void)release(MfIface::Transform, t1);
}

TEST_P(MfVideoDecoderD3D, ClientSampleRows) {
    const auto client_sample = [&] {
        const GuestAddr c = new_sample();
        add_buffer(c, mem_buffer(nullptr, 0, 176 * 144 * 2));
        return c;
    };
    const auto& h264 = mediatest::cached("h264_a");
    {
        // "H264 h264_a ProcessOutput with a client sample -> c00d6d72 sample=client":
        // nothing due. Windows had one AU in; when VideoToolbox's first picture
        // becomes due is decoder timing, so the state here is "no input yet".
        const GuestAddr t = d3d_mft("h264_a", mft::MFVideoFormat_NV12);
        const GuestAddr c = client_sample();
        auto [h, back] = pull(t, c);
        EXPECT_EQ(h, kMfETransformNeedMoreInput);
        EXPECT_EQ(back, c);
        (void)release(MfIface::Sample, c);
        (void)release(MfIface::Transform, t);
    }
    {
        // "COMMAND_DRAIN after 6 AUs, no pulls"; "client sample after drain 0 ->
        // c00d6d61 sample=client status=0x100", "1 -> 00000000 sample=other".
        const GuestAddr t = d3d_mft("h264_a", mft::MFVideoFormat_NV12);
        for (usize i = 0; i < 6; ++i) {
            const GuestAddr smp = au_sample(h264, i, 333333);
            ASSERT_EQ(process_input(t, smp), S_OK_HR);
            (void)release(MfIface::Sample, smp);
        }
        ASSERT_EQ(T(t, kTProcessMessage, {kMftMessageCommandDrain, 0}), S_OK_HR);
        const GuestAddr c = client_sample();
        auto [h0, b0] = pull(t, c);
        EXPECT_EQ(h0, kMfETransformStreamChange);
        EXPECT_EQ(b0, c);
        ASSERT_EQ(set_output_subtype(t, &mft::MFVideoFormat_NV12), S_OK_HR);
        for (int k = 1; k < 3; ++k) {
            auto [h, back] = pull(t, c);
            EXPECT_EQ(h, S_OK_HR) << k;
            EXPECT_NE(back, c) << k;
            EXPECT_TRUE(facts(back).dxgi) << k;
            EXPECT_EQ(picture_barcode(facts(back)), k - 1);
            if (back != c && back != 0) (void)release(MfIface::Sample, back);
        }
        EXPECT_EQ(mgr.table().find(c)->object->refs.load(), 1u);  // the client's reference only
        (void)release(MfIface::Sample, c);
        (void)release(MfIface::Transform, t);
    }
    // "HEVC hevc_a client sample after drain N -> 80070057 sample=client status=0x0"
    // (hevc_main10 alike), and before anything is due.
    for (const char* stream : {"hevc_a", "hevc_main10"}) {
        SCOPED_TRACE(stream);
        const auto& s = mediatest::cached(stream);
        const GuestAddr t = d3d_mft(stream, mft::MFVideoFormat_NV12);
        const GuestAddr c = client_sample();
        auto [h, back] = pull(t, c);
        EXPECT_EQ(h, E_INVALIDARG_HR);
        EXPECT_EQ(back, c);
        for (usize i = 0; i < 6; ++i) {
            const GuestAddr smp = au_sample(s, i, 333333);
            ASSERT_EQ(process_input(t, smp), S_OK_HR);
            (void)release(MfIface::Sample, smp);
        }
        ASSERT_EQ(T(t, kTProcessMessage, {kMftMessageCommandDrain, 0}), S_OK_HR);
        for (int k = 0; k < 3; ++k) {
            auto [h2, b2] = pull(t, c);
            EXPECT_EQ(h2, E_INVALIDARG_HR) << k;
            EXPECT_EQ(b2, c) << k;
        }
        (void)release(MfIface::Sample, c);
        (void)release(MfIface::Transform, t);
    }
}

TEST_P(MfVideoDecoderD3D, AllocatorAttributesAsRecorded) {
    struct Case {
        const char* name;
        std::vector<std::pair<MfGuid, u32>> stream_attrs, mft_attrs;
        u32 bind, misc;
        bool zero_copy;
    };
    // mf_m4_d3d_video_probe "H264 h264_a [<case>] texture: ... usage=D3D11_USAGE_DEFAULT bind=... misc=...".
    const Case cases[] = {
        {"stream BINDFLAGS=SHADER_RESOURCE", {{dx::MF_SA_D3D11_BINDFLAGS, 0x8}}, {}, 0x208, 0, true},
        {"stream BINDFLAGS=DECODER|SHADER_RESOURCE", {{dx::MF_SA_D3D11_BINDFLAGS, 0x208}}, {}, 0x208, 0, true},
        {"mft BINDFLAGS=DECODER|SHADER_RESOURCE", {}, {{dx::MF_SA_D3D11_BINDFLAGS, 0x208}}, 0x200, 0, true},
        {"stream USAGE=STAGING", {{dx::MF_SA_D3D11_USAGE, 3}}, {}, 0x200, 0, true},
        {"stream SHARED=1", {{dx::MF_SA_D3D11_SHARED, 1}}, {}, 0x200, 0x100, false},
        {"stream SHARED_WITHOUT_MUTEX=1", {{dx::MF_SA_D3D11_SHARED_WITHOUT_MUTEX, 1}}, {}, 0x200, 0x2, false},
    };
    const auto set_attrs = [&](GuestAddr t, u32 slot, std::vector<std::pair<MfGuid, u32>> const& kv, bool stream) {
        if (kv.empty()) return;
        const GuestAddr ao = out_ptr();
        ASSERT_EQ(stream ? T(t, kTGetOutputStreamAttributes, {0, ao}) : T(t, kTGetAttributes, {ao}), S_OK_HR);
        const GuestAddr attrs = static_cast<GuestAddr>(rd_ptr(ao));
        for (const auto& [k, v] : kv) mgr.table().find_as<MfAttributeObject>(attrs)->attrs.set_u32(marshaler, k, v);
        (void)release(MfIface::Attributes, attrs);
        (void)slot;
    };
    for (const char* stream_name : {"h264_a", "hevc_a"}) {
        const bool hevc = std::string(stream_name) == "hevc_a";
        const auto& s = mediatest::cached(stream_name);
        for (const Case& c : cases) {
            SCOPED_TRACE(std::string(stream_name) + " " + c.name);
            const GuestAddr t = make_video_mft(profile_of(stream_name));
            set_attrs(t, 0, c.stream_attrs, true);
            set_attrs(t, 0, c.mft_attrs, false);
            ASSERT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, manager}), S_OK_HR);
            ASSERT_EQ(configure(t, profile_of(stream_name).inputs.front(), 176, 144, mft::MFVideoFormat_NV12), S_OK_HR);
            std::vector<GuestAddr> outs;
            stream(t, s, 0, 8, mft::MFVideoFormat_NV12, outs);
            if (hevc && c.misc == 0x100) {
                // "HEVC hevc_a [stream SHARED=1] outputs=0 distinct_textures=0 subs=[]".
                EXPECT_TRUE(outs.empty());
                release_all(outs);
                (void)release(MfIface::Transform, t);
                continue;
            }
            ASSERT_FALSE(outs.empty());
            const MfTextureDesc d = bridge->texture(facts(outs[0]).texture).desc;
            EXPECT_EQ(d.usage, dx::kUsageDefault);
            EXPECT_EQ(d.cpu_access_flags, 0u);
            EXPECT_EQ(d.bind_flags, c.bind);
            EXPECT_EQ(d.misc_flags, c.misc);
            EXPECT_EQ(d.format, dx::kDxgiFormatNV12);
            // H.264: every output is a slice of the array (copied), whatever
            // the attributes ("[stream SHARED=1] texture: ... array=23").
            EXPECT_EQ(d.array_size, hevc ? 1u : 23u);
            EXPECT_EQ(d3d(t).zero_copy_outputs() > 0, hevc && c.zero_copy);
            EXPECT_EQ(d3d(t).copied_outputs() > 0, !hevc || !c.zero_copy);
            release_all(outs);
            (void)release(MfIface::Transform, t);
        }
    }
}

TEST_P(MfVideoDecoderD3D, BackPressureIsPerCodecNotMinimumCount) {
    // "H264 h264_a hold [min=N] drain ProcessOutput after 12 outputs: blocks",
    // "after one release the blocked ProcessOutput returns -> 00000000 1";
    // "HEVC hevc_a hold [min=N] ProcessOutput after 11 outputs: blocks", the
    // same for N in {unset, 0, 4, 16} set after the first stream (M4). On a
    // fresh H.264 decoder MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT 16 makes the array
    // 34 slices and nothing blocks (mf_m7_hold_probe "trace h264_a mode=2 ...
    // end outputs=24"): H264OutputsAreSlicesOfOneArray / the model tests.
    struct Case {
        const char* stream;
        u32 held;
    };
    for (const Case& c : {Case{"h264_a", 12}, Case{"hevc_a", 11}}) {
        for (int min : {-1, 0, 4, 16}) {
            if (min == 16 && std::string(c.stream) == "h264_a") continue;
            SCOPED_TRACE(std::string(c.stream) + " min=" + std::to_string(min));
            const GuestAddr t = make_video_mft(profile_of(c.stream));
            if (min >= 0) {
                const GuestAddr ao = out_ptr();
                ASSERT_EQ(T(t, kTGetAttributes, {ao}), S_OK_HR);
                mgr.table().find_as<MfAttributeObject>(static_cast<GuestAddr>(rd_ptr(ao)))->attrs.set_u32(
                    marshaler, dx::MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT, static_cast<u32>(min));
                (void)release(MfIface::Attributes, static_cast<GuestAddr>(rd_ptr(ao)));
            }
            ASSERT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, manager}), S_OK_HR);
            ASSERT_EQ(configure(t, profile_of(c.stream).inputs.front(), 176, 144, mft::MFVideoFormat_NV12), S_OK_HR);
            std::vector<GuestAddr> outs;
            feed_until(t, mediatest::cached(c.stream), c.held, outs);
            ASSERT_EQ(outs.size(), c.held);
            EXPECT_EQ(d3d(t).outstanding(), c.held);
            std::atomic<u32> result{0xCCCCCCCCu};
            std::atomic<bool> done{false};
            const u32 sz = is64 ? 32 : 16;
            const GuestAddr db = alloc(sz), st = out_ptr();
            fill(db, sz, 0);
            workers.emplace_back([&, x64 = is64] {
                const u64 args[5] = {t, 0, 1, db, st};
                result = call_own_cell(t, kTProcessOutput, args, 5, x64);
                done = true;
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            EXPECT_FALSE(done.load());
            (void)release(MfIface::Sample, outs.front());  // released on the test thread
            outs.erase(outs.begin());
            ASSERT_TRUE(eventually([&] { return done.load(); }, 5000));
            workers.back().join();
            workers.pop_back();
            EXPECT_EQ(result.load(), S_OK_HR);
            outs.push_back(static_cast<GuestAddr>(rd_ptr(db + (is64 ? 8 : 4))));
            release_all(outs);
            (void)release(MfIface::Transform, t);
        }
    }
}

/// mf_m7_hold_probe "== M7 hold trace" rows of one run, as hold_through_mft words them.
std::vector<std::string> recorded_hold_trace(bool x64, const std::string& tag) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/mf_m7_hold_probe" + (x64 ? "64" : "32") + ".expected",
                     std::ios::binary);
    EXPECT_TRUE(in.good());
    std::vector<std::string> rows;
    std::string line, at;
    const std::string pre = "trace " + tag + " ";
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind(pre, 0) != 0) continue;
        const std::string rest = line.substr(pre.size());
        if (rest.rfind("AU ", 0) == 0) at = rest.substr(0, rest.find(" key=")) + " ";
        else if (rest.rfind("drain ->", 0) == 0) at = "drain ";
        else if (auto b = rest.find("blocks outputs="); b != std::string::npos) rows.push_back(at + rest.substr(b));
        else if (rest.find("stays blocked") != std::string::npos) rows.push_back("stays blocked");
        else if (rest.rfind("end outputs=", 0) == 0) rows.push_back(rest);
    }
    return rows;
}

TEST_P(MfVideoDecoderD3D, HoldTraceReplaysWinoracleGpu) {
    // The probe's traced hold run on a fresh decoder (mode=1) through this
    // MFT: each AU in, ProcessOutput until it needs input, every output kept;
    // a ProcessOutput still running after 300 ms is blocked, gets the oldest
    // output released, and when it is still running 300 ms later the run
    // ends ("stays blocked"). Every row matches: "AU 22 blocks outputs=8
    // held=8" ... "drain blocks outputs=18 held=9", "stays blocked".
    for (const auto& [name, w, h] : {std::tuple{"h264_m7_720", 1280u, 720u}, std::tuple{"h264_a", 176u, 144u}}) {
        SCOPED_TRACE(name);
        const auto& s = mediatest::cached(name);
        const GuestAddr t = d3d_mft(name, mft::MFVideoFormat_NV12, w, h);
        std::deque<GuestAddr> held;
        std::vector<std::string> rows;
        usize outputs = 0;
        bool ended = false;
        std::shared_ptr<std::atomic<bool>> stuck;
        const auto pulls = [&](const std::string& at) {
            for (int k = 0; k < 64; ++k) {
                auto done = std::make_shared<std::atomic<bool>>(false);
                auto result = std::make_shared<std::atomic<u32>>(0);
                const u32 sz = is64 ? 32 : 16;
                const GuestAddr db = alloc(sz), st = out_ptr();
                fill(db, sz, 0);
                workers.emplace_back([this, t, db, st, done, result, x64 = is64] {
                    const u64 args[5] = {t, 0, 1, db, st};
                    *result = call_own_cell(t, kTProcessOutput, args, 5, x64);
                    *done = true;
                });
                if (!eventually([&] { return done->load(); }, 300)) {
                    rows.push_back(at + "blocks outputs=" + std::to_string(outputs) + " held=" + std::to_string(held.size()));
                    if (!held.empty()) {
                        (void)release(MfIface::Sample, held.front());
                        held.pop_front();
                    }
                    if (!eventually([&] { return done->load(); }, 300)) {
                        rows.push_back("stays blocked");
                        stuck = done;
                        return false;
                    }
                }
                workers.back().join();
                workers.pop_back();
                const u32 r = result->load();
                if (r == kMfETransformStreamChange) {
                    EXPECT_EQ(set_output_subtype(t, &mft::MFVideoFormat_NV12), S_OK_HR);
                    continue;
                }
                if (r != S_OK_HR) {
                    EXPECT_EQ(r, kMfETransformNeedMoreInput);
                    return true;
                }
                held.push_back(static_cast<GuestAddr>(rd_ptr(db + (is64 ? 8 : 4))));
                ++outputs;
            }
            return true;
        };
        for (usize i = 0; i < s.aus.size() && !ended; ++i) {
            const GuestAddr smp = au_sample(s, i, 333333);
            EXPECT_EQ(process_input(t, smp), S_OK_HR) << i;  // never MF_E_NOTACCEPTING
            (void)release(MfIface::Sample, smp);
            ended = !pulls("AU " + std::to_string(i) + " ");
        }
        if (!ended) {
            EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageCommandDrain, 0}), S_OK_HR);
            for (int k = 0; k < 40 && !ended; ++k) {
                const usize before = outputs;
                ended = !pulls("drain ");
                if (!ended && outputs == before) break;
            }
            if (!ended) rows.push_back("end outputs=" + std::to_string(outputs));
        }
        EXPECT_EQ(rows, recorded_hold_trace(is64, std::string(name) + " mode=1"));
        if (stuck) {
            // The blocked ProcessOutput stays inside the MFT; a flush lets it go.
            EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageCommandFlush, 0}), S_OK_HR);
            EXPECT_TRUE(eventually([&] { return stuck->load(); }, 5000));
            workers.back().join();
            workers.pop_back();
        }
        std::vector<GuestAddr> rest(held.begin(), held.end());
        release_all(rest);
        (void)release(MfIface::Transform, t);
    }
}

TEST_P(MfVideoDecoderD3D, OutputWaitsRecheckCancellationBeforeRegistration) {
    MftD3DOutput output(mgr);
    const u64 before = output.wait_generation();
    output.cancel_waits();

    // Even a ready slot or slice cannot validate state from before a flush.
    EXPECT_FALSE(output.wait_for_slot(1, before));
    EXPECT_FALSE(output.wait_for_slice({1}, 2, before));
    const u64 after = output.wait_generation();
    EXPECT_TRUE(output.wait_for_slot(1, after));
    EXPECT_TRUE(output.wait_for_slice({1}, 2, after));
}

TEST_P(MfVideoDecoderD3D, FlushWakesABlockedProcessOutput) {
    const GuestAddr t = d3d_mft("h264_a", mft::MFVideoFormat_NV12);
    const auto& s = mediatest::cached("h264_a");
    std::vector<GuestAddr> outs;
    feed_until(t, s, 12, outs);  // H.264's cap
    ASSERT_EQ(outs.size(), 12u);
    std::atomic<u32> result{0xCCCCCCCCu};
    std::atomic<bool> done{false};
    const u32 sz = is64 ? 32 : 16;
    const GuestAddr db = alloc(sz), st = out_ptr();
    fill(db, sz, 0);
    workers.emplace_back([&, x64 = is64] {
        const u64 args[5] = {t, 0, 1, db, st};
        result = call_own_cell(t, kTProcessOutput, args, 5, x64);
        done = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    EXPECT_FALSE(done.load());
    EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageCommandFlush, 0}), S_OK_HR);
    ASSERT_TRUE(eventually([&] { return done.load(); }, 5000));
    workers.back().join();
    EXPECT_EQ(result.load(), kMfETransformNeedMoreInput);  // the flush dropped the pictures
    release_all(outs);
    (void)release(MfIface::Transform, t);
}

TEST_P(MfVideoDecoderD3D, ResetDeviceRowsReplay) {
    // mf_m7_gpu_probe{64,32} (winoracle-gpu), the probe's order: AUs 0..3,
    // ResetDevice(dev2), AUs 4..19, SET_D3D_MANAGER(mgr) again, AUs 20..27,
    // drain; every AU followed by NULL-sample pulls.
    //   "H264 h264_a reset: after stream change at AU 10; SetOutputType -> 00000000"
    //   "H264 h264_a reset: outputs after 20 AUs=0"
    //   "H264 h264_a reset: re-set ProcessOutput after AU 20: blocks"
    //   "HEVC hevc_a reset: before stream change at AU 0; ..."
    //   "HEVC hevc_a reset: after ProcessOutput after AU 5: blocks"
    // and mf_m4_d3d_video_probe "after clear ProcessOutput(NULL sample) ->
    // 80070102" (blocked after SET_D3D_MANAGER(0)). Every block is
    // MF_E_TRANSFORM_NEED_MORE_INPUT here (D7); the M4 "ProcessOutput after
    // ResetDevice -> 00000000" rows (h264_1080, hevc_a) hand out a picture
    // the GPU had already decoded: timing.
    for (const char* name : {"h264_a", "hevc_a", "hevc_main10"}) {
        SCOPED_TRACE(name);
        const bool p010 = std::string(name) == "hevc_main10";
        const MfGuid& sub = p010 ? mft::MFVideoFormat_P010 : mft::MFVideoFormat_NV12;
        u32 tok = 0;
        const GuestAddr mgr1 = make_manager(dev, tok);
        const GuestAddr t = make_video_mft(profile_of(name));
        ASSERT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, mgr1}), S_OK_HR);
        ASSERT_EQ(configure(t, profile_of(name).inputs.front(), 176, 144, mft::MFVideoFormat_NV12), S_OK_HR);
        const auto& s = mediatest::cached(name);
        int outputs = 0, changes = 0;
        std::vector<GuestAddr> held;
        const auto feed = [&](usize from, usize to) {
            for (usize i = from; i < to && i < s.aus.size(); ++i) {
                const GuestAddr smp = au_sample(s, i, 333333);
                EXPECT_EQ(process_input(t, smp), S_OK_HR) << i;
                (void)release(MfIface::Sample, smp);
                for (int k = 0; k < 64; ++k) {
                    auto [h, out] = pull(t);
                    if (h == kMfETransformStreamChange) {
                        ++changes;
                        EXPECT_EQ(set_output_subtype(t, &sub), S_OK_HR);
                        continue;
                    }
                    if (h == S_OK_HR) {
                        ++outputs;
                        held.push_back(out);
                        continue;
                    }
                    EXPECT_EQ(h, kMfETransformNeedMoreInput) << i;
                    break;
                }
            }
        };
        feed(0, 4);
        // Before the reset: when the first pictures come is decode timing
        // (H.264 by the decode model; Windows' HEVC none here, eight in
        // mf_m4_d3d_video_probe's "before reset" run).
        const int before = outputs;
        if (std::string(name) == "h264_a") EXPECT_EQ(before, 0);
        const int changes_before = changes;
        const GuestAddr dev2 = bridge->make_device(1);
        ASSERT_EQ(hr(MfIface::DxgiDeviceManager, mgr1, 7, {dev2, tok}), S_OK_HR);
        feed(4, 20);
        EXPECT_EQ(outputs, before);  // "outputs after 20 AUs=0"
        // H.264 still reports its first picture's stream change ("after stream
        // change at AU 10"); HEVC changed at AU 0, before the reset.
        EXPECT_EQ(changes, p010 || std::string(name) == "hevc_a" ? changes_before : changes_before + 1);
        EXPECT_EQ(changes_before, std::string(name) == "h264_a" ? 0 : 1);
        EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, mgr1}), S_OK_HR);  // "again -> 00000000"
        feed(20, 28);
        EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageCommandDrain, 0}), S_OK_HR);
        for (int k = 0; k < 64; ++k) {
            auto [h, out] = pull(t);
            if (h != S_OK_HR) {
                EXPECT_EQ(h, kMfETransformNeedMoreInput);
                break;
            }
            ++outputs;
            held.push_back(out);
        }
        EXPECT_EQ(outputs, before);
        // Out of D3D mode the decoder stays lost.
        EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, 0}), S_OK_HR);
        const GuestAddr smp = au_sample(s, 0, 0);
        EXPECT_EQ(process_input(t, smp), S_OK_HR);
        (void)release(MfIface::Sample, smp);
        // H.264: "after clear ProcessOutput(NULL sample) -> 80070102"
        // (blocked); HEVC refuses a NULL sample first (its M3 rule).
        EXPECT_EQ(pull(t).first, std::string(name) == "h264_a" ? kMfETransformNeedMoreInput : E_INVALIDARG_HR);
        release_all(held);
        (void)release(MfIface::Transform, t);
        (void)release(MfIface::DxgiDeviceManager, mgr1);
    }
}

TEST_P(MfVideoDecoderD3D, ResetDeviceToTheSameDeviceKeepsDecoding) {
    // TestDevice stays S_OK when ResetDevice names the device already held
    // (mf_m4_d3d_video_probe "ResetDevice(d1) again -> 00000000", the handle
    // unaffected): the decoder keeps its outputs.
    const GuestAddr t = d3d_mft("hevc_a", mft::MFVideoFormat_NV12);
    const auto& s = mediatest::cached("hevc_a");
    std::vector<GuestAddr> outs;
    stream(t, s, 0, 6, mft::MFVideoFormat_NV12, outs, false, [](GuestAddr) { return false; });
    ASSERT_EQ(hr(MfIface::DxgiDeviceManager, manager, 7, {dev, token}), S_OK_HR);
    int n = 0;
    stream(t, s, 6, s.aus.size(), mft::MFVideoFormat_NV12, outs, true, [&](GuestAddr smp) {
        EXPECT_EQ(bridge->texture(facts(smp).texture).device, dev);
        ++n;
        return false;
    });
    EXPECT_GT(n, 0);
    (void)release(MfIface::Transform, t);
}

TEST_P(MfVideoDecoderD3D, ClearingTheManagerReturns) {
    const GuestAddr t = d3d_mft("h264_a", mft::MFVideoFormat_NV12);
    const auto& s = mediatest::cached("h264_a");
    std::vector<GuestAddr> outs;
    stream(t, s, 0, 23, mft::MFVideoFormat_NV12, outs, false);  // outputs from AU 22 (mf_m7_hold_probe)
    ASSERT_FALSE(outs.empty());
    EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, 0}), S_OK_HR);
    // "H264 h264_a after clear GetOutputStreamInfo -> 00000000 flags=...FIXED_SAMPLE_SIZE size=55296".
    const GuestAddr info = alloc(12);
    fill(info, 12, 0);
    EXPECT_EQ(T(t, kTGetOutputStreamInfo, {0, info}), S_OK_HR);
    EXPECT_EQ(rd32(info), 0x7u);
    EXPECT_EQ(rd32(info + 4), 55296u);
    // Known deviation: "after clear ProcessOutput(NULL sample)
    // -> 80070102 ... ProcessOutput still blocked" on Windows; Vitreo returns
    // M3's refusal ("NULL sample, no flag -> 80070057"), the picture kept.
    ASSERT_EQ(T(t, kTProcessMessage, {kMftMessageCommandDrain, 0}), S_OK_HR);
    auto [h, smp] = pull(t);
    EXPECT_EQ(h, E_INVALIDARG_HR);
    for (GuestAddr o : outs) EXPECT_EQ(facts(o).buffers, 1u);  // outstanding samples stay valid
    release_all(outs);
    (void)release(MfIface::Transform, t);
}

TEST_P(MfVideoDecoderD3D, Main10OutputsP010Textures) {
    // "HEVC output MFVideoFormat_P010 not offered before the stream": configured
    // NV12, P010 taken at the stream change.
    const GuestAddr t = d3d_mft("hevc_main10", mft::MFVideoFormat_NV12);
    const auto& s = mediatest::cached("hevc_main10");
    std::vector<GuestAddr> outs;
    usize n = 0;
    // Hold the first four (HEVC's cap is 11 held).
    stream(t, s, 0, s.aus.size(), mft::MFVideoFormat_P010, outs, true, [&](GuestAddr) { return ++n <= 4; });
    ASSERT_EQ(n, s.aus.size());
    const OutFacts f = facts(outs[0]);
    EXPECT_EQ(bridge->texture(f.texture).desc.format, dx::kDxgiFormatP010);
    EXPECT_EQ(f.max, 176u * 2 * 216u);
    EXPECT_EQ(picture_barcode(f.texture), 0);
    EXPECT_EQ(d3d(t).zero_copy_outputs(), n);
    release_all(outs);
    (void)release(MfIface::Transform, t);
}

TEST_P(MfVideoDecoderD3D, StreamChangeKeepsD3DMode) {
    // h264_change: 24 pictures 176x144 (coded 192x144) then 12 at 320x240.
    const GuestAddr t = d3d_mft("h264_change", mft::MFVideoFormat_NV12);
    const auto& s = mediatest::cached("h264_change");
    std::vector<GuestAddr> outs;
    std::vector<u32> widths, heights;
    stream(t, s, 0, s.aus.size(), mft::MFVideoFormat_NV12, outs, true, [&](GuestAddr smp) {
        const MfTextureDesc d = bridge->texture(facts(smp).texture).desc;
        widths.push_back(d.width);
        heights.push_back(d.height);
        return false;
    });
    ASSERT_EQ(widths.size(), 36u);
    EXPECT_EQ(widths[0], 192u);
    EXPECT_EQ(widths[35], 320u);
    EXPECT_EQ(heights[35], 240u);
    EXPECT_EQ(info_flags(t), 0x107u);
    release_all(outs);
    (void)release(MfIface::Transform, t);
}

TEST_P(MfVideoDecoderD3D, ReleaseWithOutstandingSamplesLeavesNoObjects) {
    const usize base = mgr.live_object_count();
    const GuestAddr t = d3d_mft("hevc_a", mft::MFVideoFormat_NV12);
    const auto& s = mediatest::cached("hevc_a");
    std::vector<GuestAddr> outs;
    stream(t, s, 0, 6, mft::MFVideoFormat_NV12, outs);
    ASSERT_FALSE(outs.empty());
    (void)release(MfIface::Transform, t);  // the decoder goes first
    for (GuestAddr o : outs) EXPECT_EQ(facts(o).buffers, 1u);
    release_all(outs);
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == base; }));
    EXPECT_EQ(fake_refs(dev), 2u);  // the creator's and the manager's
}

TEST_P(MfVideoDecoderD3D, OneDeviceHandleAcrossFramesReopenedOnANewDevice) {
    // Learn "Supporting Direct3D 11 Video Decoding": the decoder opens its
    // handle at SET_D3D_MANAGER and locks through it; LockDevice's
    // MF_E_DXGI_NEW_VIDEO_DEVICE (a ResetDevice) means close and reopen.
    auto own = mgr.dxgi().find(manager);
    ASSERT_NE(own, nullptr);
    const GuestAddr t = d3d_mft("h264_a", mft::MFVideoFormat_NV12);
    const u64 base = own->handles_opened();
    EXPECT_EQ(own->handles_open(), 1u);
    const auto& s = mediatest::cached("h264_a");
    std::vector<GuestAddr> outs;
    stream(t, s, 0, 12, mft::MFVideoFormat_NV12, outs, false, [](GuestAddr) { return false; });
    EXPECT_EQ(own->handles_opened(), base);  // no handle per frame
    EXPECT_EQ(own->handles_open(), 1u);
    const GuestAddr dev2 = bridge->make_device(1);
    ASSERT_EQ(hr(MfIface::DxgiDeviceManager, manager, 7, {dev2, token}), S_OK_HR);
    // The decoder is lost on the new device (D7, ResetDeviceRowsReplay):
    // nothing comes out, so it never locks through a reopened handle.
    stream(t, s, 12, s.aus.size(), mft::MFVideoFormat_NV12, outs, true, [](GuestAddr) { return false; });
    EXPECT_EQ(own->handles_open(), 1u);
    (void)release(MfIface::Transform, t);
    EXPECT_EQ(own->handles_open(), 0u);

    // The D3D output itself (the Video Processor's and the reader's) closes
    // and reopens once, then works on the new device.
    auto out = std::make_shared<MftD3DOutput>(mgr);
    u32 ohr = 0;
    const u64 h = own->open_handle_host(ohr);
    ASSERT_EQ(ohr, S_OK_HR);
    mgr.runtime().add_ref(marshaler, manager);  // the reference attach takes over
    out->attach(marshaler, manager, h);
    const GuestAddr dev3 = bridge->make_device(1);
    ASSERT_EQ(hr(MfIface::DxgiDeviceManager, manager, 7, {dev3, token}), S_OK_HR);
    EXPECT_TRUE(out->device_replaced(marshaler));  // TestDevice on the stale handle
    const u64 opened = own->handles_opened();
    MftD3DOutput::Picture p;
    p.desc = MfTextureDesc{176, 144, 1, 1, dx::kDxgiFormatNV12, 0, dx::kBindShaderResource, 0, 0};
    p.render_cpu = [](Marshaler&, GuestAddr, u32) { return S_OK_HR; };
    GuestAddr smp = 0;
    ASSERT_EQ(out->make_sample(marshaler, p, smp), S_OK_HR);
    EXPECT_EQ(bridge->texture(facts(smp).texture).device, dev3);
    EXPECT_EQ(own->handles_opened(), opened + 1);  // reopened once
    EXPECT_EQ(own->handles_open(), 1u);
    EXPECT_TRUE(out->device_replaced(marshaler));   // the reopen is reported once
    EXPECT_FALSE(out->device_replaced(marshaler));
    (void)release(MfIface::Sample, smp);
    out->detach(marshaler);
    EXPECT_EQ(own->handles_open(), 0u);
}

TEST_P(MfVideoDecoderD3D, HevcZeroCopyOutputsReuseTheirSurfacesTexture) {
    // mf_m7_gpu_probe "HEVC ... distinct_textures": every HEVC output is a
    // texture of its own (sub 0) from the decoder's pool, handed out again
    // once returned (6 distinct when each sample is returned at once, 13 when
    // held). Vitreo's pool is the host decoder's surfaces: a returned sample
    // and its texture come back with the next picture on the same surface.
    for (const bool hold : {false, true}) {
        SCOPED_TRACE(hold ? "held" : "returned at once");
        const usize base = mgr.live_object_count();
        const GuestAddr t = d3d_mft("hevc_a", mft::MFVideoFormat_NV12);
        const auto& s = mediatest::cached("hevc_a");
        std::vector<GuestAddr> outs;
        std::set<GuestAddr> textures, samples;
        std::set<void*> surfaces;
        int index = 0;
        const u32 keep_calls = bridge->calls.set_keep_alive;
        stream(t, s, 0, s.aus.size(), mft::MFVideoFormat_NV12, outs, true, [&](GuestAddr smp) {
            SCOPED_TRACE(index);
            const OutFacts f = facts(smp);
            EXPECT_EQ(f.sub, 0u);
            EXPECT_EQ(bridge->texture(f.texture).desc.array_size, 1u);
            // The texture shows this picture, not the one it showed before.
            EXPECT_EQ(picture_barcode(f.texture), index);
            auto o = mgr.samples().find(smp);
            EXPECT_EQ(o->sample_time().value_or(-1), static_cast<i64>(index) * 333333);
            textures.insert(f.texture);
            samples.insert(smp);
            surfaces.insert(bridge->texture(f.texture).surface);
            ++index;
            if (!hold) return false;  // back to the decoder at once
            if (outs.size() >= 4) {   // keep the last four out
                (void)release(MfIface::Sample, outs.front());
                outs.erase(outs.begin());
            }
            return true;
        });
        release_all(outs);
        ASSERT_EQ(static_cast<usize>(index), s.aus.size());
        const MftD3DOutput& out = d3d(t);
        EXPECT_EQ(out.zero_copy_outputs(), static_cast<u64>(index));
        // One texture (and one sample) per distinct host surface.
        EXPECT_EQ(textures.size(), surfaces.size());
        EXPECT_EQ(samples.size(), textures.size());
        EXPECT_LT(textures.size(), static_cast<usize>(index));
        EXPECT_EQ(out.surface_reuses(), static_cast<u64>(index) - textures.size());
        EXPECT_EQ(out.reused_outputs(), 0u);  // reused_outputs counts copy targets
        // Every return dropped its picture, every reuse set the new one.
        EXPECT_EQ(bridge->calls.set_keep_alive - keep_calls, static_cast<u32>(index) + out.surface_reuses());
        // A kept texture holds no picture while its sample waits in the pool.
        EXPECT_EQ(out.pooled(), textures.size());
        for (GuestAddr tex : textures) EXPECT_FALSE(bridge->texture(tex).keep_alive);
        std::printf("[hevc_a %s] outputs=%d distinct_textures=%zu\n", hold ? "held" : "returned", index,
                    textures.size());
        (void)release(MfIface::Transform, t);  // the kept samples go with the decoder
        EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == base; }));
    }
}

TEST_P(MfVideoDecoderD3D, CopiedOutputsReuseReturnedSamples) {
    // A copy target (SHARED) the client released is the next copy's sample,
    // recycled as a sample allocator's is (no attributes, time, duration).
    const usize base = mgr.live_object_count();
    const GuestAddr t = make_video_mft(h264_profile());
    const GuestAddr ao = out_ptr();
    ASSERT_EQ(T(t, kTGetOutputStreamAttributes, {0, ao}), S_OK_HR);
    const GuestAddr attrs = static_cast<GuestAddr>(rd_ptr(ao));
    mgr.table().find_as<MfAttributeObject>(attrs)->attrs.set_u32(marshaler, dx::MF_SA_D3D11_SHARED, 1);
    (void)release(MfIface::Attributes, attrs);
    ASSERT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, manager}), S_OK_HR);
    ASSERT_EQ(configure(t, mft::MFVideoFormat_H264, 176, 144, mft::MFVideoFormat_NV12), S_OK_HR);
    const auto& s = mediatest::cached("h264_a");
    std::vector<GuestAddr> outs;
    std::set<GuestAddr> samples, textures;
    int index = 0;
    stream(t, s, 0, 23, mft::MFVideoFormat_NV12, outs, false, [&](GuestAddr smp) {  // outputs from AU 22
        SCOPED_TRACE(index);
        auto o = mgr.samples().find(smp);
        EXPECT_FALSE(o->attrs.get_u32(dx::MF_SA_D3D11_USAGE).has_value());  // nothing carried over
        EXPECT_EQ(o->sample_time().value_or(-1), static_cast<i64>(index) * 333333);
        EXPECT_EQ(o->attrs.get_u32(mft::MFSampleExtension_CleanPoint).value_or(9), 1u);
        // A client SetAllocator on a provided sample is refused (it has its owner).
        auto [ht, pt] = qi(MfIface::Sample, smp, dx::kIidIMFTrackedSample);
        EXPECT_EQ(ht, S_OK_HR);
        if (pt) {
            EXPECT_EQ(hr(MfIface::TrackedSample, pt, 3, {smp, 0}), kMfENotAccepting);
            (void)release(MfIface::TrackedSample, pt);
        }
        o->attrs.set_u32(marshaler, dx::MF_SA_D3D11_USAGE, 7);
        samples.insert(smp);
        textures.insert(facts(smp).texture);
        ++index;
        return false;  // released at once: back to the decoder
    });
    EXPECT_GT(index, 4);
    EXPECT_EQ(d3d(t).copied_outputs(), static_cast<u64>(index));
    EXPECT_EQ(d3d(t).reused_outputs(), static_cast<u64>(index - 1));
    EXPECT_EQ(samples.size(), 1u);
    EXPECT_EQ(textures.size(), 1u);
    EXPECT_EQ(d3d(t).pooled(), 1u);
    // A new device (ResetDevice(dev2)): nothing more comes out (D7,
    // ResetDeviceRowsReplay); the kept target goes with the decoder.
    const GuestAddr dev2 = bridge->make_device(1);
    ASSERT_EQ(hr(MfIface::DxgiDeviceManager, manager, 7, {dev2, token}), S_OK_HR);
    std::vector<GuestAddr> held;
    stream(t, s, 23, s.aus.size(), mft::MFVideoFormat_NV12, held, true);
    EXPECT_TRUE(held.empty());
    release_all(held);
    (void)release(MfIface::Transform, t);  // the kept samples go with the decoder
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == base; }));
}

}  // namespace
