// SPDX-License-Identifier: LGPL-2.1-only
//
// D3D-mode decode end to end on the real D3D11 front-end and Metal backend
// (x64): the output textures ARE the decoder's IOSurfaces, their pixels equal the system-memory outputs inside the display
// aperture (7.1 item 2), IMFDXGIBuffer reads what Map reads, copies for
// descriptions the zero-copy form cannot carry, and lifetimes.
//
// Learn-only until mf_m4_d3d_video_probe: D3D mode's rules are the plan's
// provisional ones (see mft_d3d_output.hpp).
#include "mf_d3d11_metal_fixture.hpp"

#include "media/apple/vt_video_decoder.hpp"

#include <set>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
namespace dx = vitreo::winapi::mfdxgi;

namespace {

class MfD3DMetal : public MfD3D11MetalFixture {};

INSTANTIATE_TEST_SUITE_P(X64, MfD3DMetal, ::testing::Values(true), bits_name);

TEST_P(MfD3DMetal, HevcTextureIsTheDecodersSurface) {
    for (const char* stream : {"hevc_a", "hevc_main10"}) {
        SCOPED_TRACE(stream);
        const GuestAddr t = decoder(stream, true);
        const u64 cpu_before = MfVideoDecoderMft::cpu_plane_copies();
        const u64 locks_before = vitreo::media::apple::vt_cpu_locks();
        usize n = 0;
        decode(t, stream, true, [&](GuestAddr smp) {
            const GuestAddr tex = texture_of(smp);
            ASSERT_NE(tex, 0u);
            // The texture's planes alias an IOSurface: the decoder's (no
            // other surface exists on this path, and nothing was copied).
            EXPECT_NE(bridge->texture_surface_id(tex), 0u);
            ++n;
        });
        EXPECT_EQ(n, mediatest::cached(stream).aus.size());
        auto obj = mgr.table().find_as<MfVideoDecoderMft>(t);
        EXPECT_EQ(obj->d3d_output().zero_copy_outputs(), n);
        EXPECT_EQ(obj->d3d_output().copied_outputs(), 0u);
        EXPECT_EQ(MfVideoDecoderMft::cpu_plane_copies(), cpu_before);
        EXPECT_EQ(vitreo::media::apple::vt_cpu_locks(), locks_before);  // no VideoToolbox frame was read on the CPU
        (void)release(MfIface::Transform, t);
    }
}

TEST_P(MfD3DMetal, HevcOutputsReuseOneTexturePerSurface) {
    // mf_m7_gpu_probe "HEVC ... distinct_textures": Windows hands its pool
    // textures out again (6 distinct when each sample is returned at once).
    // On the real backend a returned texture keeps its IOSurface (not the
    // picture), VideoToolbox recycles the surface, and the next picture on it
    // gets the same sample and texture: one texture per distinct surface.
    const GuestAddr t = decoder("hevc_a", true);
    std::set<GuestAddr> textures;
    std::set<u64> surfaces;
    usize n = 0;
    decode(t, "hevc_a", true, [&](GuestAddr smp) {
        const GuestAddr tex = texture_of(smp);
        ASSERT_NE(tex, 0u);
        const u64 id = bridge->texture_surface_id(tex);
        EXPECT_NE(id, 0u);
        textures.insert(tex);
        surfaces.insert(id);
        ++n;
    });
    EXPECT_EQ(n, mediatest::cached("hevc_a").aus.size());
    EXPECT_EQ(textures.size(), surfaces.size());
    EXPECT_LT(textures.size(), n);
    auto obj = mgr.table().find_as<MfVideoDecoderMft>(t);
    EXPECT_EQ(obj->d3d_output().surface_reuses(), n - textures.size());
    std::printf("[hevc_a metal] outputs=%zu distinct_textures=%zu\n", n, textures.size());
    (void)release(MfIface::Transform, t);
}

TEST_P(MfD3DMetal, H264OutputsAreGpuCopiesIntoArraySlices) {
    // "H264 h264_a drain texture: 192x144 fmt=DXGI_FORMAT_NV12 array=23 ...",
    // "H264 h264_1080 drain texture: 1920x1088 ... array=11": one array, a GPU
    // copy of each picture into a slice; no VideoToolbox frame read on the CPU.
    for (const auto& [stream, slices] : {std::pair{"h264_a", 23u}, std::pair{"h264_1080", 11u}}) {
        SCOPED_TRACE(stream);
        const GuestAddr t = decoder(stream, true);
        const u64 cpu_before = MfVideoDecoderMft::cpu_plane_copies();
        const u64 locks_before = vitreo::media::apple::vt_cpu_locks();
        const u64 creates_before = d3d11.media_source_creates(), reuses_before = d3d11.media_source_reuses();
        usize n = 0;
        std::set<GuestAddr> textures;
        decode(t, stream, true, [&](GuestAddr smp) {
            const GuestAddr tex = texture_of(smp);
            ASSERT_NE(tex, 0u);
            MfTextureDesc d{};
            ASSERT_TRUE(bridge->texture_desc(tex, d));
            EXPECT_EQ(d.array_size, slices);
            EXPECT_EQ(d.bind_flags, 0x200u);
            EXPECT_EQ(bridge->texture_surface_id(tex), 0u);  // its own storage
            EXPECT_LT(sub_of(smp), slices);
            textures.insert(tex);
            ++n;
        });
        EXPECT_EQ(n, mediatest::cached(stream).aus.size());
        EXPECT_EQ(textures.size(), 1u);
        auto obj = mgr.table().find_as<MfVideoDecoderMft>(t);
        EXPECT_EQ(obj->d3d_output().slice_outputs(), n);
        EXPECT_EQ(obj->d3d_output().zero_copy_outputs(), 0u);
        // The copy's source over each VideoToolbox surface is kept with the
        // array and reused when VideoToolbox recycles the surface (A8): one
        // per surface of its pool, not one per picture.
        const u64 creates = d3d11.media_source_creates() - creates_before;
        const u64 reuses = d3d11.media_source_reuses() - reuses_before;
        EXPECT_EQ(creates + reuses, n);
        std::printf("[ info ] %s: %llu sources created, %llu reused\n", stream,
                    static_cast<unsigned long long>(creates), static_cast<unsigned long long>(reuses));
        EXPECT_EQ(MfVideoDecoderMft::cpu_plane_copies(), cpu_before);
        EXPECT_EQ(vitreo::media::apple::vt_cpu_locks(), locks_before);
        (void)release(MfIface::Transform, t);
    }
}

TEST_P(MfD3DMetal, D3DPixelsEqualSystemMemoryInsideTheAperture) {
    for (const char* stream : {"h264_a", "hevc_a", "hevc_main10"}) {
        SCOPED_TRACE(stream);
        std::vector<std::vector<u8>> sys, gpu;
        const GuestAddr ts = decoder(stream, false);
        decode(ts, stream, false, [&](GuestAddr smp) { sys.push_back(system_bytes(smp)); });
        (void)release(MfIface::Transform, ts);
        const GuestAddr td = decoder(stream, true);
        u32 width = 0, height = 0;
        decode(td, stream, true, [&](GuestAddr smp) {
            const GuestAddr tex = texture_of(smp);
            MfTextureDesc d{};
            ASSERT_TRUE(bridge->texture_desc(tex, d));
            width = d.width;
            height = d.height;
            gpu.push_back(read_via_map(tex, sub_of(smp)));
        });
        (void)release(MfIface::Transform, td);
        ASSERT_EQ(sys.size(), gpu.size());
        ASSERT_FALSE(sys.empty());
        const u32 bps = std::string(stream) == "hevc_main10" ? 2 : 1;
        const u32 pitch = width * bps;
        // Display aperture 176x144 (the system output's coded rows outside it
        // hold replicated edges, the D3D texture the decoder's own padding:
        // known deviation).
        for (usize f = 0; f < sys.size(); ++f) {
            SCOPED_TRACE(f);
            ASSERT_GE(sys[f].size(), usize{pitch} * (height + height / 2));
            usize diffs = 0;
            for (u32 y = 0; y < 144; ++y)
                diffs += std::memcmp(sys[f].data() + usize{y} * pitch, gpu[f].data() + usize{y} * pitch, 176 * bps) != 0;
            for (u32 y = 0; y < 72; ++y) {
                const usize off = usize{pitch} * height + usize{y} * pitch;
                diffs += std::memcmp(sys[f].data() + off, gpu[f].data() + off, 176 * bps) != 0;
            }
            EXPECT_EQ(diffs, 0u);
        }
    }
}

TEST_P(MfD3DMetal, DxgiBufferLockEqualsMap) {
    const GuestAddr t = decoder("h264_a", true);
    int checked = 0;
    decode(t, "h264_a", true, [&](GuestAddr smp) {
        if (checked++ > 3) return;
        const GuestAddr tex = texture_of(smp);
        const auto map = read_via_map(tex, sub_of(smp));
        auto s = mgr.samples().find(smp);
        auto [h2, b2] = qi(MfIface::MediaBuffer, s->buffers()[0], dx::kIidIMF2DBuffer);
        ASSERT_EQ(h2, S_OK_HR);
        const GuestAddr ps = out_ptr(), pp = alloc(4);
        ASSERT_EQ(hr(MfIface::Buffer2D2, b2, 3, {ps, pp}), S_OK_HR);
        EXPECT_EQ(rd32(pp), 192u);
        EXPECT_EQ(read_bytes(static_cast<GuestAddr>(rd_ptr(ps)), map.size()), map);
        EXPECT_EQ(mediatest::read_barcode(map.data(), 192, 192, false), checked - 1);
        (void)hr(MfIface::Buffer2D2, b2, 4, {});
        (void)release(MfIface::Buffer2D2, b2);
    });
    (void)release(MfIface::Transform, t);
}

TEST_P(MfD3DMetal, SharedAndStagingOutputsAreCopiesWithEqualPixels) {
    std::vector<std::vector<u8>> zero;
    {
        const GuestAddr t = decoder("h264_a", true);
        decode(t, "h264_a", true, [&](GuestAddr smp) { zero.push_back(read_via_map(texture_of(smp), sub_of(smp))); });
        (void)release(MfIface::Transform, t);
    }
    struct Case {
        const char* name;
        std::vector<std::pair<MfGuid, u32>> attrs;
        u32 misc, usage, bind;
    };
    // The stream's BINDFLAGS are OR'd with BIND_DECODER (mf_m4_d3d_video_probe
    // "H264 h264_a [stream BINDFLAGS=SHADER_RESOURCE] texture: ... bind=0x208").
    const Case cases[] = {
        {"SHARED", {{dx::MF_SA_D3D11_SHARED, 1}, {dx::MF_SA_D3D11_BINDFLAGS, 0x8}}, 0x100, 0, 0x208},
        {"SHARED_WITHOUT_MUTEX", {{dx::MF_SA_D3D11_SHARED_WITHOUT_MUTEX, 1}, {dx::MF_SA_D3D11_BINDFLAGS, 0x8}}, 0x2, 0, 0x208},
    };
    for (const Case& c : cases) {
        SCOPED_TRACE(c.name);
        const GuestAddr t = decoder("h264_a", true, c.attrs);
        std::vector<std::vector<u8>> copies;
        decode(t, "h264_a", true, [&](GuestAddr smp) {
            const GuestAddr tex = texture_of(smp);
            MfTextureDesc d{};
            ASSERT_TRUE(bridge->texture_desc(tex, d));
            EXPECT_EQ(d.misc_flags, c.misc);
            EXPECT_EQ(d.bind_flags, c.bind);
            EXPECT_EQ(bridge->texture_surface_id(tex), 0u);  // its own storage
            copies.push_back(read_via_map(tex, sub_of(smp)));
        });
        auto obj = mgr.table().find_as<MfVideoDecoderMft>(t);
        EXPECT_EQ(obj->d3d_output().copied_outputs(), copies.size());
        EXPECT_EQ(obj->d3d_output().zero_copy_outputs(), 0u);
        ASSERT_EQ(copies.size(), zero.size());
        for (usize f = 0; f < copies.size(); ++f) EXPECT_EQ(copies[f], zero[f]) << f;  // the coded size, all of it
        (void)release(MfIface::Transform, t);
    }
    // STAGING: "H264 h264_a [stream USAGE=STAGING] texture: usage=D3D11_USAGE_DEFAULT
    // bind=0x200": the usage is not taken, the output is the decoder's texture.
    const GuestAddr t = decoder("h264_a", true, {{dx::MF_SA_D3D11_USAGE, 3}, {dx::MF_SA_D3D11_BINDFLAGS, 0}});
    usize f = 0;
    decode(t, "h264_a", true, [&](GuestAddr smp) {
        const GuestAddr tex = texture_of(smp);
        MfTextureDesc d{};
        ASSERT_TRUE(bridge->texture_desc(tex, d));
        EXPECT_EQ(d.usage, 0u);
        EXPECT_EQ(d.cpu_access_flags, 0u);
        EXPECT_EQ(d.bind_flags, 0x200u);
        EXPECT_EQ(read_via_map(tex, sub_of(smp)), zero[f]) << f;
        ++f;
    });
    EXPECT_EQ(f, zero.size());
    (void)release(MfIface::Transform, t);
}

TEST_P(MfD3DMetal, ShaderResourceViewsOverBothPlanes) {
    // HEVC: a zero-copy texture (DECODER | SHADER_RESOURCE), TEXTURE2D views;
    // H.264: the output slice of the array, TEXTURE2DARRAY views of one slice.
    for (const char* stream : {"hevc_a", "h264_a"}) {
        SCOPED_TRACE(stream);
        const bool h264 = std::string(stream) == "h264_a";
        const GuestAddr t = decoder(stream, true, {{dx::MF_SA_D3D11_BINDFLAGS, 0x208}});
        bool done = false;
        decode(t, stream, true, [&](GuestAddr smp) {
            if (done) return;
            done = true;
            const GuestAddr tex = texture_of(smp);
            EXPECT_EQ(bridge->texture_surface_id(tex) != 0u, !h264);
            for (u32 format : {61u /*R8_UNORM*/, 49u /*R8G8_UNORM*/}) {
                // D3D11_SHADER_RESOURCE_VIEW_DESC: TEXTURE2D {0, 1} or
                // TEXTURE2DARRAY {0, 1, FirstArraySlice, 1}.
                const std::array<u32, 6> desc = h264 ? std::array<u32, 6>{format, 5, 0, 1, sub_of(smp), 1}
                                                     : std::array<u32, 6>{format, 4, 0, 1, 0, 0};
                const GuestAddr dp = alloc(24);
                ASSERT_TRUE(memory.write_bytes(dp, reinterpret_cast<const Byte*>(desc.data()), 24).is_ok());
                const GuestAddr vo = out_ptr();
                EXPECT_EQ(d3d(device, 7, {tex, dp, vo}), 0u) << format;
                const GuestAddr view = static_cast<GuestAddr>(rd_ptr(vo));
                if (view) (void)d3d(view, 2, {});
            }
        });
        EXPECT_TRUE(done);
        (void)release(MfIface::Transform, t);
    }
}

TEST_P(MfD3DMetal, SamplesOutliveTheirDecoderAndManager) {
    const usize base = mgr.live_object_count();
    // The device's count before: its creator's, the immediate context's and the manager's.
    const u32 device_refs = d3d_refs(device);
    const GuestAddr t = decoder("hevc_a", true);
    std::vector<GuestAddr> held;
    std::vector<int> barcodes;
    decode(t, "hevc_a", true, [&](GuestAddr smp) {
        if (held.size() < 4) {
            (void)add_ref(MfIface::Sample, smp);
            held.push_back(smp);
        }
    });
    ASSERT_EQ(held.size(), 4u);
    // The decoder, then the manager, then the samples.
    (void)release(MfIface::Transform, t);
    (void)release(MfIface::DxgiDeviceManager, manager);
    manager = 0;
    for (usize i = 0; i < held.size(); ++i) {
        const auto bytes = read_via_map(texture_of(held[i]));
        EXPECT_EQ(mediatest::read_barcode(bytes.data(), 176, 176, false), static_cast<int>(i));
    }
    for (GuestAddr s : held) (void)release(MfIface::Sample, s);
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() <= base - 1; }));  // the manager went too
    EXPECT_EQ(vitreo::media::apple::vt_late_callbacks(), 0u);
    EXPECT_EQ(d3d_refs(device), device_refs - 1);  // the manager's went with it; nothing else is left
}

}  // namespace

