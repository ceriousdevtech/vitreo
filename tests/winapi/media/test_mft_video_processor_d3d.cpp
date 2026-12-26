// SPDX-License-Identifier: LGPL-2.1-only
//
// The Video Processor MFT's D3D11 mode over FakeD3D11Bridge devices, both
// bitnesses.
//
// Learn-only until mf_m4_d3d_video_probe -- every test in this file: the
// recorded adapter refuses D3D11 mode ("VP D3D SET_D3D_MANAGER -> 80004002",
// kept for a device that is not Vitreo's), so the expectations are the plan's
// provisional rules (decision 10), each cited to Learn ("Direct3D-Aware
// MFTs", "Video Processor MFT", MF_SA_D3D11_BINDFLAGS,
// IMFTransform::ProcessOutput). The fake bridge converts with
// media::convert_image, so a GPU-path output is compared with the
// system-memory output of the same input.
#include "fake_d3d11_bridge.hpp"
#include "mft_video_conv_driver.hpp"

#include "winapi/media/mfplat/mf_dxgi_buffer.hpp"
#include "winapi/media/mfplat/mf_dxgi_exports.hpp"
#include "winapi/media/mfplat/mf_dxgi_manager.hpp"
#include "winapi/media/mft/mft_video_processor.hpp"

#include <thread>

