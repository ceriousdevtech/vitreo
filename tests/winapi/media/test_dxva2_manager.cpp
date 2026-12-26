// SPDX-License-Identifier: LGPL-2.1-only
//
// Dxva2.dll's IDirect3DDeviceManager9, evr.dll's
// MFCreateVideoSampleFromSurface and MFCreateVideoSampleAllocator (D3D9
// mode), replaying tests/oracle_data/mf_m6_session_probe{64,32}.expected "==
// DXVA2 manager" (tools/oracle_probe/mf_m6_renderer_sections.c rp_dxva2_body)
// row by row on both bitnesses, over a fake guest D3D9 device whose
// CreateOffscreenPlainSurface makes fake surfaces.
#include "mf_oracle_replay.hpp"
#include "mf_platform_fixture.hpp"

#include "winapi/media/evr/dxva2_device_manager.hpp"
#include "winapi/media/mf/mf_session_exports.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mfplat/mf_dxgi_guids.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_media_type_convert.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "vitreo/com_iids.hpp"
#include "vitreo/graphics_iids.hpp"

#include <atomic>
#include <cstdio>
#include <map>
#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

namespace ms = mfsession;

// d3d9.h.
constexpr MfGuid kIidD3D9Surface = kIID_IDirect3DSurface9;

/// The probe's rp_qi_list IIDs, in its order, with the names it prints.
const std::vector<std::pair<MfGuid, const char*>>& qi_list_iids() {
    static const std::vector<std::pair<MfGuid, const char*>> v = {
        {ms::IID_IMFTransform, "IID_IMFTransform"},
        {ms::IID_IMFVideoDeviceID, "IID_IMFVideoDeviceID"},
        {ms::IID_IMFTopologyServiceLookupClient, "IID_IMFTopologyServiceLookupClient"},
        {ms::IID_IMFGetService, "IID_IMFGetService"},
        {ms::IID_IMFVideoMixerControl, "IID_IMFVideoMixerControl"},
        {ms::IID_IMFVideoMixerControl2, "IID_IMFVideoMixerControl2"},
        {ms::IID_IMFVideoProcessor, "IID_IMFVideoProcessor"},
        {ms::IID_IMFVideoMixerBitmap, "IID_IMFVideoMixerBitmap"},
        {ms::IID_IMFVideoPositionMapper, "IID_IMFVideoPositionMapper"},
        {ms::IID_IMFAttributes, "IID_IMFAttributes"},
        {ms::IID_IMFQualityAdvise, "IID_IMFQualityAdvise"},
        {kIID_IMarshal, "IID_IMarshal"},
        {ms::IID_IMFVideoPresenter, "IID_IMFVideoPresenter"},
        {ms::IID_IMFClockStateSink, "IID_IMFClockStateSink"},
        {ms::IID_IMFVideoDisplayControl, "IID_IMFVideoDisplayControl"},
        {ms::IID_IMFRateSupport, "IID_IMFRateSupport"},
        {ms::IID_IMFShutdown, "IID_IMFShutdown"},
        {ms::IID_IDirect3DDeviceManager9, "IID_IDirect3DDeviceManager9"},
        {ms::IID_IMFVideoSampleAllocator, "IID_IMFVideoSampleAllocator"},
        {mfdxgi::kIidIMFVideoSampleAllocatorCallback, "IID_IMFVideoSampleAllocatorCallback"},
        {ms::IID_IMFSample, "IID_IMFSample"},
        {mfdxgi::kIidIMFTrackedSample, "IID_IMFTrackedSample"},
        {ms::IID_IMFDesiredSample, "IID_IMFDesiredSample"},
    };
    return v;
}

std::string hex8(u32 v) {
    char b[16];
    std::snprintf(b, sizeof b, "%08x", v);
    return b;
}

class Dxva2ManagerTest : public MfPlatformFixture {
protected:
    struct Surface {
        u32 width{0}, height{0}, format{0}, pool{0};
    };

