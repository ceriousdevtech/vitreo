// SPDX-License-Identifier: LGPL-2.1-only
//
// Media Foundation over the real D3D11 front-end on the real Metal backend
// (x64). One GuestMemory holds the MF platform (MftFixture) and a
// D3D11Manager on MetalDevice::instance(); MfPlatServices::d3d11 is the
// production D3D11MediaBridge, and MfPlatServices::vtable_call routes a COM
// call on a D3D11 object to the D3D11Manager method its vtable thunk names
// (the thunk addresses are identifiers here, never executed), with the
// arguments on a fresh x64 CPU state, under the device lock as
// create_d3d11_thunks takes it. Every other object stays the fixture's.
#pragma once

#include "../mft_stream_driver.hpp"

#include "graphics/metal/metal_device.hpp"
#include "winapi/graphics/d3d11/d3d11.hpp"
#include "winapi/graphics/d3d11/d3d11_internal.hpp"
#include "winapi/graphics/d3d11/d3d11_media_bridge.hpp"
#include "winapi/graphics/dxgi/dxgi.hpp"
#include "winapi/media/mfplat/mf_dxgi_exports.hpp"
#include "winapi/media/mfplat/mf_dxgi_guids.hpp"
#include "winapi/media/mfplat/mf_dxgi_manager.hpp"
#include "winapi/media/mft/mft_video_profile.hpp"

#include <functional>
#include <map>

namespace vitreo::winapi::mftest {

class MfD3D11MetalFixture : public MftFixture {
protected:
    enum class Kind { Device, Context, DxgiDevice, Texture2D, DxgiResource, DxgiSurface, Multithread, Srv, KeyedMutex };

    void SetUp() override {
        if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
        MftFixture::SetUp();
        ::vitreo::graphics::set_active_backend_device(&::vitreo::graphics::MetalDevice::instance());
        mgr.runtime().staged_contracts = true;
        // Distinct, never executed thunk addresses (clear of the fixture's
        // ThunkRegistry at 0x70000000).
        GuestAddr next = 0x7A000000;
        DxgiManager::MethodThunks dt{};
        auto* df = reinterpret_cast<GuestAddr*>(&dt);
        for (usize i = 0; i < sizeof(dt) / sizeof(GuestAddr); ++i) df[i] = (next += 0x10);
        dxgi.set_method_thunks(dt);
        D3D11Manager::MethodThunks th{};
        auto* f = reinterpret_cast<GuestAddr*>(&th);
        for (usize i = 0; i < sizeof(th) / sizeof(GuestAddr); ++i) f[i] = (next += 0x10);
        const auto note = [&](auto& arr, Kind k) {
            for (usize s = 0; s < arr.size(); ++s) thunk_kind[arr[s]] = {k, static_cast<u32>(s)};
        };
        note(th.device, Kind::Device);
        note(th.context, Kind::Context);
        note(th.dxgi_device, Kind::DxgiDevice);
        note(th.texture_2d, Kind::Texture2D);
        note(th.dxgi_resource, Kind::DxgiResource);
        note(th.dxgi_surface, Kind::DxgiSurface);
        note(th.multithread, Kind::Multithread);
        note(th.shader_resource_view, Kind::Srv);
        note(th.keyed_mutex, Kind::KeyedMutex);
        d3d11.set_method_thunks(th);
        // D3D11CreateDevice(NULL, HARDWARE, NULL, 0, NULL, 0, SDK, &dev, &level, &ctx).
        const GuestAddr outs = alloc(32);
        fill(outs, 32, 0);
        const u64 args[10] = {0, d3d11::DRIVER_TYPE_HARDWARE, 0, 0, 0, 0, d3d11::SDK_VERSION, outs, outs + 8, outs + 16};
        ASSERT_EQ(d3d_dispatch([&](Marshaler& m) { d3d11.impl_D3D11CreateDevice(m); }, args, 10), 0u);
        device = static_cast<GuestAddr>(rd64(outs));
        context = static_cast<GuestAddr>(rd64(outs + 16));
        ASSERT_NE(device, 0u);
        bridge = std::make_shared<D3D11MediaBridge>(d3d11);
        mgr.services().d3d11 = bridge;
        auto base = mgr.services().vtable_call;
        mgr.services().vtable_call = [this, base](Marshaler& m, GuestAddr punk, u32 slot, const u64* a, usize n) -> u32 {
            if (auto r = d3d_call(punk, slot, a, n)) return *r;
            return base(m, punk, slot, a, n);
        };
        dxe = create_mfplat_dxgi_exports(mgr);
        for (usize i = 0; i < dxe.entries.size(); ++i) dx_index[dxe.entries[i].name] = i;
        manager = make_manager(device, token);
    }
    void TearDown() override {
        if (!::vitreo::graphics::MetalDevice::instance().available()) return;
        mgr.dxgi().shutdown(marshaler);
        MftFixture::TearDown();
    }