namespace {

TEST_P(MfD3DMetal, SharedCopyAtTheCodedSize1080p) {
    // 1920x1080 codes 1920x1088: the shared copy target is the coded size.
    const GuestAddr t = decoder("h264_1080", true, {{dx::MF_SA_D3D11_SHARED, 1}, {dx::MF_SA_D3D11_BINDFLAGS, 0x8}});
    usize n = 0;
    decode(t, "h264_1080", true, [&](GuestAddr smp) {
        const GuestAddr tex = texture_of(smp);
        MfTextureDesc d{};
        ASSERT_TRUE(bridge->texture_desc(tex, d));
        EXPECT_EQ(d.height, 1088u);
        EXPECT_EQ(d.misc_flags, 0x100u);
        ++n;
    });
    EXPECT_EQ(n, mediatest::cached("h264_1080").aus.size());
    EXPECT_EQ(mgr.table().find_as<MfVideoDecoderMft>(t)->d3d_output().copied_outputs(), n);
    (void)release(MfIface::Transform, t);
}

}  // namespace

namespace {

TEST_P(MfD3DMetal, LockAfterGpuClearReadsTheClear) {
    // Review focus 4: IMFDXGIBuffer::Lock2D on a texture the GPU is still
    // writing reads after that write (D3D11 immediate-context order). An
    // output slice is overwritten by CopySubresourceRegion from a later
    // output's slice, queued on the immediate context, and locked at once.
    const GuestAddr t = decoder("h264_a", true);
    std::vector<GuestAddr> held;
    decode(t, "h264_a", true, [&](GuestAddr smp) {
        if (held.size() < 6) {
            (void)add_ref(MfIface::Sample, smp);
            held.push_back(smp);
        }
    });
    ASSERT_EQ(held.size(), 6u);
    const GuestAddr tex = texture_of(held[0]);
    ASSERT_EQ(texture_of(held[5]), tex);  // one array
    const u32 dst = sub_of(held[0]), src = sub_of(held[5]);
    ASSERT_NE(dst, src);
    // Every held slice still holds its own picture: the decoder's surface stayed
    // out of its pool until the GPU copy from it had executed, and no held
    // slice was written again.
    for (usize i = 0; i < held.size(); ++i) {
        const auto bytes = read_via_map(tex, sub_of(held[i]));
        EXPECT_EQ(mediatest::read_barcode(bytes.data(), 192, 192, false), static_cast<int>(i)) << i;
    }
    (void)d3d(context, 46, {tex, dst, 0, 0, 0, tex, src, 0});  // slice dst <- frame 5, not waited for
    auto s = mgr.samples().find(held[0]);
    auto [h2, b2] = qi(MfIface::MediaBuffer, s->buffers()[0], dx::kIidIMF2DBuffer);
    ASSERT_EQ(h2, S_OK_HR);
    const GuestAddr ps = out_ptr(), pp = alloc(4);
    ASSERT_EQ(hr(MfIface::Buffer2D2, b2, 3, {ps, pp}), S_OK_HR);  // Lock2D
    EXPECT_EQ(rd32(pp), 192u);
    const auto bytes = read_bytes(static_cast<GuestAddr>(rd_ptr(ps)), usize{192} * 216);
    EXPECT_EQ(mediatest::read_barcode(bytes.data(), 192, 192, false), 5);
    (void)hr(MfIface::Buffer2D2, b2, 4, {});  // Unlock2D
    (void)release(MfIface::Buffer2D2, b2);
    EXPECT_EQ(read_via_map(tex, dst), read_via_map(tex, src));
    for (GuestAddr h : held) (void)release(MfIface::Sample, h);
    (void)release(MfIface::Transform, t);
}

}  // namespace