    void SetUp() override {
        MfPlatformFixture::SetUp();
        rec = Recording::load("mf_m6_session_probe", is64 ? 64 : 32);
        dxva2 = create_dxva2_exports(mgr);
        evr = create_evr_exports(mgr);
    }
    void TearDown() override {
        mgr.queues().begin_shutdown();
        MfPlatformFixture::TearDown();
    }
    u32 call(DllExports& t, const std::string& name, const std::vector<u64>& args) {
        for (auto& e : t.entries) {
            if (e.name != name) continue;
            place_args_on(cpu, args);
            e.handler(marshaler);
            return static_cast<u32>(cpu.gpr.rax);
        }
        ADD_FAILURE() << name << " not staged";
        return 0xDEADBEEF;
    }
    /// A guest IDirect3DDevice9 whose CreateOffscreenPlainSurface (slot 36)
    /// makes fake surfaces answering IDirect3DSurface9::GetDesc (slot 12).
    GuestAddr make_device() {
        const GuestAddr d = make_fake({kIID_IDirect3DDevice9});
        fake(d).slots[36] = [this](Marshaler& m, const u64* a, usize) -> u32 {
            const GuestAddr s = make_fake({kIidD3D9Surface});
            surfaces[s] = Surface{static_cast<u32>(a[1]), static_cast<u32>(a[2]), static_cast<u32>(a[3]),
                                  static_cast<u32>(a[4])};
            install_get_desc(s);
            (void)m.write_ptr(static_cast<GuestAddr>(a[5]), s);
            return S_OK_HR;
        };
        return d;
    }
    void install_get_desc(GuestAddr s) {
        fake(s).slots[12] = [this, s](Marshaler& m, const u64* a, usize) -> u32 {
            // D3DSURFACE_DESC (d3d9types.h): Format, Type, Usage, Pool,
            // MultiSampleType, MultiSampleQuality, Width, Height.
            const Surface& d = surfaces.at(s);
            const u32 v[8] = {d.format, 1 /* D3DRTYPE_SURFACE */, 0, d.pool, 0, 0, d.width, d.height};
            for (u32 i = 0; i < 8; ++i) (void)m.write_u32(static_cast<GuestAddr>(a[1]) + 4 * i, v[i]);
            return S_OK_HR;
        };
    }
    void put_row(const std::string& n, u32 h) { got.push_back(n + " -> " + hex8(h)); }
    void put_rowv(const std::string& n, u32 h, u64 v) { got.push_back(n + " -> " + hex8(h) + " " + std::to_string(v)); }
    void put_rowt(const std::string& n, u32 h, const std::string& t) { got.push_back(n + " -> " + hex8(h) + " " + t); }
    void put_rows(const std::string& n, const std::string& t) { got.push_back(n + ": " + t); }
    void qi_list(const std::string& tag, MfIface iface, GuestAddr cell) {
        std::string list;
        for (const auto& [iid, name] : qi_list_iids()) {
            auto [h, p] = qi(iface, cell, iid);
            if (h != S_OK_HR || p == 0) continue;
            list += (list.empty() ? "" : " ") + std::string(name);
            mgr.runtime().release(marshaler, p);
        }
        put_rows(tag + " interfaces", list.empty() ? "none" : list);
    }
    u32 dm(GuestAddr cell, u32 slot, std::vector<u64> args = {}) {
        return hr(MfIface::D3D9DeviceManager, cell, slot, std::move(args));
    }
    u32 get_service(GuestAddr obj, const MfGuid& service, const MfGuid& iid, GuestAddr out) {
        place_args_on(cpu, {obj, put_guid(service), put_guid(iid), out});
        return mgr.get_service(marshaler);
    }
    GuestAddr rgb32_type(u32 w, u32 h) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.create_object(marshaler, MfIface::MediaType, out), S_OK_HR);
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
        mfconv::Items items;
        mfconv::put_guid(items, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
        mfconv::put_guid(items, mfguid::MF_MT_SUBTYPE, mfguid::MFVideoFormat_RGB32);
        mfconv::put_pair(items, mfguid::MF_MT_FRAME_SIZE, w, h);
        mfconv::put_pair(items, mfguid::MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        mgr.table().find_as<MfAttributeObject>(t)->attrs.assign(marshaler, items);
        return t;
    }

    void run();

    Recording rec;
    DllExports dxva2, evr;
    std::map<GuestAddr, Surface> surfaces;
    std::vector<std::string> got;
};