namespace vitreo::winapi::mftest {
namespace {

namespace dx = mfdxgi;

class MfVideoProcessorD3D : public MftVideoConvFixture {
protected:
    void SetUp() override {
        MftVideoConvFixture::SetUp();
        mgr.runtime().staged_contracts = true;
        bridge = std::make_shared<FakeD3D11Bridge>(*this);
        mgr.services().d3d11 = bridge;
        dxe = create_mfplat_dxgi_exports(mgr);
        for (usize i = 0; i < dxe.entries.size(); ++i) dx_index[dxe.entries[i].name] = i;
        dev = bridge->make_device(1);
        manager = make_manager(dev);
    }
    void TearDown() override {
        mgr.dxgi().shutdown(marshaler);
        MftVideoConvFixture::TearDown();
    }
    GuestAddr make_conv() override {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(MfVideoProcessorMft::create(mgr, marshaler, mft::IID_IMFTransform, out), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    const char* conv_name() const override { return "VP"; }

    GuestAddr make_manager(GuestAddr device) {
        auto it = dx_index.find("MFCreateDXGIDeviceManager");
        const GuestAddr t = alloc(4), out = out_ptr();
        place_args_on(cpu, {t, out});
        dxe.entries[it->second].handler(marshaler);
        const u32 tok = rd32(t);
        const GuestAddr mc = static_cast<GuestAddr>(rd_ptr(out));
        EXPECT_EQ(hr(MfIface::DxgiDeviceManager, mc, 7, {device, tok}), S_OK_HR);  // ResetDevice
        return mc;
    }
    u32 out_flags(GuestAddr t) {
        const GuestAddr info = alloc(12);
        fill(info, 12, 0);
        EXPECT_EQ(T(t, kTGetOutputStreamInfo, {0, info}), S_OK_HR);
        return rd32(info);
    }
    /// A fake NV12 texture of @p w x @p h holding the probe's frame @p index,
    /// in a sample (one IMFDXGIBuffer) with @p time / @p dur.
    GuestAddr texture_sample(u32 w, u32 h, int index, i64 time, i64 dur, GuestAddr* tex_out = nullptr) {
        const GuestAddr tex = bridge->make_texture(dev, MfTextureDesc{w, h, 1, 1, dx::kDxgiFormatNV12, 0, 0x8, 0, 0});
        auto& bytes = bridge->texture(tex).bytes;
        write_frame(layout_of(mft::MFVideoFormat_NV12), bytes.data(), w, h, index);
        GuestAddr buf = 0;
        EXPECT_EQ(mf_create_dxgi_buffer_host(mgr.runtime(), marshaler, tex, 0, buf), S_OK_HR);
        if (auto b = mgr.buffers().find(buf)) (void)b->set_current_length(b->max_length());
        const GuestAddr s = new_sample();
        add_buffer(s, buf);
        set_time(s, time);
        set_duration(s, dur);
        if (tex_out) *tex_out = tex;
        return s;
    }
    /// ProcessOutput with pSample = @p in; {hr, pSample written back, dwStatus}.
    std::tuple<u32, GuestAddr, u32> pull(GuestAddr t, GuestAddr in = 0) {
        const u32 sz = is64 ? 32 : 16;
        const GuestAddr db = alloc(sz);
        fill(db, sz, 0);
        EXPECT_TRUE(marshaler.write_ptr(db + (is64 ? 8 : 4), in).is_ok());
        const GuestAddr st = out_ptr();
        fill(st, 4, 0);
        const u32 h = T(t, kTProcessOutput, {0, 1, db, st});
        return {h, static_cast<GuestAddr>(rd_ptr(db + (is64 ? 8 : 4))), rd32(st)};
    }
    GuestAddr texture_of_sample(GuestAddr smp) {
        auto s = mgr.samples().find(smp);
        if (!s || s->buffers().empty()) return 0;
        auto b = mgr.table().find_as<MfDxgiBuffer>(s->buffers()[0]);
        return b ? b->texture() : 0;
    }
    /// The system-memory output of @p sub for the probe's NV12 frame @p index.
    std::vector<u8> system_output(const MfGuid& sub, u32 ow, u32 oh, int index) {
        const GuestAddr t = configured(sub, ow, oh);
        const GuestAddr in = vsample(mft::MFVideoFormat_NV12, W, H, index, 0, 333333);
        EXPECT_EQ(process_input(t, in), S_OK_HR);
        (void)release(MfIface::Sample, in);
        const GuestAddr o = new_sample();
        add_buffer(o, mem_buffer(nullptr, 0, 4u << 20));
        auto [h, got, st] = pull(t, o);
        EXPECT_EQ(h, S_OK_HR);
        (void)got;
        (void)st;
        auto so = mgr.samples().find(o);
        auto b = mgr.table().find_as<MfBufferObject>(so->buffers()[0]);
        GuestAddr data = 0;
        EXPECT_EQ(b->lock(marshaler, data), S_OK_HR);
        std::vector<u8> bytes(b->current_length());
        EXPECT_TRUE(memory.read_bytes(data, bytes.data(), bytes.size()).is_ok());
        (void)b->unlock(marshaler);
        (void)release(MfIface::Sample, o);
        (void)release(MfIface::Transform, t);
        return bytes;
    }
    GuestAddr configured(const MfGuid& out, u32 ow, u32 oh) {
        const GuestAddr t = make_conv();
        EXPECT_EQ(T(t, kTSetInputType, {0, vtype(mft::MFVideoFormat_NV12, W, H), 0}), S_OK_HR);
        EXPECT_EQ(T(t, kTSetOutputType, {0, vtype(out, ow, oh), 0}), S_OK_HR);
        return t;
    }

    std::shared_ptr<FakeD3D11Bridge> bridge;
    DllExports dxe;
    std::map<std::string, usize> dx_index;
    GuestAddr dev{0}, manager{0};
};

// Learn-only until mf_m4_d3d_video_probe.
TEST_P(MfVideoProcessorD3D, SetD3DManagerAndStreamFlags) {
    const GuestAddr t = configured(mft::MFVideoFormat_RGB32, W, H);
    EXPECT_EQ(out_flags(t), 0u);  // "GetOutputStreamInfo -> 00000000 flags=0": caller-allocated before
    // A manager over a Vitreo device: D3D11 mode, provided samples (Learn "Direct3D-Aware MFTs").
    EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, manager}), S_OK_HR);
    auto vp = mgr.table().find_as<MfVideoProcessorMft>(t);
    ASSERT_TRUE(vp);
    EXPECT_TRUE(vp->d3d_output().active());
    EXPECT_EQ(out_flags(t) & kMftOutputStreamProvidesSamples, kMftOutputStreamProvidesSamples);
    // An output subtype that is no D3D11 video format stays caller-allocated (RGB24).
    EXPECT_EQ(T(t, kTSetOutputType, {0, vtype(mft::MFVideoFormat_RGB24, W, H), 0}), S_OK_HR);
    EXPECT_EQ(out_flags(t), 0u);
    EXPECT_EQ(T(t, kTSetOutputType, {0, vtype(mft::MFVideoFormat_NV12, W, H), 0}), S_OK_HR);
    EXPECT_EQ(out_flags(t), kMftOutputStreamProvidesSamples);
    // SET_D3D_MANAGER(0) leaves it.
    EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, 0}), S_OK_HR);
    EXPECT_FALSE(vp->d3d_output().active());
    EXPECT_EQ(out_flags(t), 0u);
    // A manager over a device the D3D11 owner does not know keeps the recorded
    // refusal ("VP D3D SET_D3D_MANAGER -> 80004002").
    const GuestAddr foreign = make_fake({dx::kIidID3D11Device});
    const GuestAddr other = make_manager(foreign);
    EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, other}), E_NOINTERFACE_HR);
    EXPECT_FALSE(vp->d3d_output().active());
    // Something that is not a DXGI device manager: E_NOINTERFACE as well.
    const GuestAddr junk = make_fake({});
    EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, junk}), E_NOINTERFACE_HR);
    (void)release(MfIface::DxgiDeviceManager, other);
    (void)release(MfIface::Transform, t);
}