// ---- the Source Reader in D3D11 mode --------------------------------------------------------
#include "../host_mf_file_io.hpp"
#include "media/mf_test_containers.hpp"
#include "winapi/media/mfplat/mf_transform_catalogue.hpp"
#include "winapi/media/mfreadwrite/mf_reader_source.hpp"
#include "winapi/media/mfreadwrite/mf_source_reader.hpp"
#include "winapi/media/mfsrc/mf_media_source.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"
#include "winapi/media/mft/mft_builtin_converters.hpp"
#include "winapi/media/mft/mft_builtin_decoders.hpp"

#include <filesystem>

namespace {

// Learn-only until mf_m4_d3d_video_probe; recorded "== Reader D3D"
// (mf_m5_source_probe) for what winoracle's adapter decides: NV12 reads are
// D3D11 NV12 textures of the coded size, the first with CURRENTMEDIATYPECHANGED.
TEST_P(MfD3DMetal, ReaderDeliversD3D11Nv12Samples) {
    ASSERT_EQ(seed_inbox_transforms(*mgr.services().registry), 0u);
    register_builtin_decoders(mgr);
    register_builtin_converters(mgr);
    char tmpl[] = "/tmp/vitreo_mfrd_XXXXXX";
    ASSERT_NE(::mkdtemp(tmpl), nullptr);
    const std::string root = tmpl;
    mgr.services().files = std::make_shared<HostMfFileIo>(root);
    const auto& file = mediatest::container("av.mp4");
    {
        FILE* fp = std::fopen((root + "/av.mp4").c_str(), "wb");
        ASSERT_NE(fp, nullptr);
        std::fwrite(file.bytes.data(), 1, file.bytes.size(), fp);
        std::fclose(fp);
    }
    const GuestAddr po = out_ptr();
    ASSERT_EQ(mgr.byte_streams().create_file(marshaler, 1, 0, 0, put_wstr(u"C:\\av.mp4"), po), S_OK_HR);
    const GuestAddr bs = static_cast<GuestAddr>(rd_ptr(po));
    std::shared_ptr<MfMediaSourceObject> src;
    GuestAddr cell = 0;
    ASSERT_EQ(MfMediaSourceObject::open(mgr, marshaler, bs, vitreo::media::ContainerKind::Unknown, src, cell), S_OK_HR);
    (void)mgr.table().release(marshaler, bs);
    auto host = HostReaderSource::make(mgr, marshaler, src, cell);
    (void)mgr.table().release(marshaler, cell);
    // MF_SOURCE_READER_D3D_MANAGER = the fixture's manager over the Metal device.
    const GuestAddr ao = out_ptr();
    ASSERT_EQ(mgr.create_object(marshaler, MfIface::Attributes, ao), S_OK_HR);
    const GuestAddr attrs = static_cast<GuestAddr>(rd_ptr(ao));
    MfAttributeStore::Item it;
    it.key = mfsrc::MF_SOURCE_READER_D3D_MANAGER;
    it.vt = kVtUnknown;
    it.punk = manager;
    mgr.table().find_as<MfAttributeObject>(attrs)->attrs.set(marshaler, it);
    GuestAddr r = 0;
    ASSERT_EQ(MfSourceReaderObject::create(mgr, marshaler, host, attrs, true, r), S_OK_HR);
    (void)mgr.table().release(marshaler, attrs);
    const u32 kFirstVideo = 0xFFFFFFFCu, kFirstAudio = 0xFFFFFFFDu;
    (void)hr(MfIface::SourceReaderEx, r, 4, {kFirstAudio, 0});  // SetStreamSelection
    const GuestAddr to = out_ptr();
    ASSERT_EQ(mgr.create_object(marshaler, MfIface::MediaType, to), S_OK_HR);
    const GuestAddr want = static_cast<GuestAddr>(rd_ptr(to));
    auto wt = mgr.table().find_as<MfMediaTypeObject>(want);
    wt->attrs.set_guid(marshaler, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
    wt->attrs.set_guid(marshaler, mfguid::MF_MT_SUBTYPE, mfguid::MFVideoFormat_NV12);
    ASSERT_EQ(hr(MfIface::SourceReaderEx, r, 7, {kFirstVideo, 0, want}), S_OK_HR);  // SetCurrentMediaType
    (void)mgr.table().release(marshaler, want);
    const u64 cpu_before = MfVideoDecoderMft::cpu_plane_copies();
    int frames = 0;
    for (int i = 0; i < 64; ++i) {
        const GuestAddr pidx = alloc(4), pfl = alloc(4), pts = alloc(8), ps = out_ptr();
        ASSERT_EQ(hr(MfIface::SourceReaderEx, r, 9, {kFirstVideo, 0, pidx, pfl, pts, ps}), S_OK_HR);
        const u32 flags = rd32(pfl);
        const GuestAddr smp = static_cast<GuestAddr>(rd_ptr(ps));
        if (flags & 0x2) {  // MF_SOURCE_READERF_ENDOFSTREAM
            if (smp) (void)release(MfIface::Sample, smp);
            break;
        }
        if (!smp) continue;
        if (frames == 0) EXPECT_EQ(flags & 0x20u, 0x20u);  // CURRENTMEDIATYPECHANGED ("first sample: ... flags=")
        const GuestAddr tex = texture_of(smp);
        ASSERT_NE(tex, 0u) << frames;
        MfTextureDesc d{};
        ASSERT_TRUE(bridge->texture_desc(tex, d));
        // "dxgi format=103 192x144 array=1 usage=0" on winoracle (an adapter
        // without a decoder); on winoracle-gpu the reader's H.264 decoder
        // hands out slices of its array, 24 with the reader's
        // MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT 6 and bound DECODER | VIDEO_ENCODER
        // ("D3D_MANAGER MFVideoFormat_NV12 first sample: format=103 192x144
        // array=24 usage=0 bind=0x600", mf_m7_reader_decoder_probe).
        EXPECT_EQ(d.format, 103u);
        EXPECT_EQ(d.width, 192u);
        EXPECT_EQ(d.height, 144u);
        EXPECT_EQ(d.array_size, 24u);
        EXPECT_EQ(d.bind_flags, 0x600u);
        EXPECT_EQ(d.usage, 0u);
        EXPECT_EQ(d.misc_flags, 0u);
        EXPECT_EQ(bridge->texture_surface_id(tex), 0u);  // a GPU copy into the slice
        const auto bytes = read_via_map(tex, sub_of(smp));
        EXPECT_EQ(mediatest::read_barcode(bytes.data(), d.width, d.width, false), frames);
        (void)release(MfIface::Sample, smp);
        ++frames;
    }
    EXPECT_GT(frames, 0);
    EXPECT_EQ(MfVideoDecoderMft::cpu_plane_copies(), cpu_before);  // no picture was read on the CPU
    (void)release(MfIface::SourceReaderEx, r);
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

}  // namespace