void Dxva2ManagerTest::run() {
    // ---- DXVA2CreateDirect3DDeviceManager9 -------------------------------
    put_row("DXVA2CreateDirect3DDeviceManager9(NULL, NULL)", call(dxva2, "DXVA2CreateDirect3DDeviceManager9", {0, 0}));
    const GuestAddr token = alloc(4);
    ASSERT_TRUE(memory.write_u32(token, 0xCCCC).is_ok());
    put_row("DXVA2CreateDirect3DDeviceManager9(token, NULL)", call(dxva2, "DXVA2CreateDirect3DDeviceManager9", {token, 0}));
    const GuestAddr out = out_ptr();
    u32 h = call(dxva2, "DXVA2CreateDirect3DDeviceManager9", {token, out});
    const u32 tok = rd32(token);
    put_rowt("DXVA2CreateDirect3DDeviceManager9", h, tok != 0xCCCC && tok ? "token set" : "token zero");
    const GuestAddr m9 = static_cast<GuestAddr>(rd_ptr(out));
    ASSERT_NE(m9, 0u);
    {
        const GuestAddr token2 = alloc(4), out2 = out_ptr();
        (void)call(dxva2, "DXVA2CreateDirect3DDeviceManager9", {token2, out2});
        put_rows("DXVA2 second manager token", rd32(token2) == tok ? "same" : "other");
        (void)release(MfIface::D3D9DeviceManager, static_cast<GuestAddr>(rd_ptr(out2)));
    }
    qi_list("DXVA2 manager", MfIface::D3D9DeviceManager, m9);
    // Slots (dxva2api.h): ResetDevice 3, OpenDeviceHandle 4, CloseDeviceHandle 5,
    // TestDevice 6, LockDevice 7, UnlockDevice 8, GetVideoService 9.
    const GuestAddr hd_out = out_ptr(), hd2_out = out_ptr();
    put_row("DXVA2 OpenDeviceHandle before ResetDevice", dm(m9, 4, {hd_out}));
    put_row("DXVA2 OpenDeviceHandle(NULL)", dm(m9, 4, {0}));
    put_row("DXVA2 ResetDevice(NULL)", dm(m9, 3, {0, tok}));
    const GuestAddr dev = make_device();
    put_rows("DXVA2 D3D9Ex", "device");
    put_row("DXVA2 ResetDevice(wrong token)", dm(m9, 3, {dev, tok + 1}));
    put_row("DXVA2 ResetDevice", dm(m9, 3, {dev, tok}));
    put_row("DXVA2 OpenDeviceHandle", dm(m9, 4, {hd_out}));
    put_row("DXVA2 OpenDeviceHandle second", dm(m9, 4, {hd2_out}));
    const u64 hd = rd_ptr(hd_out), hd2 = rd_ptr(hd2_out);
    put_rows("DXVA2 handles", hd == hd2 ? "same" : "distinct");
    put_row("DXVA2 TestDevice", dm(m9, 6, {hd}));
    put_row("DXVA2 TestDevice(bogus)", dm(m9, 6, {0x7777}));
    const GuestAddr got_dev = out_ptr();
    const auto lock = [&](u64 handle, bool block) {
        EXPECT_TRUE(marshaler.write_ptr(got_dev, 0).is_ok());
        const u32 r = dm(m9, 7, {handle, got_dev, block ? 1u : 0u});
        if (const GuestAddr p = static_cast<GuestAddr>(rd_ptr(got_dev))) {
            if (block) put_rows("DXVA2 locked device", p == dev ? "same" : "other");
            mgr.runtime().release(marshaler, p);  // SAFE_RELEASE(got)
        } else if (block) {
            put_rows("DXVA2 locked device", "NULL");
        }
        return r;
    };
    {
        ASSERT_TRUE(marshaler.write_ptr(got_dev, 0).is_ok());
        const u32 r = dm(m9, 7, {hd, got_dev, 1});
        put_row("DXVA2 LockDevice(block)", r);
        const GuestAddr p = static_cast<GuestAddr>(rd_ptr(got_dev));
        put_rows("DXVA2 locked device", p == dev ? "same" : (p ? "other" : "NULL"));
        if (p) mgr.runtime().release(marshaler, p);
    }
    put_row("DXVA2 LockDevice(second handle, no block)", lock(hd2, false));
    put_row("DXVA2 LockDevice(same handle again)", lock(hd, false));
    put_row("DXVA2 UnlockDevice(second handle)", dm(m9, 8, {hd2, 0}));
    put_row("DXVA2 UnlockDevice", dm(m9, 8, {hd, 0}));
    put_row("DXVA2 UnlockDevice again", dm(m9, 8, {hd, 0}));
    put_row("DXVA2 LockDevice(NULL out)", dm(m9, 7, {hd, 0, 0}));
    const auto service = [&](const MfGuid& iid) {
        const GuestAddr o = out_ptr();
        const u32 r = dm(m9, 9, {hd, put_guid(iid), o});
        if (const GuestAddr p = static_cast<GuestAddr>(rd_ptr(o))) mgr.runtime().release(marshaler, p);
        return r;
    };
    put_row("DXVA2 GetVideoService(decoder)", service(ms::IID_IDirectXVideoDecoderService));
    put_row("DXVA2 GetVideoService(processor)", service(ms::IID_IDirectXVideoProcessorService));
    put_row("DXVA2 GetVideoService(IUnknown)", service(kIID_IUnknown));
    put_row("DXVA2 GetVideoService(IDirect3DDevice9)", service(kIID_IDirect3DDevice9));
    put_row("DXVA2 ResetDevice same device again", dm(m9, 3, {dev, tok}));
    put_row("DXVA2 TestDevice after reset", dm(m9, 6, {hd}));
    put_row("DXVA2 LockDevice after reset", lock(hd, false));
    put_row("DXVA2 CloseDeviceHandle", dm(m9, 5, {hd}));
    put_row("DXVA2 CloseDeviceHandle again", dm(m9, 5, {hd}));
    put_row("DXVA2 CloseDeviceHandle second", dm(m9, 5, {hd2}));
    put_row("DXVA2 CloseDeviceHandle(NULL)", dm(m9, 5, {0}));

    // ---- MFCreateVideoSampleFromSurface ----------------------------------
    put_row("MFCreateVideoSampleFromSurface(NULL, NULL)", call(evr, "MFCreateVideoSampleFromSurface", {0, 0}));
    {
        const GuestAddr so = out_ptr();
        put_row("MFCreateVideoSampleFromSurface(NULL)", call(evr, "MFCreateVideoSampleFromSurface", {0, so}));
        const GuestAddr s = static_cast<GuestAddr>(rd_ptr(so));
        ASSERT_NE(s, 0u);
        const GuestAddr n = alloc(4);
        ASSERT_TRUE(memory.write_u32(n, 0xCCCC).is_ok());
        put_rowv("sample from NULL GetBufferCount", hr(MfIface::Sample, s, 39, {n}), rd32(n));
        qi_list("sample from NULL", MfIface::Sample, s);
        for (const auto& [iid, name] : std::vector<std::pair<MfGuid, std::string>>{
                 {mfdxgi::kIidIMFTrackedSample, "IMFTrackedSample"}, {ms::IID_IMFDesiredSample, "IMFDesiredSample"}}) {
            auto [r, p] = qi(MfIface::Sample, s, iid);
            put_row("sample from NULL QI " + name, r);
            if (p) mgr.runtime().release(marshaler, p);
        }
        (void)release(MfIface::Sample, s);
    }
    {
        const GuestAddr so = out_ptr();
        put_row("DXVA2 CreateOffscreenPlainSurface 64x32 X8R8G8B8",
                mgr.runtime().call(marshaler, dev, 36,
                                   std::vector<u64>{dev, 64, 32, 22 /* D3DFMT_X8R8G8B8 */, 0 /* DEFAULT */, so, 0}.data(), 7));
        const GuestAddr surf = static_cast<GuestAddr>(rd_ptr(so));
        ASSERT_NE(surf, 0u);
        const GuestAddr sample_out = out_ptr();
        put_row("MFCreateVideoSampleFromSurface(surface)", call(evr, "MFCreateVideoSampleFromSurface", {surf, sample_out}));
        const GuestAddr s = static_cast<GuestAddr>(rd_ptr(sample_out));
        ASSERT_NE(s, 0u);
        const GuestAddr n = alloc(4);
        ASSERT_TRUE(memory.write_u32(n, 0xCCCC).is_ok());
        put_rowv("sample from surface GetBufferCount", hr(MfIface::Sample, s, 39, {n}), rd32(n));
        const GuestAddr bo = out_ptr();
        put_row("sample from surface GetBufferByIndex(0)", hr(MfIface::Sample, s, 40, {0, bo}));
        const GuestAddr b = static_cast<GuestAddr>(rd_ptr(bo));
        ASSERT_NE(b, 0u);
        const GuestAddr len = alloc(4), mx = alloc(4);
        ASSERT_TRUE(memory.write_u32(len, 0xCCCC).is_ok());
        ASSERT_TRUE(memory.write_u32(mx, 0xCCCC).is_ok());
        put_rowv("surface buffer GetCurrentLength", hr(MfIface::MediaBuffer, b, 5, {len}), rd32(len));
        put_rowv("surface buffer GetMaxLength", hr(MfIface::MediaBuffer, b, 7, {mx}), rd32(mx));
        const GuestAddr back = out_ptr();
        const u32 r = get_service(b, mft::MR_BUFFER_SERVICE, kIidD3D9Surface, back);
        const GuestAddr bp = static_cast<GuestAddr>(rd_ptr(back));
        put_rowt("surface buffer MR_BUFFER_SERVICE IDirect3DSurface9", r, bp ? (bp == surf ? "same surface" : "other") : "NULL");
        if (bp) mgr.runtime().release(marshaler, bp);
        const GuestAddr pp = out_ptr();
        put_row("surface buffer Lock", hr(MfIface::MediaBuffer, b, 3, {pp, mx, len}));
        auto [q2d, p2d] = qi(MfIface::MediaBuffer, b, MfObjectTable::iid(MfIface::Buffer2D));
        put_row("surface buffer QI IMF2DBuffer", q2d);
        if (p2d) mgr.runtime().release(marshaler, p2d);
        (void)release(MfIface::MediaBuffer, b);
        (void)release(MfIface::Sample, s);
        EXPECT_EQ(fake_refs(surf), 1u) << "the sample and its buffer released the surface";
        mgr.runtime().release(marshaler, surf);
    }
    {
        const GuestAddr bo = out_ptr();
        ASSERT_EQ(mgr.buffers().create_memory(marshaler, 16, bo), S_OK_HR);
        const GuestAddr b = static_cast<GuestAddr>(rd_ptr(bo));
        const GuestAddr so = out_ptr();
        put_row("MFCreateVideoSampleFromSurface(memory buffer)", call(evr, "MFCreateVideoSampleFromSurface", {b, so}));
        if (const GuestAddr s = static_cast<GuestAddr>(rd_ptr(so))) (void)release(MfIface::Sample, s);
        (void)release(MfIface::MediaBuffer, b);
    }

    // ---- MFCreateVideoSampleAllocator ------------------------------------
    {
        const GuestAddr t = rgb32_type(64, 32);
        put_row("MFCreateVideoSampleAllocator(NULL)",
                call(evr, "MFCreateVideoSampleAllocator", {put_guid(ms::IID_IMFVideoSampleAllocator), 0}));
        {
            const GuestAddr ao = out_ptr();
            put_row("MFCreateVideoSampleAllocator(IMFTransform)",
                    call(evr, "MFCreateVideoSampleAllocator", {put_guid(ms::IID_IMFTransform), ao}));
            EXPECT_EQ(rd_ptr(ao), 0u);
        }
        const GuestAddr ao = out_ptr();
        put_row("MFCreateVideoSampleAllocator(IMFVideoSampleAllocator)",
                call(evr, "MFCreateVideoSampleAllocator", {put_guid(ms::IID_IMFVideoSampleAllocator), ao}));
        const GuestAddr al = static_cast<GuestAddr>(rd_ptr(ao));
        ASSERT_NE(al, 0u);
        constexpr MfIface A = MfIface::VideoSampleAllocator;
        qi_list("sample allocator", A, al);
        {
            auto [r, p] = qi(A, al, mfdxgi::kIidIMFVideoSampleAllocatorCallback);
            put_row("sample allocator QI IMFVideoSampleAllocatorCallback", r);
            if (p) mgr.runtime().release(marshaler, p);
        }
        // Slots: SetDirectXManager 3, UninitializeSampleAllocator 4,
        // InitializeSampleAllocator 5, AllocateSample 6.
        GuestAddr samples[3] = {out_ptr(), out_ptr(), out_ptr()};
        put_row("sample allocator AllocateSample before init", hr(A, al, 6, {samples[0]}));
        put_row("sample allocator InitializeSampleAllocator before manager", hr(A, al, 5, {2, t}));
        put_row("sample allocator SetDirectXManager", hr(A, al, 3, {m9}));
        put_row("sample allocator InitializeSampleAllocator(0)", hr(A, al, 5, {0, t}));
        put_row("sample allocator InitializeSampleAllocator(NULL type)", hr(A, al, 5, {2, 0}));
        put_row("sample allocator InitializeSampleAllocator(2, RGB32 64x32)", hr(A, al, 5, {2, t}));
        for (int i = 0; i < 3; ++i) {
            ASSERT_TRUE(marshaler.write_ptr(samples[i], 0).is_ok());
            put_row("sample allocator AllocateSample " + std::to_string(i), hr(A, al, 6, {samples[i]}));
        }
        const GuestAddr s0 = static_cast<GuestAddr>(rd_ptr(samples[0]));
        ASSERT_NE(s0, 0u);
        {
            const GuestAddr n = alloc(4);
            ASSERT_TRUE(memory.write_u32(n, 0xCCCC).is_ok());
            put_rowv("allocated sample GetBufferCount", hr(MfIface::Sample, s0, 39, {n}), rd32(n));
            const GuestAddr bo = out_ptr();
            ASSERT_EQ(hr(MfIface::Sample, s0, 40, {0, bo}), S_OK_HR);
            const GuestAddr b = static_cast<GuestAddr>(rd_ptr(bo));
            const GuestAddr sfo = out_ptr();
            put_row("allocated sample buffer MR_BUFFER_SERVICE", get_service(b, mft::MR_BUFFER_SERVICE, kIidD3D9Surface, sfo));
            const GuestAddr sf = static_cast<GuestAddr>(rd_ptr(sfo));
            ASSERT_NE(sf, 0u);
            const GuestAddr desc = alloc(32);
            ASSERT_EQ(mgr.runtime().call(marshaler, sf, 12, std::vector<u64>{sf, desc}.data(), 2), S_OK_HR);
            char text[96];
            std::snprintf(text, sizeof text, "%ux%u format %u pool %u usage %08x", rd32(desc + 24), rd32(desc + 28),
                          rd32(desc), rd32(desc + 12), rd32(desc + 8));
            put_rows("allocated sample surface", text);
            mgr.runtime().release(marshaler, sf);
            (void)release(MfIface::MediaBuffer, b);
        }
        (void)release(MfIface::Sample, s0);
        ASSERT_TRUE(marshaler.write_ptr(samples[0], 0).is_ok());
        // The probe pumps 50 ms: the sample comes back on a work-queue thread.
        u32 again = 0xCCCCCCCCu;
        (void)eventually([&] {
            again = hr(A, al, 6, {samples[0]});
            return again == S_OK_HR;
        });
        put_row("sample allocator AllocateSample after a release", again);
        for (GuestAddr p : samples)
            if (const GuestAddr s = static_cast<GuestAddr>(rd_ptr(p))) (void)release(MfIface::Sample, s);
        put_row("sample allocator UninitializeSampleAllocator", hr(A, al, 4));
        ASSERT_TRUE(marshaler.write_ptr(samples[0], 0).is_ok());
        put_row("sample allocator AllocateSample after uninit", hr(A, al, 6, {samples[0]}));
        put_row("sample allocator SetDirectXManager(NULL)", hr(A, al, 3, {0}));
        (void)release(A, al);
        (void)release(MfIface::MediaType, t);
    }
    mgr.runtime().release(marshaler, dev);
    (void)release(MfIface::D3D9DeviceManager, m9);
    EXPECT_EQ(fake_refs(dev), 0u) << "the manager released its device reference";
}

