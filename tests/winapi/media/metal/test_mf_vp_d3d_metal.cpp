// SPDX-License-Identifier: LGPL-2.1-only
//
// The Video Processor MFT's D3D11 mode on the real D3D11 front-end and the
// Metal conversion pass (x64): decoded h264_a pictures (D3D11 NV12 textures
// from the M4 decoder) converted on the GPU equal the system-memory
// converter's output of the same bytes within +-2 where no scaling is
// involved; scaled pictures differ only by the filter (bilinear against
// Lanczos-3, a known deviation); held samples block the next output
// until one comes back.
//
// Learn-only until mf_m4_d3d_video_probe: every test here.
#include "mf_d3d11_metal_fixture.hpp"

#include "winapi/media/mft/mft_video_processor.hpp"

#include <cmath>
#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
namespace dx = vitreo::winapi::mfdxgi;

namespace {

class MfVpD3DMetal : public MfD3D11MetalFixture {
protected:
    struct Frame {
        GuestAddr sample{0};  // one reference
        GuestAddr texture{0};
        u32 sub{0};  // the array slice (H.264 outputs are slices of one array)
        u32 width{0}, height{0};
    };
    /// The first @p n decoded h264_a pictures, as D3D11 NV12 textures.
    std::vector<Frame> decoded(usize n) {
        std::vector<Frame> out;
        const GuestAddr t = decoder("h264_a", true);
        decode(t, "h264_a", true, [&](GuestAddr smp) {
            if (out.size() >= n) return;
            Frame f;
            f.sample = smp;
            (void)add_ref(MfIface::Sample, smp);
            f.texture = texture_of(smp);
            f.sub = sub_of(smp);
            MfTextureDesc d{};
            EXPECT_TRUE(bridge->texture_desc(f.texture, d));
            f.width = d.width;
            f.height = d.height;
            out.push_back(f);
        });
        (void)release(MfIface::Transform, t);
        return out;
    }
    GuestAddr video_type(const MfGuid& sub, u32 w, u32 h, u32 rotation = 0) {
        mfconv::Items t;
        mfconv::put_guid(t, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
        mfconv::put_guid(t, mfguid::MF_MT_SUBTYPE, sub);
        mfconv::put_pair(t, mfguid::MF_MT_FRAME_SIZE, w, h);
        mfconv::put_pair(t, mfguid::MF_MT_FRAME_RATE, 30, 1);
        mfconv::put_pair(t, mfguid::MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        mfconv::put_u32(t, mfguid::MF_MT_INTERLACE_MODE, 2);
        // Top-down at the minimum pitch: the textures' contiguous layout.
        mfconv::put_u32(t, mfguid::MF_MT_DEFAULT_STRIDE, static_cast<u32>(vitreo::media::pixel_min_pitch(*mft_pixel_format_of(sub), w)));
        if (rotation) mfconv::put_u32(t, mft::MF_MT_VIDEO_ROTATION, rotation);
        return new_type(t);
    }
    GuestAddr vp(bool d3d_mode, u32 iw, u32 ih, const MfGuid& out, u32 ow, u32 oh, u32 rotation = 0) {
        const GuestAddr o = out_ptr();
        EXPECT_EQ(MfVideoProcessorMft::create(mgr, marshaler, mft::IID_IMFTransform, o), S_OK_HR);
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(o));
        if (d3d_mode) EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, manager}), S_OK_HR);
        EXPECT_EQ(T(t, kTSetInputType, {0, video_type(in_sub, iw, ih, rotation), 0}), S_OK_HR);
        EXPECT_EQ(T(t, kTSetOutputType, {0, video_type(out, ow, oh), 0}), S_OK_HR);
        return t;
    }
    /// Subresource @p sub of @p tex in its contiguous layout (@p pitch bytes a row, @p rows rows).
    std::vector<u8> read_texture(GuestAddr tex, u32 pitch, u32 rows, u32 sub = 0) {
        const GuestAddr g = alloc(usize{pitch} * rows);
        EXPECT_EQ(bridge->read_subresource(tex, sub, g, pitch), 0u);
        return read_bytes(g, usize{pitch} * rows);
    }
    /// The contiguous layout of a w x h picture of @p sub: row bytes and rows.
    static std::pair<u32, u32> shape(const MfGuid& sub, u32 w, u32 h) {
        const auto f = mft_pixel_format_of(sub);
        const u32 pitch = static_cast<u32>(vitreo::media::pixel_min_pitch(*f, w));
        u32 rows = 0;
        for (u32 p = 0; p < vitreo::media::pixel_format_info(*f).planes; ++p) rows += vitreo::media::pixel_plane_rows(*f, p, h);
        return {pitch, rows};
    }
    /// The system-memory VP output of NV12 @p bytes.
    std::vector<u8> system_vp(const std::vector<u8>& bytes, u32 iw, u32 ih, u32 ow, u32 oh, u32 rotation = 0,
                              const MfGuid& out_sub = mft::MFVideoFormat_RGB32) {
        const GuestAddr t = vp(false, iw, ih, out_sub, ow, oh, rotation);
        const GuestAddr in = new_sample();
        add_buffer(in, mem_buffer(bytes.data(), bytes.size()));
        set_time(in, 0);
        set_duration(in, 333333);
        EXPECT_EQ(process_input(t, in), S_OK_HR);
        (void)release(MfIface::Sample, in);
        const GuestAddr o = new_sample();
        add_buffer(o, mem_buffer(nullptr, 0, ow * oh * 8));
        EXPECT_EQ(pull(t, o).first, S_OK_HR);
        auto out = system_bytes(o);
        (void)release(MfIface::Sample, o);
        (void)release(MfIface::Transform, t);
        return out;
    }
    /// The D3D11-mode output texture's bytes for input sample @p smp.
    std::vector<u8> gpu_vp(GuestAddr smp, u32 iw, u32 ih, u32 ow, u32 oh, u32 rotation = 0,
                           const MfGuid& out_sub = mft::MFVideoFormat_RGB32, u32 dxgi = 88) {
        const GuestAddr t = vp(true, iw, ih, out_sub, ow, oh, rotation);
        EXPECT_EQ(process_input(t, smp), S_OK_HR);
        auto [h, out] = pull(t, 0);
        EXPECT_EQ(h, S_OK_HR);
        std::vector<u8> bytes;
        if (out) {
            const GuestAddr tex = texture_of(out);
            MfTextureDesc d{};
            EXPECT_TRUE(bridge->texture_desc(tex, d));
            EXPECT_EQ(d.format, dxgi);
            EXPECT_EQ(bridge->texture_surface_id(tex), 0u);
            const auto [pitch, rows] = shape(out_sub, ow, oh);
            bytes = read_texture(tex, pitch, rows);
            (void)release(MfIface::Sample, out);
        }
        auto obj = mgr.table().find_as<MfVideoProcessorMft>(t);
        EXPECT_EQ(obj->d3d_output().gpu_outputs(), 1u);  // converted by the Metal pass, not the CPU
        EXPECT_EQ(obj->d3d_output().cpu_outputs(), 0u);
        (void)release(MfIface::Transform, t);
        return bytes;
    }
    /// The input subtype vp() configures.
    MfGuid in_sub = mft::MFVideoFormat_NV12;
    static int worst(const std::vector<u8>& a, const std::vector<u8>& b) {
        int w = 0;
        for (usize i = 0; i < std::min(a.size(), b.size()); ++i) w = std::max(w, std::abs(int(a[i]) - int(b[i])));
        return a.size() == b.size() ? w : 999;
    }
    static double mean(const std::vector<u8>& a, const std::vector<u8>& b) {
        double s = 0;
        for (usize i = 0; i < std::min(a.size(), b.size()); ++i) s += std::abs(int(a[i]) - int(b[i]));
        return a.empty() ? 0.0 : s / static_cast<double>(a.size());
    }
};