    // ---- D3D11 calls ------------------------------------------------------------
    /// Runs @p body on a fresh x64 CPU state holding @p args (rcx, rdx, r8,
    /// r9, then the stack from +0x28), under the device lock; returns RAX.
    u32 d3d_dispatch(const std::function<void(Marshaler&)>& body, const u64* args, usize n) {
        thread_local GuestAddr stack = 0;
        thread_local int depth = 0;
        if (stack == 0) stack = alloc(0x8000);
        cpu::CpuState c;
        c.init_long_mode();
        c.gpr.rsp = stack + 0x7F00 - static_cast<GuestAddr>(depth) * 0x1000;
        const u64 regs[4] = {n > 0 ? args[0] : 0, n > 1 ? args[1] : 0, n > 2 ? args[2] : 0, n > 3 ? args[3] : 0};
        c.gpr.rcx = regs[0];
        c.gpr.rdx = regs[1];
        c.gpr.r8 = regs[2];
        c.gpr.r9 = regs[3];
        for (usize i = 4; i < n; ++i) (void)memory.write_u64(c.gpr.rsp + 0x28 + (i - 4) * 8, args[i]);
        Marshaler tm(memory);
        tm.attach_cpu(c);
        std::lock_guard<std::recursive_mutex> lock(d3d11.api_mutex());
        ++depth;
        body(tm);
        --depth;
        return static_cast<u32>(c.gpr.rax);
    }
    std::optional<u32> d3d_call(GuestAddr punk, u32 slot, const u64* a, usize n) {
        if (punk == 0) return std::nullopt;
        const auto vt = memory.read_u64(punk);
        if (vt.is_err()) return std::nullopt;
        const auto thunk = memory.read_u64(vt.value() + u64{slot} * 8);
        if (thunk.is_err()) return std::nullopt;
        auto it = thunk_kind.find(static_cast<GuestAddr>(thunk.value()));
        if (it == thunk_kind.end()) return std::nullopt;
        const usize s = it->second.second;
        return d3d_dispatch(
            [&](Marshaler& m) {
                switch (it->second.first) {
                    case Kind::Device: d3d11.impl_DeviceMethod(m, s); break;
                    case Kind::Context: d3d11.impl_ContextMethod(m, s); break;
                    case Kind::DxgiDevice: d3d11.impl_DxgiDeviceMethod(m, s); break;
                    case Kind::Texture2D: d3d11.impl_Texture2DMethod(m, s); break;
                    case Kind::DxgiResource: d3d11.impl_DxgiResourceMethod(m, s); break;
                    case Kind::DxgiSurface: d3d11.impl_DxgiSurfaceMethod(m, s); break;
                    case Kind::Multithread: d3d11.impl_MultithreadMethod(m, s); break;
                    case Kind::Srv: d3d11.impl_ShaderResourceViewMethod(m, s); break;
                    case Kind::KeyedMutex: d3d11.impl_KeyedMutexMethod(m, s); break;
                }
            },
            a, n);
    }
    u32 d3d(GuestAddr self, u32 slot, std::vector<u64> args) {
        args.insert(args.begin(), self);
        auto r = d3d_call(self, slot, args.data(), args.size());
        EXPECT_TRUE(r.has_value());
        return r.value_or(0xDEADBEEF);
    }
    u32 d3d_refs(GuestAddr obj) {
        (void)d3d(obj, 1, {});
        return d3d(obj, 2, {});
    }