// Learn-only until mf_m4_d3d_video_probe.
TEST_P(MfVideoProcessorD3D, ConvertCallsTheBridgeWithTheTypeParameters) {
    const std::vector<u8> want = system_output(mft::MFVideoFormat_RGB32, W, H, 3);
    const GuestAddr t = configured(mft::MFVideoFormat_RGB32, W, H);
    // BT.709 studio input, full-range not set: the bridge sees the type's colour.
    EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, manager}), S_OK_HR);
    GuestAddr src_tex = 0;
    const GuestAddr in = texture_sample(W, H, 3, 666666, 333333, &src_tex);
    const u32 reads_before = bridge->calls.read;
    EXPECT_EQ(process_input(t, in), S_OK_HR);
    (void)release(MfIface::Sample, in);
    // Learn ProcessOutput: a caller's sample is refused when the MFT provides them.
    const GuestAddr client = new_sample();
    add_buffer(client, mem_buffer(nullptr, 0, 4u << 20));
    EXPECT_EQ(std::get<0>(pull(t, client)), E_INVALIDARG_HR);
    (void)release(MfIface::Sample, client);
    auto [h, smp, st] = pull(t);
    ASSERT_EQ(h, S_OK_HR);
    ASSERT_NE(smp, 0u);
    EXPECT_EQ(bridge->calls.read, reads_before);  // the input texture was never read on the CPU
    ASSERT_EQ(bridge->converts.size(), 1u);
    const MfVideoConvert& c = bridge->converts[0];
    EXPECT_EQ(c.src_texture, src_tex);
    EXPECT_EQ(c.src_sub, 0u);
    const i32 whole[4] = {0, 0, static_cast<i32>(W), static_cast<i32>(H)};
    EXPECT_EQ(std::memcmp(c.src_rect, whole, sizeof whole), 0);
    EXPECT_EQ(std::memcmp(c.dst_rect, whole, sizeof whole), 0);
    EXPECT_EQ(c.rotation, 0u);
    EXPECT_EQ(c.border_argb, 0xFF000000u);
    EXPECT_FALSE(c.src_full_range);
    // The provided sample: one IMFDXGIBuffer over a B8G8R8X8 render-target texture
    // of the output size (Learn MF_SA_D3D11_BINDFLAGS: RENDER_TARGET | SHADER_RESOURCE).
    const GuestAddr tex = texture_of_sample(smp);
    ASSERT_NE(tex, 0u);
    EXPECT_EQ(c.dst_texture, tex);
    MfTextureDesc d{};
    ASSERT_TRUE(bridge->texture_desc(tex, d));
    EXPECT_EQ(d.format, 88u);
    EXPECT_EQ(d.width, W);
    EXPECT_EQ(d.height, H);
    EXPECT_EQ(d.bind_flags, dx::kBindRenderTarget | dx::kBindShaderResource);
    EXPECT_EQ(d.usage, dx::kUsageDefault);
    EXPECT_EQ(bridge->texture(tex).bytes, want);  // the same picture as the system-memory output
    const GuestAddr tm = alloc(8);
    EXPECT_EQ(hr(MfIface::Sample, smp, 35, {tm}), S_OK_HR);
    EXPECT_EQ(static_cast<i64>(rd64(tm)), 666666);
    EXPECT_EQ(std::get<0>(pull(t)), kMfETransformNeedMoreInput);
    auto vp = mgr.table().find_as<MfVideoProcessorMft>(t);
    EXPECT_EQ(vp->d3d_output().gpu_outputs(), 1u);
    (void)release(MfIface::Sample, smp);
    (void)release(MfIface::Transform, t);
}