TEST_P(Dxva2ManagerTest, ManagerRowsReplay) {
    run();
    if (HasFatalFailure()) return;
    std::vector<std::string> want = rec.section("DXVA2 manager");
    // Pinned deviations (dxva2_device_manager.hpp): NULL pointers Windows
    // dereferences are E_POINTER; the DXVA2 video services stay refused
    // (decision 8).
    const std::map<std::string, std::string> deviations = {
        {"DXVA2CreateDirect3DDeviceManager9(NULL, NULL): exception c0000005",
         "DXVA2CreateDirect3DDeviceManager9(NULL, NULL) -> 80004003"},
        {"DXVA2 ResetDevice(NULL): exception c0000005", "DXVA2 ResetDevice(NULL) -> 80004003"},
        {"DXVA2 LockDevice(NULL out): exception c0000005", "DXVA2 LockDevice(NULL out) -> 80004003"},
        {"DXVA2 GetVideoService(decoder) -> 00000000", "DXVA2 GetVideoService(decoder) -> 80004002"},
        {"DXVA2 GetVideoService(processor) -> 00000000", "DXVA2 GetVideoService(processor) -> 80004002"},
        {"DXVA2 GetVideoService(IUnknown) -> 00000000", "DXVA2 GetVideoService(IUnknown) -> 80004002"},
    };
    usize replaced = 0;
    for (auto& l : want) {
        if (auto it = deviations.find(l); it != deviations.end()) {
            l = it->second;
            ++replaced;
        }
    }
    EXPECT_EQ(replaced, deviations.size());
    ASSERT_EQ(got.size(), want.size());
    for (usize i = 0; i < want.size(); ++i) EXPECT_EQ(got[i], want[i]) << "row " << i;
}