    // ---- MF helpers -----------------------------------------------------------------
    GuestAddr make_manager(GuestAddr dev, u32& tok) {
        auto it = dx_index.find("MFCreateDXGIDeviceManager");
        const GuestAddr t = alloc(4), out = out_ptr();
        place_args_on(cpu, {t, out});
        dxe.entries[it->second].handler(marshaler);
        tok = rd32(t);
        const GuestAddr mc = static_cast<GuestAddr>(rd_ptr(out));
        EXPECT_EQ(hr(MfIface::DxgiDeviceManager, mc, 7, {dev, tok}), S_OK_HR);
        return mc;
    }
    const MftVideoProfile& profile_of(const std::string& stream) {
        return stream.rfind("hevc", 0) == 0 ? hevc_profile() : h264_profile();
    }
    static MfGuid out_subtype(const std::string& stream) {
        return stream == "hevc_main10" || stream.rfind("hevc10", 0) == 0 ? mft::MFVideoFormat_P010 : mft::MFVideoFormat_NV12;
    }
    static std::pair<u32, u32> size_of(const std::string& stream) {
        return stream.find("1080") != std::string::npos ? std::pair{1920u, 1080u} : std::pair{176u, 144u};
    }
    /// A decoder for @p stream; in D3D mode when @p d3d_mode; @p stream_attrs set on its output stream first.
    GuestAddr decoder(const std::string& stream, bool d3d_mode,
                      const std::vector<std::pair<MfGuid, u32>>& stream_attrs = {}) {
        const auto& p = profile_of(stream);
        const GuestAddr t = make_video_mft(p);
        if (!stream_attrs.empty()) {
            const GuestAddr ao = out_ptr();
            EXPECT_EQ(T(t, kTGetOutputStreamAttributes, {0, ao}), S_OK_HR);
            const GuestAddr a = static_cast<GuestAddr>(rd_ptr(ao));
            for (const auto& [k, v] : stream_attrs) mgr.table().find_as<MfAttributeObject>(a)->attrs.set_u32(marshaler, k, v);
            (void)release(MfIface::Attributes, a);
        }
        if (d3d_mode) EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageSetD3DManager, manager}), S_OK_HR);
        const auto [w, h] = size_of(stream);
        // "HEVC output MFVideoFormat_P010 not offered before the stream" in D3D
        // mode (mf_m7_gpu_probe): configure NV12, decode() takes P010 at the
        // stream change.
        const MfGuid first = d3d_mode ? mft::MFVideoFormat_NV12 : out_subtype(stream);
        EXPECT_EQ(configure(t, p.inputs.front(), w, h, first), S_OK_HR);
        return t;
    }
    /// ProcessOutput with pSample = @p in: {hr, the pSample written back}.
    std::pair<u32, GuestAddr> pull(GuestAddr t, GuestAddr in) {
        const GuestAddr db = alloc(32);
        fill(db, 32, 0);
        EXPECT_TRUE(marshaler.write_ptr(db + 8, in).is_ok());
        const GuestAddr st = out_ptr();
        const u32 h = T(t, kTProcessOutput, {0, 1, db, st});
        return {h, static_cast<GuestAddr>(rd_ptr(db + 8))};
    }
    /// Decodes the whole of @p stream; @p on_out sees every output sample (it
    /// is released right after), in output order.
    void decode(GuestAddr t, const std::string& stream, bool d3d_mode, const std::function<void(GuestAddr)>& on_out) {
        const auto& s = mediatest::cached(stream);
        const MfGuid sub = out_subtype(stream);
        const auto pull_all = [&] {
            for (int k = 0; k < 64; ++k) {
                GuestAddr client = 0;
                if (!d3d_mode) {
                    client = new_sample();
                    add_buffer(client, mem_buffer(nullptr, 0, out_size(t)));
                }
                auto [h, smp] = pull(t, client);
                if (h == kMfETransformStreamChange) {
                    if (client) (void)release(MfIface::Sample, client);
                    EXPECT_EQ(set_output_subtype(t, &sub), S_OK_HR);
                    continue;
                }
                if (h != S_OK_HR) {
                    if (client) (void)release(MfIface::Sample, client);
                    EXPECT_EQ(h, kMfETransformNeedMoreInput);
                    return;
                }
                on_out(smp);
                (void)release(MfIface::Sample, smp);
            }
        };
        for (usize i = 0; i < s.aus.size(); ++i) {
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
        EXPECT_EQ(T(t, kTProcessMessage, {kMftMessageCommandDrain, 0}), S_OK_HR);
        pull_all();
    }
    /// The first buffer of @p smp and, for an IMFDXGIBuffer, its texture (no reference kept).
    GuestAddr texture_of(GuestAddr smp) {
        auto s = mgr.samples().find(smp);
        if (!s || s->buffers().empty()) return 0;
        auto [hd, pd] = qi(MfIface::MediaBuffer, s->buffers()[0], mfdxgi::kIidIMFDXGIBuffer);
        if (hd != S_OK_HR) return 0;
        const GuestAddr to = out_ptr();
        (void)hr(MfIface::DxgiBuffer, pd, 3, {put_guid(mfdxgi::kIidID3D11Texture2D), to});
        const GuestAddr tex = static_cast<GuestAddr>(rd_ptr(to));
        (void)release(MfIface::DxgiBuffer, pd);
        if (tex) (void)d3d(tex, 2, {});
        return tex;
    }
    /// The subresource @p smp's IMFDXGIBuffer names (an H.264 output's array slice).
    u32 sub_of(GuestAddr smp) {
        auto s = mgr.samples().find(smp);
        if (!s || s->buffers().empty()) return ~0u;
        auto [hd, pd] = qi(MfIface::MediaBuffer, s->buffers()[0], mfdxgi::kIidIMFDXGIBuffer);
        if (hd != S_OK_HR) return ~0u;
        const GuestAddr sub = alloc(4);
        (void)hr(MfIface::DxgiBuffer, pd, 4, {sub});
        (void)release(MfIface::DxgiBuffer, pd);
        return rd32(sub);
    }
    /// The contiguous bytes of a system-memory output (its buffer's current length).
    std::vector<u8> system_bytes(GuestAddr smp) {
        auto s = mgr.samples().find(smp);
        auto b = mgr.buffers().find(s->buffers()[0]);
        GuestAddr data = 0;
        EXPECT_EQ(b->lock(marshaler, data), S_OK_HR);
        std::vector<u8> bytes(b->current_length());
        EXPECT_TRUE(memory.read_bytes(data, bytes.data(), bytes.size()).is_ok());
        (void)b->unlock(marshaler);
        return bytes;
    }
    /// CopyResource (an array's slice @p sub: CopySubresourceRegion) into a
    /// STAGING texture of the same size and format, Map(READ): the contiguous
    /// bytes at the texture's row bytes.
    std::vector<u8> read_via_map(GuestAddr tex, u32 sub = 0) {
        MfTextureDesc d{};
        EXPECT_TRUE(bridge->texture_desc(tex, d));
        const u32 bps = d.format == mfdxgi::kDxgiFormatP010 ? 2 : 1;
        const std::array<u32, 11> desc{d.width, d.height, 1, 1, d.format, 1, 0, 3 /*STAGING*/, 0, 0x20000, 0};
        const GuestAddr dp = alloc(44);
        EXPECT_TRUE(memory.write_bytes(dp, reinterpret_cast<const Byte*>(desc.data()), 44).is_ok());
        const GuestAddr so = out_ptr();
        EXPECT_EQ(d3d(device, 5, {dp, 0, so}), 0u);
        const GuestAddr staging = static_cast<GuestAddr>(rd_ptr(so));
        if (d.array_size > 1) (void)d3d(context, 46, {staging, 0, 0, 0, 0, tex, sub, 0});  // CopySubresourceRegion
        else (void)d3d(context, 47, {staging, tex});                                      // CopyResource
        const GuestAddr mapped = alloc(16);
        EXPECT_EQ(d3d(context, 14, {staging, 0, 1 /*READ*/, 0, mapped}), 0u);
        const GuestAddr data = static_cast<GuestAddr>(rd64(mapped));
        const u32 pitch = rd32(mapped + 8);
        const u32 row = d.width * bps, rows = d.height + d.height / 2;
        std::vector<u8> out(usize{row} * rows);
        for (u32 r = 0; r < rows; ++r)
            EXPECT_TRUE(memory.read_bytes(data + u64{r} * pitch, reinterpret_cast<Byte*>(out.data() + usize{r} * row), row).is_ok());
        (void)d3d(context, 15, {staging, 0});
        (void)d3d(staging, 2, {});
        return out;
    }

    DxgiManager dxgi{memory, true,
                     dxgi::AdapterInfo{.description = "Metal GPU",
                                       .vendor_id = dxgi::VENDOR_ID_APPLE,
                                       .dedicated_video_memory = 8ull * 1024 * 1024 * 1024}};
    D3D11Manager d3d11{memory, true, ::vitreo::graphics::MetalDevice::instance(), dxgi};
    std::map<GuestAddr, std::pair<Kind, u32>> thunk_kind;
    std::shared_ptr<D3D11MediaBridge> bridge;
    DllExports dxe;
    std::map<std::string, usize> dx_index;
    GuestAddr device{0}, context{0}, manager{0};
    u32 token{0};
};

}  // namespace vitreo::winapi::mftest