INSTANTIATE_TEST_SUITE_P(X64, MfVpD3DMetal, ::testing::Values(true), bits_name);

// Learn-only until mf_m4_d3d_video_probe.
TEST_P(MfVpD3DMetal, Nv12ToBgraEqualsSystemMemory) {
    auto frames = decoded(4);
    ASSERT_EQ(frames.size(), 4u);
    for (const Frame& f : frames) {
        SCOPED_TRACE(f.sample);
        const auto nv12 = read_texture(f.texture, f.width, f.height + f.height / 2, f.sub);
        const auto want = system_vp(nv12, f.width, f.height, f.width, f.height);
        const auto got = gpu_vp(f.sample, f.width, f.height, f.width, f.height);
        ASSERT_EQ(got.size(), want.size());
        EXPECT_LE(worst(got, want), 2);
        for (usize i = 3; i < got.size(); i += 4) ASSERT_EQ(got[i], 0xFF) << i;  // X8: opaque
        (void)release(MfIface::Sample, f.sample);
    }
}

// Learn-only until mf_m4_d3d_video_probe.
TEST_P(MfVpD3DMetal, EveryOutputLayoutEqualsSystemMemory) {
    // NV12 in, every D3D11 video format out (the GPU pass's write paths:
    // planes, packed 4:2:2 through a scratch target, AYUV, the RGB family).
    auto frames = decoded(1);
    ASSERT_EQ(frames.size(), 1u);
    const Frame& f = frames[0];
    const auto nv12 = read_texture(f.texture, f.width, f.height + f.height / 2, f.sub);
    struct Out {
        const char* name;
        u32 dxgi;
        int tolerance;
    };
    const Out outs[] = {{"NV12", 103, 2}, {"P010", 104, 2 * 64}, {"YUY2", 107, 2}, {"AYUV", 100, 2},
                        {"ARGB32", 87, 2}, {"A2R10G10B10", 24, 0}, {"A16B16G16R16F", 10, 0}};
    for (const Out& o : outs) {
        SCOPED_TRACE(o.name);
        const MfGuid sub = *mft_subtype_from_name(o.name);
        const auto want = system_vp(nv12, f.width, f.height, f.width, f.height, 0, sub);
        const auto got = gpu_vp(f.sample, f.width, f.height, f.width, f.height, 0, sub, o.dxgi);
        ASSERT_EQ(got.size(), want.size());
        if (o.dxgi == 24) {
            // 10-bit channels: compare per channel.
            int w = 0;
            for (usize i = 0; i + 3 < got.size(); i += 4) {
                u32 a, b;
                std::memcpy(&a, &got[i], 4);
                std::memcpy(&b, &want[i], 4);
                for (int c = 0; c < 3; ++c) w = std::max(w, std::abs(int((a >> (10 * c)) & 0x3FF) - int((b >> (10 * c)) & 0x3FF)));
                w = std::max(w, std::abs(int(a >> 30) - int(b >> 30)) * 1000);
            }
            EXPECT_LE(w, 8);
        } else if (o.dxgi == 10) {
            // Half floats: compare the values.
            double w = 0;
            for (usize i = 0; i + 1 < got.size(); i += 2) {
                u16 a, b;
                std::memcpy(&a, &got[i], 2);
                std::memcpy(&b, &want[i], 2);
                const auto h2f = [](u16 h) {
                    const int e = (h >> 10) & 0x1F, m = h & 0x3FF;
                    const double v = e == 0 ? std::ldexp(m, -24) : std::ldexp(1024 + m, e - 25);
                    return (h & 0x8000) ? -v : v;
                };
                w = std::max(w, std::fabs(h2f(a) - h2f(b)));
            }
            EXPECT_LE(w, 2.0 / 255.0);
        } else if (o.dxgi == 104) {
            int w = 0;
            for (usize i = 0; i + 1 < got.size(); i += 2) {
                u16 a, b;
                std::memcpy(&a, &got[i], 2);
                std::memcpy(&b, &want[i], 2);
                w = std::max(w, std::abs(int(a) - int(b)));
            }
            EXPECT_LE(w, o.tolerance);
        } else {
            EXPECT_LE(worst(got, want), o.tolerance);
        }
    }
    (void)release(MfIface::Sample, f.sample);
}