TEST_P(Dxva2ManagerTest, BlockingLockWaitsForTheHolder) {
    // Learn IDirect3DDeviceManager9::LockDevice: with fBlock TRUE the call
    // waits until the holder unlocks.
    const GuestAddr token = alloc(4), out = out_ptr();
    ASSERT_EQ(call(dxva2, "DXVA2CreateDirect3DDeviceManager9", {token, out}), S_OK_HR);
    const GuestAddr m9 = static_cast<GuestAddr>(rd_ptr(out));
    const GuestAddr dev = make_device();
    ASSERT_EQ(dm(m9, 3, {dev, rd32(token)}), S_OK_HR);
    const GuestAddr h1o = out_ptr(), h2o = out_ptr();
    ASSERT_EQ(dm(m9, 4, {h1o}), S_OK_HR);
    ASSERT_EQ(dm(m9, 4, {h2o}), S_OK_HR);
    const u64 h1 = rd_ptr(h1o), h2 = rd_ptr(h2o);
    auto obj = mgr.table().find_as<MfD3D9DeviceManagerObject>(m9);
    ASSERT_TRUE(obj);
    GuestAddr d = 0;
    ASSERT_EQ(obj->lock_host(h1, d), S_OK_HR);
    EXPECT_EQ(d, dev);
    std::atomic<bool> done{false};
    std::thread t([&] {
        GuestAddr d2 = 0;
        EXPECT_EQ(obj->lock_host(h2, d2), S_OK_HR);
        done = true;
        EXPECT_EQ(obj->unlock_device(h2, false), S_OK_HR);
    });
    EXPECT_FALSE(eventually([&] { return done.load(); }, 50));
    EXPECT_EQ(obj->unlock_device(h1, false), S_OK_HR);
    t.join();
    EXPECT_TRUE(done.load());
    EXPECT_EQ(dm(m9, 8, {0x7777, 0}), dxva2::kEHandle);  // unknown handle
    (void)release(MfIface::D3D9DeviceManager, m9);
    mgr.runtime().release(marshaler, dev);
}