// Learn-only until mf_m4_d3d_video_probe.
TEST_P(MfVideoProcessorD3D, ControlsReachTheBridge) {
    const GuestAddr t = configured(mft::MFVideoFormat_NV12, W, H);
    EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, manager}), S_OK_HR);
    auto [hc, ctl] = qi(MfIface::Transform, t, conv_parse_guid("{2424b3f2-eb23-40f1-91aa-74bddeea0883}"));
    ASSERT_EQ(hc, S_OK_HR);
    // SetMirror(MIRROR_HORIZONTAL), SetBorderColor(red), SetDestinationRectangle(bottom half).
    EXPECT_EQ(hr(MfIface::VideoProcessorControl3, ctl, 6, {1}), S_OK_HR);
    const GuestAddr argb = alloc(4);
    EXPECT_TRUE(memory.write_u32(argb, 0xFFFF0000u).is_ok());  // MFARGB: B, G, R, A bytes
    EXPECT_EQ(hr(MfIface::VideoProcessorControl3, ctl, 3, {argb}), S_OK_HR);
    const GuestAddr rect = alloc(16);
    const i32 r[4] = {0, static_cast<i32>(H / 2), static_cast<i32>(W), static_cast<i32>(H)};
    EXPECT_TRUE(memory.write_bytes(rect, reinterpret_cast<const Byte*>(r), 16).is_ok());
    EXPECT_EQ(hr(MfIface::VideoProcessorControl3, ctl, 5, {rect}), S_OK_HR);
    const GuestAddr in = texture_sample(W, H, 1, 0, 333333);
    EXPECT_EQ(process_input(t, in), S_OK_HR);
    (void)release(MfIface::Sample, in);
    auto [h, smp, st] = pull(t);
    ASSERT_EQ(h, S_OK_HR);
    ASSERT_EQ(bridge->converts.size(), 1u);
    const MfVideoConvert& c = bridge->converts[0];
    EXPECT_TRUE(c.mirror_h);
    EXPECT_FALSE(c.mirror_v);
    EXPECT_EQ(c.border_argb & 0x00FFFFFFu, 0x00FF0000u);
    EXPECT_EQ(c.dst_rect[1], static_cast<i32>(H / 2));
    EXPECT_EQ(c.dst_rect[3], static_cast<i32>(H));
    (void)release(MfIface::Sample, smp);
    (void)release(MfIface::VideoProcessorControl3, ctl);
    (void)release(MfIface::Transform, t);
}

// Learn-only until mf_m4_d3d_video_probe.
TEST_P(MfVideoProcessorD3D, SystemMemoryAndRefusedInputsAreUploaded) {
    const std::vector<u8> want = system_output(mft::MFVideoFormat_RGB32, W, H, 2);
    const GuestAddr t = configured(mft::MFVideoFormat_RGB32, W, H);
    EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, manager}), S_OK_HR);
    // A system-memory input in D3D11 mode: converted on the CPU, uploaded.
    const GuestAddr in = vsample(mft::MFVideoFormat_NV12, W, H, 2, 0, 333333);
    EXPECT_EQ(process_input(t, in), S_OK_HR);
    (void)release(MfIface::Sample, in);
    auto [h, smp, st] = pull(t);
    ASSERT_EQ(h, S_OK_HR);
    EXPECT_TRUE(bridge->converts.empty());
    EXPECT_EQ(bridge->texture(texture_of_sample(smp)).bytes, want);
    EXPECT_EQ(std::get<0>(pull(t)), kMfETransformNeedMoreInput);  // "after in 0 out -> c00d6d72"
    (void)release(MfIface::Sample, smp);
    // A texture input the GPU pass refuses (E_INVALIDARG): read back, converted on the CPU.
    bridge->convert_result = E_INVALIDARG_HR;
    const GuestAddr in2 = texture_sample(W, H, 2, 333333, 333333);
    EXPECT_EQ(process_input(t, in2), S_OK_HR);
    (void)release(MfIface::Sample, in2);
    auto [h2, smp2, st2] = pull(t);
    ASSERT_EQ(h2, S_OK_HR);
    EXPECT_EQ(bridge->converts.size(), 1u);
    EXPECT_EQ(bridge->texture(texture_of_sample(smp2)).bytes, want);
    EXPECT_EQ(std::get<0>(pull(t)), kMfETransformNeedMoreInput);
    // Any other bridge failure is the output's HRESULT.
    bridge->convert_result = 0x80004005u;
    const GuestAddr in3 = texture_sample(W, H, 2, 666666, 333333);
    EXPECT_EQ(process_input(t, in3), S_OK_HR);
    (void)release(MfIface::Sample, in3);
    EXPECT_EQ(std::get<0>(pull(t)), 0x80004005u);
    auto vp = mgr.table().find_as<MfVideoProcessorMft>(t);
    EXPECT_EQ(vp->d3d_output().cpu_outputs(), 2u);
    (void)release(MfIface::Sample, smp2);
    (void)release(MfIface::Transform, t);
}