// Learn-only until mf_m4_d3d_video_probe.
TEST_P(MfVpD3DMetal, EveryInputLayoutEqualsSystemMemory) {
    // Inputs of every D3D11 video format (made on the GPU from a decoded
    // NV12 picture), converted to RGB32 and, from ARGB32, to NV12 (the
    // chroma tent): the GPU pass's read paths against the CPU converter
    // reading the same texture bytes.
    auto frames = decoded(1);
    ASSERT_EQ(frames.size(), 1u);
    const Frame& f = frames[0];
    struct Case {
        const char* in;
        u32 dxgi;
        const char* out;
        int tolerance;
    };
    const Case cases[] = {{"P010", 104, "RGB32", 2}, {"YUY2", 107, "RGB32", 2}, {"AYUV", 100, "RGB32", 2},
                          {"ARGB32", 87, "RGB32", 2}, {"A2R10G10B10", 24, "RGB32", 2},
                          {"A16B16G16R16F", 10, "RGB32", 2}, {"ARGB32", 87, "NV12", 2}, {"ARGB32", 87, "YUY2", 2}};
    for (const Case& c : cases) {
        SCOPED_TRACE(std::string(c.in) + "->" + c.out);
        const MfGuid isub = *mft_subtype_from_name(c.in), osub = *mft_subtype_from_name(c.out);
        // The input texture: NV12 -> c.in on the GPU, kept.
        in_sub = mft::MFVideoFormat_NV12;
        const GuestAddr maker = vp(true, f.width, f.height, isub, f.width, f.height);
        set_time(f.sample, 0);
        ASSERT_EQ(process_input(maker, f.sample), S_OK_HR);
        auto [mh, input] = pull(maker, 0);
        ASSERT_EQ(mh, S_OK_HR);
        (void)release(MfIface::Transform, maker);
        const GuestAddr itex = texture_of(input);
        const auto [ipitch, irows] = shape(isub, f.width, f.height);
        const auto bytes = read_texture(itex, ipitch, irows);
        in_sub = isub;
        const auto want = system_vp(bytes, f.width, f.height, f.width, f.height, 0, osub);
        const u32 odxgi = std::string(c.out) == "NV12" ? 103u : std::string(c.out) == "YUY2" ? 107u : 88u;
        const auto got = gpu_vp(input, f.width, f.height, f.width, f.height, 0, osub, odxgi);
        EXPECT_LE(worst(got, want), c.tolerance);
        in_sub = mft::MFVideoFormat_NV12;
        (void)release(MfIface::Sample, input);
    }
    (void)release(MfIface::Sample, f.sample);
}