TEST_P(Dxva2ManagerTest, DesiredSampleTimes) {
    // Learn IMFDesiredSample: Get before Set MF_E_NOT_AVAILABLE; Set then
    // Get returns both values; Clear removes them; NULL outputs E_POINTER.
    const GuestAddr so = out_ptr();
    ASSERT_EQ(call(evr, "MFCreateVideoSampleFromSurface", {0, so}), S_OK_HR);
    const GuestAddr s = static_cast<GuestAddr>(rd_ptr(so));
    auto [r, d] = qi(MfIface::Sample, s, ms::IID_IMFDesiredSample);
    ASSERT_EQ(r, S_OK_HR);
    const GuestAddr t = alloc(8), dur = alloc(8);
    EXPECT_EQ(hr(MfIface::DesiredSample, d, 3, {t, dur}), 0xc00d36d6u);
    EXPECT_EQ(hr(MfIface::DesiredSample, d, 3, {0, dur}), E_POINTER_HR);
    if (is64) {
        (void)hr(MfIface::DesiredSample, d, 4, {333333, 166666});
    } else {
        (void)hr(MfIface::DesiredSample, d, 4, {333333, 0, 166666, 0});
    }
    EXPECT_EQ(hr(MfIface::DesiredSample, d, 3, {t, dur}), S_OK_HR);
    EXPECT_EQ(rd64(t), 333333u);
    EXPECT_EQ(rd64(dur), 166666u);
    (void)hr(MfIface::DesiredSample, d, 5);
    EXPECT_EQ(hr(MfIface::DesiredSample, d, 3, {t, dur}), 0xc00d36d6u);
    (void)release(MfIface::DesiredSample, d);
    (void)release(MfIface::Sample, s);
}

INSTANTIATE_TEST_SUITE_P(Abi, Dxva2ManagerTest, ::testing::Values(true, false), bits_name);

}  // namespace