// Learn-only until mf_m4_d3d_video_probe.
TEST_P(MfVideoProcessorD3D, HeldTextureInputSurvivesLeavingD3DMode) {
    const std::vector<u8> want = system_output(mft::MFVideoFormat_RGB32, W, H, 4);
    const GuestAddr t = configured(mft::MFVideoFormat_RGB32, W, H);
    EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, manager}), S_OK_HR);
    const GuestAddr in = texture_sample(W, H, 4, 0, 333333);
    EXPECT_EQ(process_input(t, in), S_OK_HR);
    (void)release(MfIface::Sample, in);
    EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, 0}), S_OK_HR);
    // Back to caller-allocated samples: the held texture is read back once.
    const GuestAddr o = new_sample();
    add_buffer(o, mem_buffer(nullptr, 0, 4u << 20));
    EXPECT_EQ(std::get<0>(pull(t, o)), S_OK_HR);
    auto so = mgr.samples().find(o);
    auto b = mgr.table().find_as<MfBufferObject>(so->buffers()[0]);
    GuestAddr data = 0;
    ASSERT_EQ(b->lock(marshaler, data), S_OK_HR);
    std::vector<u8> got(b->current_length());
    ASSERT_TRUE(memory.read_bytes(data, got.data(), got.size()).is_ok());
    (void)b->unlock(marshaler);
    EXPECT_EQ(got, want);
    (void)release(MfIface::Sample, o);
    (void)release(MfIface::Transform, t);
}

// Learn-only until mf_m4_d3d_video_probe.
TEST_P(MfVideoProcessorD3D, HeldSamplesBlockUntilReleased) {
    const GuestAddr t = configured(mft::MFVideoFormat_RGB32, W, H);
    EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, manager}), S_OK_HR);
    // The provided-sample cap: max(MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT, 1) + 17 (mft_d3d_output.hpp).
    std::vector<GuestAddr> held;
    for (int i = 0; i < 18; ++i) {
        const GuestAddr in = texture_sample(W, H, i, i * 333333LL, 333333);
        ASSERT_EQ(process_input(t, in), S_OK_HR) << i;
        (void)release(MfIface::Sample, in);
        auto [h, smp, st] = pull(t);
        ASSERT_EQ(h, S_OK_HR) << i;
        held.push_back(smp);
        ASSERT_EQ(std::get<0>(pull(t)), kMfETransformNeedMoreInput) << i;
    }
    const GuestAddr in = texture_sample(W, H, 18, 18 * 333333LL, 333333);
    ASSERT_EQ(process_input(t, in), S_OK_HR);
    (void)release(MfIface::Sample, in);
    std::atomic<bool> done{false};
    std::atomic<u32> late{0xCCCCCCCCu};
    const u32 sz = is64 ? 32 : 16;
    const GuestAddr db = alloc(sz), stp = out_ptr();
    fill(db, sz, 0);
    std::thread worker([&, x64 = is64] {
        const u64 args[5] = {t, 0, 1, db, stp};
        late = call_own_cell(t, kTProcessOutput, args, 5, x64);
        done = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_FALSE(done.load());  // waiting for a sample to come back
    (void)release(MfIface::Sample, held[0]);  // released on the test thread
    ASSERT_TRUE(eventually([&] { return done.load(); }, 5000));
    worker.join();
    EXPECT_EQ(late.load(), S_OK_HR);
    const GuestAddr late_smp = static_cast<GuestAddr>(rd_ptr(db + (is64 ? 8 : 4)));
    EXPECT_NE(late_smp, 0u);
    // A returned copy target is reused for the next output.
    EXPECT_EQ(mgr.table().find_as<MfVideoProcessorMft>(t)->d3d_output().reused_outputs(), 1u);
    for (usize i = 1; i < held.size(); ++i) (void)release(MfIface::Sample, held[i]);
    (void)release(MfIface::Sample, late_smp);
    (void)release(MfIface::Transform, t);
}

INSTANTIATE_TEST_SUITE_P(, MfVideoProcessorD3D, ::testing::Bool(), bits_name);

}  // namespace
}  // namespace vitreo::winapi::mftest