// Learn-only until mf_m4_d3d_video_probe.
TEST_P(MfVpD3DMetal, ScaledAndRotated) {
    auto frames = decoded(1);
    ASSERT_EQ(frames.size(), 1u);
    const Frame& f = frames[0];
    const auto nv12 = read_texture(f.texture, f.width, f.height + f.height / 2, f.sub);
    {
        // Rotated by MF_MT_VIDEO_ROTATION 90 into the swapped size: no scaling,
        // so the pictures agree as closely as unrotated ones.
        SCOPED_TRACE("rotated");
        const auto want = system_vp(nv12, f.width, f.height, f.height, f.width, 90);
        const auto got = gpu_vp(f.sample, f.width, f.height, f.height, f.width, 90);
        EXPECT_LE(worst(got, want), 2);
    }
    {
        // Scaled 2x: bilinear against Lanczos-3 (deviation row): close on average.
        SCOPED_TRACE("scaled");
        const auto want = system_vp(nv12, f.width, f.height, f.width * 2, f.height * 2);
        const auto got = gpu_vp(f.sample, f.width, f.height, f.width * 2, f.height * 2);
        ASSERT_EQ(got.size(), want.size());
        EXPECT_LE(mean(got, want), 3.0);
    }
    {
        // Letterboxed into a wider output: the border columns are black (the
        // default border colour), the picture between them.
        SCOPED_TRACE("letterbox");
        const u32 ow = f.width * 2, oh = f.height;
        const auto want = system_vp(nv12, f.width, f.height, ow, oh);
        const auto got = gpu_vp(f.sample, f.width, f.height, ow, oh);
        ASSERT_EQ(got.size(), want.size());
        for (u32 y = 0; y < oh; y += 16) {
            EXPECT_EQ(got[usize{y} * ow * 4 + 0], 0);
            EXPECT_EQ(got[usize{y} * ow * 4 + 1], 0);
            EXPECT_EQ(got[usize{y} * ow * 4 + 2], 0);
        }
        EXPECT_LE(worst(got, want), 2);  // the same size picture, centred: no scaling
    }
    (void)release(MfIface::Sample, f.sample);
}

// Learn-only until mf_m4_d3d_video_probe.
TEST_P(MfVpD3DMetal, HeldSamplesBlockUntilReleased) {
    auto frames = decoded(1);
    ASSERT_EQ(frames.size(), 1u);
    const Frame& f = frames[0];
    const GuestAddr t = vp(true, f.width, f.height, mft::MFVideoFormat_RGB32, f.width, f.height);
    std::vector<GuestAddr> held;
    for (int i = 0; i < 18; ++i) {  // max(MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT, 1) + 17
        set_time(f.sample, i * 333333LL);  // one frame-rate slot per input
        ASSERT_EQ(process_input(t, f.sample), S_OK_HR) << i;
        auto [h, smp] = pull(t, 0);
        ASSERT_EQ(h, S_OK_HR) << i;
        held.push_back(smp);
        ASSERT_EQ(pull(t, 0).first, kMfETransformNeedMoreInput) << i;
    }
    set_time(f.sample, 18 * 333333LL);
    ASSERT_EQ(process_input(t, f.sample), S_OK_HR);
    std::atomic<u32> result{0xCCCCCCCCu};
    std::atomic<bool> done{false};
    const GuestAddr db = alloc(32), st = out_ptr();
    fill(db, 32, 0);
    std::thread worker([&] {
        const u64 args[5] = {t, 0, 1, db, st};
        result = call_own_cell(t, kTProcessOutput, args, 5, true);
        done = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_FALSE(done.load());
    (void)release(MfIface::Sample, held.front());
    ASSERT_TRUE(eventually([&] { return done.load(); }, 5000));
    worker.join();
    EXPECT_EQ(result.load(), S_OK_HR);
    held.erase(held.begin());
    held.push_back(static_cast<GuestAddr>(rd_ptr(db + 8)));
    EXPECT_NE(held.back(), 0u);
    for (GuestAddr s : held) (void)release(MfIface::Sample, s);
    (void)release(MfIface::Transform, t);
    (void)release(MfIface::Sample, f.sample);
}

}  // namespace
