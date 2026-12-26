// SPDX-License-Identifier: LGPL-2.1-only
//
// Evr.dll's default mixer as a standalone IMFTransform (MFCreateVideoMixer),
// replaying the mixer rows at the head of
// tests/oracle_data/mf_m6_session_probe{64,32}.expected "== EVR plugins"
// (tools/oracle_probe/mf_m6_renderer_sections.c rp_factory_rows) on both
// bitnesses, and mixing Direct3D 9 surface samples through fake guest
// surfaces whose LockRect hands out guest memory.
#include "mf_oracle_replay.hpp"
#include "evr_probe_presenter.hpp"
#include "mf_platform_fixture.hpp"

#include "winapi/media/evr/evr_class_factory.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"
#include "winapi/media/evr/evr_media_sink.hpp"
#include "winapi/media/mf/mf_clock.hpp"
#include "winapi/media/evr/evr_event_sink.hpp"
#include "winapi/media/evr/evr_service_lookup.hpp"
#include "winapi/media/mf/mf_session_exports.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mft/mft_builtin_converters.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mf_dxgi_guids.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_media_type_convert.hpp"
#include "vitreo/com_iids.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <chrono>
#include <map>
#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
using namespace vitreo::winapi::mftest::evrprobe;

namespace {

namespace ms = mfsession;

constexpr u32 kSetD3DManager = 2, kBeginStreaming = 0x10000000, kFlush = 0;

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
    };
    return v;
}

class EvrPlugins : public EvrProbeKit<MfPlatformFixture> {
protected:

    void SetUp() override {
        EvrProbeKit<MfPlatformFixture>::SetUp();
        rec = Recording::load("mf_m6_session_probe", is64 ? 64 : 32);
        evr = create_evr_exports(mgr);
        dxva2 = create_dxva2_exports(mgr);
        auto& s = mgr.runtime().services;
        // winoracle-gpu's desktop (== EVR "GetIdealVideoSize ... max 1978x1018").
        s.display_size = [](i32& w, i32& h) {
            w = 1978;
            h = 1018;
            return true;
        };
        s.client_size = [](u64 hwnd, i32& w, i32& h) {
            if (hwnd != kWindow) return false;
            w = 32;
            h = 16;
            return true;
        };
        s.present_video = [this](u64 hwnd, const u8* rgba, i32 w, i32 h, i32, i32, i32, i32) {
            ++presents;
            last_hwnd = hwnd;
            last_w = w;
            last_h = h;
            last.assign(rgba, rgba + static_cast<usize>(w) * static_cast<usize>(h) * 4);
        };
        s.hide_video = [](u64) {};
    }
    void TearDown() override {
        mgr.queues().begin_shutdown();
        EvrProbeKit<MfPlatformFixture>::TearDown();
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
    u32 x(GuestAddr t, u32 slot, std::vector<u64> args = {}) { return hr(MfIface::Transform, t, slot, std::move(args)); }
    GuestAddr make_type(const MfGuid& sub, u32 w, u32 h, bool independent) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.create_object(marshaler, MfIface::MediaType, out), S_OK_HR);
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
        mfconv::Items items;
        mfconv::put_guid(items, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
        mfconv::put_guid(items, mfguid::MF_MT_SUBTYPE, sub);
        mfconv::put_pair(items, mfguid::MF_MT_FRAME_SIZE, w, h);
        mfconv::put_pair(items, mfguid::MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        if (independent) mfconv::put_u32(items, mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
        mgr.table().find_as<MfAttributeObject>(t)->attrs.assign(marshaler, items);
        return t;
    }
    GuestAddr new_mixer() {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(call(evr, "MFCreateVideoMixer", {0, put_guid(kIidD3D9Device), put_guid(ms::IID_IMFTransform), out}),
                  S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    /// ProcessOutput into @p sample; dwStatus in @p status.
    u32 process_output(GuestAddr mixer, GuestAddr sample) {
        const GuestAddr b = alloc(32);
        fill(b, 32, 0);
        EXPECT_TRUE(memory.write_u32(b, 0).is_ok());
        EXPECT_TRUE(marshaler.write_ptr(b + (is64 ? 8 : 4), sample).is_ok());
        const GuestAddr st = alloc(4);
        return x(mixer, kOutput, {0, 1, b, st});
    }

    /// A guest IDirect3DDevice9 whose CreateOffscreenPlainSurface (slot 36)
    /// hands out make_surface surfaces; services.d3d9 makes it.
    void install_d3d9() {
        mgr.runtime().services.d3d9.create_device = [this](Marshaler& m, GuestAddr& dev) -> u32 {
            ++devices_made;
            dev = make_fake();
            fake(dev).refs = 1;
            fake(dev).slots[36] = [this](Marshaler& mm, const u64* a, usize) -> u32 {
                const u32 w = static_cast<u32>(a[1]), h = static_cast<u32>(a[2]);
                EXPECT_EQ(static_cast<u32>(a[3]), kD3dfmtX8R8G8B8);
                EXPECT_EQ(static_cast<u32>(a[4]), 0u);  // D3DPOOL_DEFAULT
                const GuestAddr surf = make_surface(w, h, static_cast<u32>(a[3]), static_cast<i32>(w * 4), w * h * 4);
                fake(surf).refs = 1;
                last_target = surf;
                return mm.write_ptr(static_cast<GuestAddr>(a[5]), surf).is_ok() ? S_OK_HR : E_POINTER_HR;
            };
            (void)m;
            return S_OK_HR;
        };
    }
    GuestAddr new_presenter() {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(call(evr, "MFCreateVideoPresenter",
                       {0, put_guid(kIidD3D9Device), put_guid(ms::IID_IMFVideoPresenter), out}),
                  S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    u32 vp(GuestAddr p, u32 slot, std::vector<u64> args = {}) { return hr(MfIface::VideoPresenter, p, slot, std::move(args)); }
    u32 on_clock_start(GuestAddr p) { return vp(p, 3, is64 ? std::vector<u64>{0, 0} : std::vector<u64>{0, 0, 0, 0}); }
    /// IMFTopologyServiceLookup whose LookupService answers the mixer
    /// service with @p mixer and the render service's IMediaEventSink with
    /// @p sink; everything else E_NOINTERFACE (no clock).
    GuestAddr make_lookup(GuestAddr mixer, GuestAddr sink) {
        const GuestAddr lk = make_fake();
        fake(lk).slots[3] = [this, mixer, sink](Marshaler& m, const u64* a, usize) -> u32 {
            MfGuid svc{}, iid{};
            EXPECT_TRUE(MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[3]), svc));
            EXPECT_TRUE(MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[4]), iid));
            lookups.push_back(iid);
            GuestAddr obj = 0;
            if (svc == ms::MR_VIDEO_MIXER_SERVICE && iid == ms::IID_IMFTransform) obj = mixer;
            if (svc == ms::MR_VIDEO_RENDER_SERVICE && iid == ms::IID_IMediaEventSink) obj = sink;
            if (obj == 0) return E_NOINTERFACE_HR;
            mgr.runtime().add_ref(m, obj);
            (void)m.write_ptr(static_cast<GuestAddr>(a[5]), obj);
            (void)m.write_u32(static_cast<GuestAddr>(a[6]), 1);
            return S_OK_HR;
        };
        return lk;
    }

    static constexpr u64 kWindow = 0x10010;
    Recording rec;
    DllExports evr, dxva2;
    std::vector<std::string> got;
    std::vector<MfGuid> lookups;
    std::vector<u8> last;
    i32 last_w{0}, last_h{0};
    u64 last_hwnd{0};
    u32 presents{0}, devices_made{0};
    GuestAddr last_target{0};
};

// == EVR rate probe "trusted default": the default mixer's and presenter's
// IEVRTrustedVideoPlugin (evr.h) called directly. The mixer is in trusted
// video mode and cannot constrict before an output type is set
// (MF_E_TRANSFORM_TYPE_NOT_SET, out untouched, before the NULL check); the
// presenter is not in trusted video mode and can constrict.
TEST_P(EvrPlugins, TrustedVideoPluginDefaultsRowsReplay) {
    auto plugin_rows = [&](const std::string& tag, MfIface base, GuestAddr obj) {
        auto [qh, tp] = qi(base, obj, ms::kIidEvrTrustedVideoPlugin);
        put_row(tag + " QI IEVRTrustedVideoPlugin", qh);
        ASSERT_EQ(qh, S_OK_HR);
        const GuestAddr y = alloc(4);
        ASSERT_TRUE(memory.write_u32(y, 7).is_ok());
        put_rowv(tag + " IsInTrustedVideoMode", hr(MfIface::EvrTrustedVideoPlugin, tp, 3, {y}), rd32(y));
        ASSERT_TRUE(memory.write_u32(y, 7).is_ok());
        put_rowv(tag + " CanConstrict", hr(MfIface::EvrTrustedVideoPlugin, tp, 4, {y}), rd32(y));
        put_row(tag + " SetConstriction(0)", hr(MfIface::EvrTrustedVideoPlugin, tp, 5, {0}));
        put_row(tag + " SetConstriction(100)", hr(MfIface::EvrTrustedVideoPlugin, tp, 5, {100}));
        put_row(tag + " DisableImageExport(1)", hr(MfIface::EvrTrustedVideoPlugin, tp, 6, {1}));
        put_row(tag + " DisableImageExport(0)", hr(MfIface::EvrTrustedVideoPlugin, tp, 6, {0}));
        put_row(tag + " IsInTrustedVideoMode(NULL)", hr(MfIface::EvrTrustedVideoPlugin, tp, 3, {0}));
        put_row(tag + " CanConstrict(NULL)", hr(MfIface::EvrTrustedVideoPlugin, tp, 4, {0}));
        (void)release(MfIface::EvrTrustedVideoPlugin, tp);
    };
    const GuestAddr out = out_ptr();
    put_row("trusted default mixer MFCreateVideoMixer",
            call(evr, "MFCreateVideoMixer", {0, put_guid(kIidD3D9Device), put_guid(ms::IID_IMFTransform), out}));
    const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
    ASSERT_NE(t, 0u);
    plugin_rows("trusted default mixer", MfIface::Transform, t);
    (void)release(MfIface::Transform, t);
    put_row("trusted default presenter MFCreateVideoPresenter",
            call(evr, "MFCreateVideoPresenter", {0, put_guid(kIidD3D9Device), put_guid(ms::IID_IMFVideoPresenter), out}));
    const GuestAddr p = static_cast<GuestAddr>(rd_ptr(out));
    ASSERT_NE(p, 0u);
    plugin_rows("trusted default presenter", MfIface::VideoPresenter, p);
    (void)release(MfIface::VideoPresenter, p);
    std::vector<std::string> want;
    for (const auto& l : rec.section("EVR rate probe"))
        if (l.rfind("trusted default ", 0) == 0) want.push_back(l);
    EXPECT_EQ(got, want);
}

TEST_P(EvrPlugins, FactoryRowsReplay) {
    put_rows("plugins probe window", "created");  // the probe's own window
    put_row("MFCreateVideoMixer(NULL out)",
            call(evr, "MFCreateVideoMixer", {0, put_guid(kIidD3D9Device), put_guid(ms::IID_IMFTransform), 0}));
    const GuestAddr out = out_ptr();
    put_row("MFCreateVideoMixer(D3D9, IMFTransform)",
            call(evr, "MFCreateVideoMixer", {0, put_guid(kIidD3D9Device), put_guid(ms::IID_IMFTransform), out}));
    const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
    ASSERT_NE(t, 0u);
    qi_list("default mixer", MfIface::Transform, t);
    const GuestAddr a = out_ptr(), b = out_ptr(), c = out_ptr(), d = out_ptr();
    put_rowv("default mixer GetStreamCount in", x(t, kCount, {a, b}), rd32(a));
    put_rowv("default mixer GetStreamCount out", S_OK_HR, rd32(b));
    const u32 h = x(t, kLimits, {a, b, c, d});
    put_rowt("default mixer GetStreamLimits", h,
             "in " + std::to_string(rd32(a)) + ".." + std::to_string(rd32(b)) + " out " + std::to_string(rd32(c)) + ".." +
                 std::to_string(rd32(d)));
    put_row("default mixer GetInputAvailableType(0,0) no device", x(t, kInAvail, {0, 0, out_ptr()}));
    put_row("default mixer GetOutputAvailableType(0,0) no device", x(t, kOutAvail, {0, 0, out_ptr()}));
    const GuestAddr nv12 = make_type(mfguid::MFVideoFormat_NV12, 176, 144, true);
    put_row("default mixer SetInputType(NV12, TEST_ONLY) no device", x(t, kSetIn, {0, nv12, 1}));
    put_row("default mixer SetInputType(NV12) no device", x(t, kSetIn, {0, nv12, 0}));
    put_row("default mixer ProcessMessage(SET_D3D_MANAGER, 0)", x(t, kMessage, {kSetD3DManager, 0}));
    put_row("default mixer ProcessMessage(BEGIN_STREAMING)", x(t, kMessage, {kBeginStreaming, 0}));
    const GuestAddr ids = alloc(4);
    ASSERT_TRUE(memory.write_u32(ids, 1).is_ok());
    put_row("default mixer AddInputStreams(1)", x(t, kAdd, {1, ids}));
    put_row("default mixer DeleteInputStream(1)", x(t, kDelete, {1}));
    put_row("default mixer DeleteInputStream(0)", x(t, kDelete, {0}));
    {
        auto [qh, id] = qi(MfIface::Transform, t, ms::IID_IMFVideoDeviceID);
        ASSERT_EQ(qh, S_OK_HR);
        const GuestAddr dev = alloc(16);
        const u32 gh = hr(MfIface::VideoDeviceID, id, 3, {dev});
        MfGuid g{};
        ASSERT_TRUE(memory.read_bytes(dev, reinterpret_cast<Byte*>(&g), 16).is_ok());
        put_rowt("default mixer GetDeviceID", gh, g == kIidD3D9Device ? "IID_IDirect3DDevice9" : "other");
        put_row("default mixer GetDeviceID(NULL)", hr(MfIface::VideoDeviceID, id, 3, {0}));
        (void)release(MfIface::VideoDeviceID, id);
    }
    (void)release(MfIface::Transform, t);
    put_row("MFCreateVideoMixer(IUnknown device)",
            call(evr, "MFCreateVideoMixer", {0, put_guid(kIidUnknown), put_guid(ms::IID_IMFTransform), out_ptr()}));
    put_row("MFCreateVideoMixer(D3D9, IMFVideoPresenter)",
            call(evr, "MFCreateVideoMixer", {0, put_guid(kIidD3D9Device), put_guid(ms::IID_IMFVideoPresenter), out_ptr()}));
    put_row("MFCreateVideoPresenter(NULL out)",
            call(evr, "MFCreateVideoPresenter", {0, put_guid(kIidD3D9Device), put_guid(ms::IID_IMFVideoPresenter), 0}));
    put_row("MFCreateVideoPresenter(D3D9, IMFVideoPresenter)",
            call(evr, "MFCreateVideoPresenter", {0, put_guid(kIidD3D9Device), put_guid(ms::IID_IMFVideoPresenter), out}));
    const GuestAddr p = static_cast<GuestAddr>(rd_ptr(out));
    ASSERT_NE(p, 0u);
    qi_list("default presenter", MfIface::VideoPresenter, p);
    put_row("default presenter GetCurrentMediaType before", vp(p, 9, {out_ptr()}));
    put_row("default presenter ProcessMessage(BEGINSTREAMING) uninitialized", vp(p, 8, {3, 0}));
    put_row("default presenter OnClockStart uninitialized", on_clock_start(p));
    {
        auto [qh, gs] = qi(MfIface::VideoPresenter, p, ms::IID_IMFGetService);
        ASSERT_EQ(qh, S_OK_HR);
        const GuestAddr o = out_ptr();
        put_row("default presenter MR_VIDEO_ACCELERATION_SERVICE IDirect3DDeviceManager9",
                hr(MfIface::GetService, gs,
                   3, {put_guid(ms::MR_VIDEO_ACCELERATION_SERVICE), put_guid(ms::IID_IDirect3DDeviceManager9), o}));
        if (rd_ptr(o)) (void)release(MfIface::D3D9DeviceManager, static_cast<GuestAddr>(rd_ptr(o)));
        put_row("default presenter MR_VIDEO_RENDER_SERVICE IMFVideoDisplayControl",
                hr(MfIface::GetService, gs,
                   3, {put_guid(ms::MR_VIDEO_RENDER_SERVICE), put_guid(ms::IID_IMFVideoDisplayControl), o}));
        if (rd_ptr(o)) (void)release(MfIface::VideoDisplayControl, static_cast<GuestAddr>(rd_ptr(o)));
        (void)release(MfIface::GetService, gs);
    }
    (void)release(MfIface::VideoPresenter, p);
    put_row("MFCreateVideoPresenter(IUnknown device)",
            call(evr, "MFCreateVideoPresenter", {0, put_guid(kIidUnknown), put_guid(ms::IID_IMFVideoPresenter), out_ptr()}));
    put_row("MFCreateVideoMixerAndPresenter(NULL, NULL)",
            call(evr, "MFCreateVideoMixerAndPresenter",
                 {0, 0, put_guid(ms::IID_IMFTransform), 0, put_guid(ms::IID_IMFVideoPresenter), 0}));
    auto pair_row = [&](const std::string& name, const MfGuid& riid_presenter) {
        const GuestAddr om = out_ptr(), op = out_ptr();
        const u32 h2 = call(evr, "MFCreateVideoMixerAndPresenter",
                            {0, 0, put_guid(ms::IID_IMFTransform), om, put_guid(riid_presenter), op});
        const GuestAddr mm = static_cast<GuestAddr>(rd_ptr(om)), pp = static_cast<GuestAddr>(rd_ptr(op));
        put_rowt(name, h2, std::string("mixer ") + (mm ? "set" : "NULL") + " presenter " + (pp ? "set" : "NULL"));
        if (mm) (void)release(MfIface::Transform, mm);
        if (pp) (void)release(MfIface::VideoPresenter, pp);
    };
    pair_row("MFCreateVideoMixerAndPresenter", ms::IID_IMFVideoPresenter);
    pair_row("MFCreateVideoMixerAndPresenter(presenter as IMFTransform)", ms::IID_IMFTransform);

    std::vector<std::string> want = rec.section("EVR plugins");
    ASSERT_GE(want.size(), got.size());
    want.resize(got.size());
    for (usize i = 0; i < want.size(); ++i) EXPECT_EQ(got[i], want[i]) << "row " << i;
}

TEST_P(EvrPlugins, MixerTypesAsRecorded) {
    const GuestAddr t = new_mixer();
    const GuestAddr m9 = new_manager();
    ASSERT_EQ(x(t, kMessage, {kSetD3DManager, m9}), S_OK_HR);
    // "type steps": the base type c00d36b4, with ALL_SAMPLES_INDEPENDENT S_OK.
    EXPECT_EQ(x(t, kSetIn, {0, make_type(mfguid::MFVideoFormat_NV12, 176, 144, false), 1}), 0xc00d36b4u);
    const GuestAddr nv12 = make_type(mfguid::MFVideoFormat_NV12, 176, 144, true);
    EXPECT_EQ(x(t, kSetIn, {0, nv12, 1}), S_OK_HR);
    EXPECT_EQ(x(t, kOutAvail, {0, 0, out_ptr()}), 0xc00d6d60u);  // TEST_ONLY sets nothing
    EXPECT_EQ(x(t, kSetIn, {0, nv12, 0}), S_OK_HR);
    // "mixer output types MFVideoFormat_RGB32(176x144),MFVideoFormat_NV12,
    // MFVideoFormat_YUY2,base-tag-35,[4]c00d36b9".
    const u32 want[4] = {22, kFourccNV12, 0x32595559u, 35};
    for (u32 i = 0; i < 4; ++i) {
        const GuestAddr o = out_ptr();
        ASSERT_EQ(x(t, kOutAvail, {0, i, o}), S_OK_HR) << i;
        const GuestAddr ty = static_cast<GuestAddr>(rd_ptr(o));
        const auto items = mgr.table().find_as<MfAttributeObject>(ty)->attrs.items();
        EXPECT_EQ(mfconv::get_guid(items, mfguid::MF_MT_SUBTYPE)->data1, want[i]) << i;
        if (i == 0) EXPECT_EQ(*mfconv::get_u64(items, mfguid::MF_MT_FRAME_SIZE), (u64{176} << 32) | 144);
        (void)release(MfIface::MediaType, ty);
    }
    EXPECT_EQ(x(t, kOutAvail, {0, 4, out_ptr()}), 0xc00d36b9u);
    EXPECT_EQ(x(t, kMessage, {kBeginStreaming, 0}), S_OK_HR);
    // A substream needs the reference type first; it takes one after.
    const GuestAddr ids = alloc(4);
    ASSERT_TRUE(memory.write_u32(ids, 3).is_ok());
    ASSERT_EQ(x(t, kAdd, {1, ids}), S_OK_HR);
    const GuestAddr cnt = out_ptr(), oc = out_ptr();
    ASSERT_EQ(x(t, kCount, {cnt, oc}), S_OK_HR);
    EXPECT_EQ(rd32(cnt), 2u);
    EXPECT_EQ(x(t, kAdd, {1, ids}), 0x80070057u);  // the id exists
    EXPECT_EQ(x(t, kSetIn, {3, nv12, 0}), S_OK_HR);
    EXPECT_EQ(x(t, kSetIn, {7, nv12, 0}), 0xc00d36b3u);
    (void)release(MfIface::Transform, t);
    (void)release(MfIface::D3D9DeviceManager, m9);
}

// The color converter writing into a Direct3D 9 surface sample (the EVR's
// allocator hands such samples to whatever transform sits before the
// renderer): the surface's size is known only once it is locked
// (MftOutputTarget::lock_surface), so the picture is laid out at the
// locked pitch. A surface whose size is not the output type's is refused
// as a short buffer is (recorded "16-byte buffer out -> 80070057").
TEST_P(EvrPlugins, ColorConverterWritesD3D9SurfaceSamples) {
    register_builtin_converters(mgr);
    const auto f = mgr.transforms().host_class(mft::CLSID_CColorConvertDMO);
    ASSERT_TRUE(f.has_value());
    const GuestAddr to = out_ptr();
    ASSERT_EQ((*f)(marshaler, mft::IID_IMFTransform, to), S_OK_HR);
    const GuestAddr t = static_cast<GuestAddr>(rd_ptr(to));
    constexpr u32 W = 16, H = 8;
    ASSERT_EQ(x(t, kSetIn, {0, make_type(mfguid::MFVideoFormat_NV12, W, H, true), 0}), S_OK_HR);
    ASSERT_EQ(x(t, kSetOut, {0, make_type(mfguid::MFVideoFormat_RGB32, W, H, true), 0}), S_OK_HR);
    // A system-memory NV12 picture: the top half white (Y 235), the bottom black (Y 16).
    auto input = [&] {
        const GuestAddr so = out_ptr(), bo = out_ptr();
        EXPECT_EQ(mgr.samples().create(marshaler, so), S_OK_HR);
        const GuestAddr s = static_cast<GuestAddr>(rd_ptr(so));
        EXPECT_EQ(mgr.buffers().create_memory(marshaler, W * H * 3 / 2, bo), S_OK_HR);
        const GuestAddr b = static_cast<GuestAddr>(rd_ptr(bo));
        std::vector<u8> px(W * H * 3 / 2, 128);
        for (u32 y = 0; y < H; ++y)
            for (u32 c = 0; c < W; ++c) px[y * W + c] = y < H / 2 ? 235 : 16;
        const GuestAddr data = out_ptr();
        EXPECT_EQ(hr(MfIface::MediaBuffer, b, 3, {data, 0, 0}), S_OK_HR);  // Lock
        EXPECT_TRUE(memory.write_bytes(static_cast<GuestAddr>(rd_ptr(data)), px.data(), px.size()).is_ok());
        EXPECT_EQ(hr(MfIface::MediaBuffer, b, 4, {}), S_OK_HR);           // Unlock
        EXPECT_EQ(hr(MfIface::MediaBuffer, b, 6, {W * H * 3 / 2}), S_OK_HR);  // SetCurrentLength
        EXPECT_EQ(hr(MfIface::Sample, s, 42, {b}), S_OK_HR);                 // AddBuffer
        (void)release(MfIface::MediaBuffer, b);
        return s;
    };
    constexpr i32 kOutPitch = W * 4 + 32;
    const GuestAddr outs = make_surface(W, H, kD3dfmtX8R8G8B8, kOutPitch, kOutPitch * H);
    const GuestAddr s_in = input();
    ASSERT_EQ(x(t, kInput, {0, s_in, 0}), S_OK_HR);
    const GuestAddr s_out = surface_sample(outs, 0);
    ASSERT_EQ(process_output(t, s_out), S_OK_HR);
    EXPECT_EQ(surfaces[outs].locks, 0u);
    const auto o = read_bytes(surfaces[outs].bits, kOutPitch * H);
    for (u32 y : {0u, H - 1}) {
        const u8* p = o.data() + y * kOutPitch + 4 * 3;
        const int want = y < H / 2 ? 255 : 0;
        for (int ch = 0; ch < 3; ++ch) EXPECT_LE(std::abs(p[ch] - want), 2) << "y " << y << " ch " << ch;
    }
    // The padding past each row stays as it was.
    EXPECT_EQ(o[W * 4], 0u);
    // A surface of another size: refused, the input stays held.
    const GuestAddr small = make_surface(W / 2, H / 2, kD3dfmtX8R8G8B8, kOutPitch, kOutPitch * H);
    ASSERT_EQ(x(t, kInput, {0, s_in, 0}), S_OK_HR);
    const GuestAddr s_small = surface_sample(small, 0);
    EXPECT_EQ(process_output(t, s_small), 0x80070057u);
    EXPECT_EQ(surfaces[small].locks, 0u);
    EXPECT_EQ(process_output(t, s_out), S_OK_HR);
    (void)release(MfIface::Sample, s_small);
    (void)release(MfIface::Sample, s_in);
    (void)release(MfIface::Sample, s_out);
    (void)release(MfIface::Transform, t);
}

TEST_P(EvrPlugins, MixerMixesD3D9SurfaceSamples) {
    const GuestAddr t = new_mixer();
    const GuestAddr m9 = new_manager();
    ASSERT_EQ(x(t, kMessage, {kSetD3DManager, m9}), S_OK_HR);
    constexpr u32 W = 16, H = 8;
    ASSERT_EQ(x(t, kSetIn, {0, make_type(mfguid::MFVideoFormat_NV12, W, H, true), 0}), S_OK_HR);
    ASSERT_EQ(x(t, kSetOut, {0, make_type(mfguid::MFVideoFormat_RGB32, W, H, true), 0}), S_OK_HR);
    // An NV12 surface: the top half white (Y 235), the bottom black (Y 16).
    constexpr i32 kInPitch = 32;
    const GuestAddr in = make_surface(W, H, kFourccNV12, kInPitch, kInPitch * H * 3 / 2);
    std::vector<u8> px(kInPitch * H * 3 / 2, 128);
    for (u32 y = 0; y < H; ++y)
        for (u32 c = 0; c < W; ++c) px[y * kInPitch + c] = y < H / 2 ? 235 : 16;
    ASSERT_TRUE(memory.write_bytes(surfaces[in].bits, px.data(), px.size()).is_ok());
    constexpr i32 kOutPitch = W * 4 + 16;
    const GuestAddr outs = make_surface(W, H, kD3dfmtX8R8G8B8, kOutPitch, kOutPitch * H);

    // System memory: a 1D buffer E_NOINTERFACE (recorded "ProcessInput(0) 80004002").
    {
        const GuestAddr so = out_ptr(), bo = out_ptr();
        ASSERT_EQ(mgr.samples().create(marshaler, so), S_OK_HR);
        const GuestAddr s = static_cast<GuestAddr>(rd_ptr(so));
        ASSERT_EQ(mgr.buffers().create_memory(marshaler, 256, bo), S_OK_HR);
        ASSERT_EQ(hr(MfIface::Sample, s, 42, {rd_ptr(bo)}), S_OK_HR);
        EXPECT_EQ(x(t, kInput, {0, s, 0}), 0x80004002u);
        (void)release(MfIface::MediaBuffer, static_cast<GuestAddr>(rd_ptr(bo)));
        (void)release(MfIface::Sample, s);
    }
    const GuestAddr status = out_ptr();
    ASSERT_EQ(x(t, kInStatus, {0, status}), S_OK_HR);
    EXPECT_EQ(rd32(status), 1u);
    const GuestAddr s_in = surface_sample(in, 333333);
    ASSERT_EQ(x(t, kInput, {0, s_in, 0}), S_OK_HR);
    ASSERT_EQ(x(t, kInStatus, {0, status}), S_OK_HR);
    EXPECT_EQ(rd32(status), 0u);                              // one held
    EXPECT_EQ(x(t, kInput, {0, s_in, 0}), 0xc00d36b5u);       // MF_E_NOTACCEPTING
    const GuestAddr s_out = surface_sample(outs, 0);
    ASSERT_EQ(process_output(t, s_out), S_OK_HR);
    EXPECT_EQ(process_output(t, s_out), 0xc00d6d72u);  // "ProcessOutput(1) c00d6d72"
    EXPECT_EQ(surfaces[in].locks, 0u);
    EXPECT_EQ(surfaces[outs].locks, 0u);
    // The picture landed in the output surface (B, G, R, X rows at its pitch).
    const auto o = read_bytes(surfaces[outs].bits, kOutPitch * H);
    for (u32 y : {0u, H - 1}) {
        const u8* p = o.data() + y * kOutPitch + 4 * 3;
        const int want = y < H / 2 ? 255 : 0;
        for (int ch = 0; ch < 3; ++ch) EXPECT_LE(std::abs(p[ch] - want), 2) << "y " << y << " ch " << ch;
    }
    // The output sample carries the input's time.
    const GuestAddr tm = alloc(8);
    ASSERT_EQ(hr(MfIface::Sample, s_out, 35, {tm}), S_OK_HR);
    EXPECT_EQ(rd64(tm), 333333u);
    // A flush drops a held sample.
    ASSERT_EQ(x(t, kInput, {0, s_in, 0}), S_OK_HR);
    ASSERT_EQ(x(t, kMessage, {kFlush, 0}), S_OK_HR);
    EXPECT_EQ(process_output(t, s_out), 0xc00d6d72u);
    (void)release(MfIface::Sample, s_in);
    (void)release(MfIface::Sample, s_out);
    (void)release(MfIface::Transform, t);
    (void)release(MfIface::D3D9DeviceManager, m9);
}

TEST_P(EvrPlugins, PresenterWithoutDisplayAsRecorded) {
    // == Sink identity (no display device): "MFCreateVideoPresenter(NULL,
    // IDirect3DDevice9, IMFVideoPresenter) -> 80070057".
    mgr.runtime().services.display_size = nullptr;
    const GuestAddr out = out_ptr();
    EXPECT_EQ(call(evr, "MFCreateVideoPresenter", {0, put_guid(kIidD3D9Device), put_guid(ms::IID_IMFVideoPresenter), out}),
              rec.row("MFCreateVideoPresenter(NULL, IDirect3DDevice9, IMFVideoPresenter)", "Sink identity").hr);
    EXPECT_EQ(rd_ptr(out), 0u);
}

TEST_P(EvrPlugins, PresenterDrivesMixerIntoWindow) {
    install_d3d9();
    const GuestAddr p = new_presenter();
    const GuestAddr t = new_mixer();
    // The mixer takes the presenter's device manager (the EVR hands it over
    // MR_VIDEO_ACCELERATION_SERVICE), which holds the presenter's device.
    auto [qh, m9] = qi(MfIface::VideoPresenter, p, ms::IID_IDirect3DDeviceManager9);
    ASSERT_EQ(qh, S_OK_HR);
    EXPECT_EQ(devices_made, 1u);
    ASSERT_EQ(x(t, kMessage, {kSetD3DManager, m9}), S_OK_HR);
    constexpr u32 W = 16, H = 8;
    ASSERT_EQ(x(t, kSetIn, {0, make_type(mfguid::MFVideoFormat_NV12, W, H, true), 0}), S_OK_HR);

    // PROCESSINPUTNOTIFY / INVALIDATEMEDIATYPE before a mixer: nothing to drive.
    const GuestAddr sink = make_fake();
    std::vector<u64> notified;
    fake(sink).slots[3] = [&notified](Marshaler&, const u64* a, usize) -> u32 {
        notified.push_back(a[1]);
        notified.push_back(a[2]);
        return S_OK_HR;
    };
    const GuestAddr lk = make_lookup(t, sink);
    auto [lh, tslc] = qi(MfIface::VideoPresenter, p, ms::IID_IMFTopologyServiceLookupClient);
    ASSERT_EQ(lh, S_OK_HR);
    ASSERT_EQ(hr(MfIface::TopologyServiceLookupClient, tslc, 3, {lk}), S_OK_HR);
    // Learn's three lookups: the clock (optional), the mixer, the event sink.
    ASSERT_EQ(lookups.size(), 3u);
    EXPECT_EQ(lookups[0], ms::IID_IMFClock);
    EXPECT_EQ(lookups[1], ms::IID_IMFTransform);
    EXPECT_EQ(lookups[2], ms::IID_IMediaEventSink);
    // InitServicePointers already negotiated (the mixer has an input type):
    // RGB32 at the input's size (recorded "mixer SetOutputType 00000000").
    const GuestAddr cur = out_ptr();
    ASSERT_EQ(vp(p, 9, {cur}), S_OK_HR);
    {
        const auto items = mgr.table().find_as<MfAttributeObject>(static_cast<GuestAddr>(rd_ptr(cur)))->attrs.items();
        EXPECT_EQ(*mfconv::get_guid(items, mfguid::MF_MT_SUBTYPE), mfguid::MFVideoFormat_RGB32);
        EXPECT_EQ(*mfconv::get_u64(items, mfguid::MF_MT_FRAME_SIZE), (u64{W} << 32) | H);
        (void)release(MfIface::VideoMediaType, static_cast<GuestAddr>(rd_ptr(cur)));
    }
    const GuestAddr oc = out_ptr();
    ASSERT_EQ(x(t, kOutCur, {0, oc}), S_OK_HR);
    (void)release(MfIface::MediaType, static_cast<GuestAddr>(rd_ptr(oc)));
    // INVALIDATEMEDIATYPE negotiates again.
    EXPECT_EQ(vp(p, 8, {1, 0}), S_OK_HR);
    ASSERT_NE(last_target, 0u);
    EXPECT_EQ(surfaces[last_target].w, W);
    EXPECT_EQ(surfaces[last_target].h, H);

    auto [dh, dc] = qi(MfIface::VideoPresenter, p, ms::IID_IMFVideoDisplayControl);
    ASSERT_EQ(dh, S_OK_HR);
    ASSERT_EQ(hr(MfIface::VideoDisplayControl, dc, 9, {kWindow}), S_OK_HR);
    ASSERT_EQ(on_clock_start(p), S_OK_HR);
    ASSERT_EQ(vp(p, 8, {3, 0}), S_OK_HR);  // BEGINSTREAMING

    // One NV12 surface sample in: top half white, bottom black.
    constexpr i32 kInPitch = 32;
    const GuestAddr in = make_surface(W, H, kFourccNV12, kInPitch, kInPitch * H * 3 / 2);
    std::vector<u8> px(kInPitch * H * 3 / 2, 128);
    for (u32 y = 0; y < H; ++y)
        for (u32 c = 0; c < W; ++c) px[y * kInPitch + c] = y < H / 2 ? 235 : 16;
    ASSERT_TRUE(memory.write_bytes(surfaces[in].bits, px.data(), px.size()).is_ok());
    const GuestAddr s_in = surface_sample(in, 333333);
    ASSERT_EQ(x(t, kInput, {0, s_in, 0}), S_OK_HR);
    const u32 before = presents;
    // PROCESSINPUTNOTIFY: ProcessOutput until NEED_MORE_INPUT, then shown.
    ASSERT_EQ(vp(p, 8, {2, 0}), S_OK_HR);
    EXPECT_EQ(presents, before + 1);
    EXPECT_EQ(last_hwnd, kWindow);
    ASSERT_EQ(last_w, 32);
    ASSERT_EQ(last_h, 16);
    for (i32 y : {2, 13}) {
        const u8* q = last.data() + (static_cast<usize>(y) * 32 + 8) * 4;
        const int want = y < 8 ? 255 : 0;
        for (int ch = 0; ch < 3; ++ch) EXPECT_LE(std::abs(q[ch] - want), 2) << "y " << y << " ch " << ch;
    }
    EXPECT_EQ(surfaces[last_target].locks, 0u);
    EXPECT_EQ(surfaces[in].locks, 0u);
    // The mixer is drained; the frame's time is GetCurrentImage's.
    const GuestAddr status = out_ptr();
    ASSERT_EQ(x(t, kInStatus, {0, status}), S_OK_HR);
    EXPECT_EQ(rd32(status), 1u);
    // END OF STREAM: IMediaEventSink::Notify(EC_COMPLETE, S_OK, 0).
    ASSERT_EQ(vp(p, 8, {5, 0}), S_OK_HR);
    ASSERT_EQ(notified.size(), 2u);
    EXPECT_EQ(notified[0], 1u);
    EXPECT_EQ(notified[1], 0u);
    // A running clock refuses InitServicePointers (Learn).
    EXPECT_EQ(hr(MfIface::TopologyServiceLookupClient, tslc, 3, {lk}), 0xc00d36b2u);
    ASSERT_EQ(hr(MfIface::TopologyServiceLookupClient, tslc, 4), S_OK_HR);
    // Without a mixer the messages are not routed to one.
    (void)release(MfIface::Sample, s_in);
    (void)release(MfIface::VideoDisplayControl, dc);
    (void)release(MfIface::TopologyServiceLookupClient, tslc);
    (void)release(MfIface::D3D9DeviceManager, m9);
    (void)release(MfIface::Transform, t);
    (void)release(MfIface::VideoPresenter, p);
}

/// Learn "How to Write an EVR Presenter", Frame Stepping: MFVP_MESSAGE_STEP
/// (the lower DWORD of ulParam frames) drops N - 1 frames and presents the
/// Nth, then IMediaEventSink::Notify(EC_STEP_COMPLETE, FALSE, 0), with
/// EC_SCRUB_TIME (the frame's time, low / high DWORD) first when the rate is
/// 0; after it frames wait in the mixer until MFVP_MESSAGE_CANCELSTEP. A step
/// sent with the clock stopped waits for OnClockStart; OnClockStop cancels.
TEST_P(EvrPlugins, PresenterFrameStepsAsLearn) {
    install_d3d9();
    const GuestAddr p = new_presenter();
    const GuestAddr t = new_mixer();
    auto [qh, m9] = qi(MfIface::VideoPresenter, p, ms::IID_IDirect3DDeviceManager9);
    ASSERT_EQ(qh, S_OK_HR);
    ASSERT_EQ(x(t, kMessage, {kSetD3DManager, m9}), S_OK_HR);
    constexpr u32 W = 16, H = 8;
    ASSERT_EQ(x(t, kSetIn, {0, make_type(mfguid::MFVideoFormat_NV12, W, H, true), 0}), S_OK_HR);
    const GuestAddr sink = make_fake();
    std::vector<std::pair<u64, u64>> ev;  // (code, param1) per Notify
    std::vector<u64> ev2;
    fake(sink).slots[3] = [&ev, &ev2](Marshaler&, const u64* a, usize) -> u32 {
        ev.emplace_back(a[1], a[2]);
        ev2.push_back(a[3]);
        return S_OK_HR;
    };
    const GuestAddr lk = make_lookup(t, sink);
    auto [lh, tslc] = qi(MfIface::VideoPresenter, p, ms::IID_IMFTopologyServiceLookupClient);
    ASSERT_EQ(lh, S_OK_HR);
    ASSERT_EQ(hr(MfIface::TopologyServiceLookupClient, tslc, 3, {lk}), S_OK_HR);
    auto [dh, dc] = qi(MfIface::VideoPresenter, p, ms::IID_IMFVideoDisplayControl);
    ASSERT_EQ(dh, S_OK_HR);
    ASSERT_EQ(hr(MfIface::VideoDisplayControl, dc, 9, {kWindow}), S_OK_HR);
    constexpr i32 kInPitch = 32;
    const GuestAddr in = make_surface(W, H, kFourccNV12, kInPitch, kInPitch * H * 3 / 2);
    std::vector<GuestAddr> samples;
    auto feed = [&](i64 time) {
        const GuestAddr s_in = surface_sample(in, time);
        samples.push_back(s_in);
        return x(t, kInput, {0, s_in, 0});
    };
    auto notify = [&] { return vp(p, 8, {2, 0}); };  // PROCESSINPUTNOTIFY
    auto set_rate = [&](float r) {
        u32 bits = 0;
        std::memcpy(&bits, &r, 4);
        cpu.sse.xmm[2].u32_[0] = bits;
        return vp(p, 7, is64 ? std::vector<u64>{0, bits} : std::vector<u64>{0, 0, bits});
    };
    constexpr u64 kStepComplete = 0x24, kScrubTime = 0x23;  // evcode.h EC_STEP_COMPLETE, EC_SCRUB_TIME

    // STEP(2) with the clock stopped waits for the clock.
    EXPECT_EQ(vp(p, 8, {6, 2}), S_OK_HR);  // MFVP_MESSAGE_STEP (6)
    ASSERT_EQ(on_clock_start(p), S_OK_HR);
    ASSERT_EQ(vp(p, 8, {3, 0}), S_OK_HR);  // BEGINSTREAMING
    const u32 base = presents;
    ASSERT_EQ(feed(333333), S_OK_HR);
    ASSERT_EQ(notify(), S_OK_HR);
    EXPECT_EQ(presents, base);  // frame 1 of 2: dropped
    EXPECT_TRUE(ev.empty());
    ASSERT_EQ(feed(666666), S_OK_HR);
    ASSERT_EQ(notify(), S_OK_HR);
    EXPECT_EQ(presents, base + 1);  // frame 2: presented, step complete
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_EQ(ev[0].first, kStepComplete);
    EXPECT_EQ(ev[0].second, 0u);
    EXPECT_EQ(ev2[0], 0u);
    // After the step the frames wait in the mixer.
    ASSERT_EQ(feed(1000000), S_OK_HR);
    ASSERT_EQ(notify(), S_OK_HR);
    EXPECT_EQ(presents, base + 1);
    const GuestAddr status = out_ptr();
    ASSERT_EQ(x(t, kInStatus, {0, status}), S_OK_HR);
    EXPECT_EQ(rd32(status), 0u);  // still holding the sample
    // CANCELSTEP: back to normal presentation, no event.
    EXPECT_EQ(vp(p, 8, {7, 0}), S_OK_HR);
    EXPECT_EQ(presents, base + 2);
    EXPECT_EQ(ev.size(), 1u);

    // Scrubbing (rate 0): EC_SCRUB_TIME with the frame's time, then EC_STEP_COMPLETE.
    ASSERT_EQ(set_rate(0.0f), S_OK_HR);
    EXPECT_EQ(vp(p, 8, {6, 1}), S_OK_HR);
    constexpr i64 kT = 0x123456789ll;
    ASSERT_EQ(feed(kT), S_OK_HR);
    ASSERT_EQ(notify(), S_OK_HR);
    EXPECT_EQ(presents, base + 3);
    ASSERT_EQ(ev.size(), 3u);
    EXPECT_EQ(ev[1].first, kScrubTime);
    EXPECT_EQ(ev[1].second, static_cast<u64>(kT) & 0xFFFFFFFFull);
    EXPECT_EQ(ev2[1], static_cast<u64>(kT) >> 32);
    EXPECT_EQ(ev[2].first, kStepComplete);
    // OnClockStop cancels a step: a later start presents normally.
    ASSERT_EQ(set_rate(1.0f), S_OK_HR);
    EXPECT_EQ(vp(p, 8, {6, 3}), S_OK_HR);  // pending (frames held after the last step)
    ASSERT_EQ(vp(p, 4, is64 ? std::vector<u64>{0} : std::vector<u64>{0, 0}), S_OK_HR);  // OnClockStop
    ASSERT_EQ(on_clock_start(p), S_OK_HR);
    ASSERT_EQ(feed(2000000), S_OK_HR);
    ASSERT_EQ(notify(), S_OK_HR);
    EXPECT_EQ(presents, base + 4);
    EXPECT_EQ(ev.size(), 3u);

    for (GuestAddr s_in : samples) (void)release(MfIface::Sample, s_in);
    (void)vp(p, 4, is64 ? std::vector<u64>{0} : std::vector<u64>{0, 0});
    (void)hr(MfIface::TopologyServiceLookupClient, tslc, 4);
    (void)release(MfIface::VideoDisplayControl, dc);
    (void)release(MfIface::TopologyServiceLookupClient, tslc);
    (void)release(MfIface::D3D9DeviceManager, m9);
    (void)release(MfIface::Transform, t);
    (void)release(MfIface::VideoPresenter, p);
}

TEST_P(EvrPlugins, PresenterRefusesMixerOnAnotherDevice) {
    install_d3d9();
    const GuestAddr p = new_presenter();
    // A mixer whose IMFVideoDeviceID is not IID_IDirect3DDevice9.
    const GuestAddr mixer = make_fake({ms::IID_IMFTransform, ms::IID_IMFVideoDeviceID});
    fake(mixer).refs = 1;
    fake(mixer).slots[3] = [](Marshaler& m, const u64* a, usize) -> u32 {
        return MfAttributeStore::write_guid(m, static_cast<GuestAddr>(a[1]), kIidUnknown) ? S_OK_HR : E_POINTER_HR;
    };
    const GuestAddr sink = make_fake();
    const GuestAddr lk = make_lookup(mixer, sink);
    auto [lh, tslc] = qi(MfIface::VideoPresenter, p, ms::IID_IMFTopologyServiceLookupClient);
    ASSERT_EQ(lh, S_OK_HR);
    // Learn "Configuring the Mixer": MF_E_INVALIDREQUEST.
    EXPECT_EQ(hr(MfIface::TopologyServiceLookupClient, tslc, 3, {lk}), 0xc00d36b2u);
    EXPECT_EQ(fake(mixer).refs, 1u);  // the looked-up reference was dropped
    // No type yet: PROCESSINPUTNOTIFY has no mixer to drive.
    (void)release(MfIface::TopologyServiceLookupClient, tslc);
    (void)release(MfIface::VideoPresenter, p);
}

// The EVR's IMFTopologyServiceLookup replays every
// LookupService row the probe presenter (under the default mixer) and the
// probe mixer (under the default presenter) logged: "plugins presenter
// initialize call: LookupService(...)" (no clock), "plugins presenter set
// clock call: LookupService(...)" (clock set), "plugins mixer initialize
// call: LookupService(...)" and "plugins mixer set clock call: ..." (the
// mixer never gets the clock). Outside open() / close() (Learn: only inside
// InitServicePointers) MF_E_NOTACCEPTING.
TEST_P(EvrPlugins, ServiceLookupRowsReplay) {
    std::shared_ptr<EvrServiceLookup> obj;
    const GuestAddr lk = EvrServiceLookup::create(mgr, marshaler, obj);
    ASSERT_NE(lk, 0u);
    const GuestAddr mixer = new_mixer();
    const GuestAddr presenter = new_presenter();
    const GuestAddr events = make_fake({ms::IID_IMediaEventSink});
    const GuestAddr clock = make_fake({ms::IID_IMFClock, ms::IID_IMFTimer, ms::IID_IMFPresentationClock});
    struct L {
        u32 type, index;
        MfGuid svc;
        const char* svc_name;
        MfGuid iid;
        const char* iid_name;
        u32 n;
    };
    const L presenter_calls[] = {
        {5, 0, ms::MR_VIDEO_RENDER_SERVICE, "MR_VIDEO_RENDER_SERVICE", ms::IID_IMFClock, "IID_IMFClock", 1},
        {5, 0, ms::MR_VIDEO_MIXER_SERVICE, "MR_VIDEO_MIXER_SERVICE", ms::IID_IMFTransform, "IID_IMFTransform", 1},
        {5, 0, ms::MR_VIDEO_RENDER_SERVICE, "MR_VIDEO_RENDER_SERVICE", ms::IID_IMediaEventSink, "IID_IMediaEventSink", 1},
        {5, 0, ms::MR_VIDEO_RENDER_SERVICE, "MR_VIDEO_RENDER_SERVICE", ms::IID_IMFTransform, "IID_IMFTransform", 1},
        {5, 1, ms::MR_VIDEO_MIXER_SERVICE, "MR_VIDEO_MIXER_SERVICE", ms::IID_IMFTransform, "IID_IMFTransform", 1},
        {4, 0, ms::MR_VIDEO_MIXER_SERVICE, "MR_VIDEO_MIXER_SERVICE", ms::IID_IMFTransform, "IID_IMFTransform", 1},
        {5, 0, ms::MR_VIDEO_RENDER_SERVICE, "MR_VIDEO_RENDER_SERVICE", ms::IID_IMFVideoRenderer, "IID_IMFVideoRenderer", 1},
        {5, 0, ms::MR_VIDEO_RENDER_SERVICE, "MR_VIDEO_RENDER_SERVICE", ms::IID_IMFMediaSink, "IID_IMFMediaSink", 1},
        {5, 0, ms::MR_VIDEO_ACCELERATION_SERVICE, "MR_VIDEO_ACCELERATION_SERVICE", ms::IID_IDirect3DDeviceManager9,
         "IID_IDirect3DDeviceManager9", 1},
        {5, 0, ms::MR_VIDEO_RENDER_SERVICE, "MR_VIDEO_RENDER_SERVICE", ms::IID_IMFClock, "IID_IMFClock", 0},
    };
    const L mixer_calls[] = {
        {5, 0, ms::MR_VIDEO_RENDER_SERVICE, "MR_VIDEO_RENDER_SERVICE", ms::IID_IMediaEventSink, "IID_IMediaEventSink", 1},
        {5, 0, ms::MR_VIDEO_RENDER_SERVICE, "MR_VIDEO_RENDER_SERVICE", ms::IID_IMFVideoPresenter, "IID_IMFVideoPresenter", 1},
        {5, 0, ms::MR_VIDEO_ACCELERATION_SERVICE, "MR_VIDEO_ACCELERATION_SERVICE", ms::IID_IDirect3DDeviceManager9,
         "IID_IDirect3DDeviceManager9", 1},
        {5, 0, ms::MR_VIDEO_RENDER_SERVICE, "MR_VIDEO_RENDER_SERVICE", ms::IID_IMFClock, "IID_IMFClock", 1},
    };
    auto run = [&](const std::string& prefix, const L* calls, usize count) {
        std::vector<std::string> out;
        for (usize i = 0; i < count; ++i) {
            const L& c = calls[i];
            const GuestAddr objs = alloc(16), pn = alloc(4);
            (void)marshaler.write_ptr(objs, 0x1234);
            (void)marshaler.write_u32(pn, c.n);
            const u32 h = hr(MfIface::TopologyServiceLookup, lk, 3, {c.type, c.index, put_guid(c.svc), put_guid(c.iid), objs, pn});
            const GuestAddr got_obj = static_cast<GuestAddr>(rd_ptr(objs));
            if (h == S_OK_HR) EXPECT_NE(got_obj, 0u) << c.iid_name;
            else if (c.n) EXPECT_EQ(got_obj, 0u) << c.iid_name << ": every member NULL on failure";
            if (h == S_OK_HR && got_obj) (void)mgr.runtime().release(marshaler, got_obj);
            char b[256];
            std::snprintf(b, sizeof b, "%sLookupService(%s,%u,%s,%s) %08x n=%u", prefix.c_str(), c.type == 5 ? "GLOBAL" : "ALL",
                          c.index, c.svc_name, c.iid_name, h, rd32(pn));
            out.push_back(b);
        }
        return out;
    };
    auto recorded = [&](const std::string& prefix) {
        std::vector<std::string> v;
        for (const auto& l : rec.section("EVR plugins"))
            if (l.rfind(prefix + "LookupService(", 0) == 0) v.push_back(l);
        return v;
    };
    // Closed: MF_E_NOTACCEPTING.
    {
        const GuestAddr objs = alloc(16), pn = alloc(4);
        (void)marshaler.write_u32(pn, 1);
        EXPECT_EQ(hr(MfIface::TopologyServiceLookup, lk, 3,
                     {5, 0, put_guid(ms::MR_VIDEO_RENDER_SERVICE), put_guid(ms::IID_IMediaEventSink), objs, pn}),
                  ms::kMF_E_NOTACCEPTING);
    }
    using Caller = EvrServiceLookup::Caller;
    const struct {
        std::string prefix;
        Caller caller;
        bool clocked;
        const L* calls;
        usize count;
    } phases[] = {
        {"plugins presenter initialize call: ", Caller::Presenter, false, presenter_calls, std::size(presenter_calls)},
        {"plugins presenter set clock call: ", Caller::Presenter, true, presenter_calls, std::size(presenter_calls)},
        {"plugins mixer initialize call: ", Caller::Mixer, false, mixer_calls, std::size(mixer_calls)},
        {"plugins mixer set clock call: ", Caller::Mixer, true, mixer_calls, std::size(mixer_calls)},
    };
    for (const auto& ph : phases) {
        const auto want = recorded(ph.prefix);
        ASSERT_EQ(want.size(), ph.count) << ph.prefix;
        obj->open(ph.caller, {mixer, presenter, events, ph.clocked ? clock : 0u});
        EXPECT_EQ(run(ph.prefix, ph.calls, ph.count), want) << ph.prefix;
        obj->close();
    }
    // NULL array / count (not recorded): E_POINTER.
    obj->open(Caller::Presenter, {mixer, presenter, events, 0});
    const GuestAddr pn = alloc(4);
    (void)marshaler.write_u32(pn, 1);
    EXPECT_EQ(hr(MfIface::TopologyServiceLookup, lk, 3,
                 {5, 0, put_guid(ms::MR_VIDEO_RENDER_SERVICE), put_guid(ms::IID_IMediaEventSink), 0, pn}),
              0x80004003u);
    obj->close();
    (void)mgr.runtime().release(marshaler, lk);
    (void)mgr.runtime().release(marshaler, mixer);
    (void)mgr.runtime().release(marshaler, presenter);
}

// The EVR's IMediaEventSink replays == EVR event sink's
// Notify rows (what the EVR raises for each code a presenter sends): the
// events on the media sink's and the reference stream's queues and the
// presenter's renegotiation after EC_DISPLAY_CHANGED. The probe presenter's
// own calls ("call: mixer ...") are its negotiation, not the EVR's.
std::string guid_text(const MfGuid& g) {
    if (g == MfGuid{}) return "GUID_NULL";
    if (g == ms::MF_EVENT_SCRUBSAMPLE_TIME) return "MF_EVENT_SCRUBSAMPLE_TIME";
    char b[48];
    std::snprintf(b, sizeof b, "{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", g.data1, g.data2, g.data3, g.data4[0],
                  g.data4[1], g.data4[2], g.data4[3], g.data4[4], g.data4[5], g.data4[6], g.data4[7]);
    return b;
}
/// es_events' text of one event (mf_m6_renderer_sections.c): type(status
/// [vt value])[ext=... attributes]; requests as "MEStreamSinkRequestSample+".
std::string describe_event(const MfMediaEventObject& e) {
    static const std::map<u32, std::string> names = {
        {ms::kMEQualityNotify, "MEQualityNotify"}, {ms::kMEError, "MEError"},
        {ms::kMEStreamSinkDeviceChanged, "MEStreamSinkDeviceChanged"},
        {ms::kMEStreamSinkScrubSampleComplete, "MEStreamSinkScrubSampleComplete"},
        {ms::kMEStreamSinkStarted, "MEStreamSinkStarted"}, {ms::kMEStreamSinkStopped, "MEStreamSinkStopped"},
        {ms::kMEStreamSinkPaused, "MEStreamSinkPaused"}, {ms::kMEStreamSinkMarker, "MEStreamSinkMarker"}};
    if (e.type() == ms::kMEStreamSinkRequestSample) return "MEStreamSinkRequestSample+";
    const auto& v = e.value();
    char b[256];
    const std::string n = names.count(e.type()) ? names.at(e.type()) : std::to_string(e.type());
    if (v.vt == kVtEmpty) std::snprintf(b, sizeof b, "%s(%08x)", n.c_str(), e.status());
    else if (v.vt == kVtI8) {
        i64 x = 0;
        std::memcpy(&x, v.raw.data(), sizeof x);
        std::snprintf(b, sizeof b, "%s(%08x vt=%u %lld)", n.c_str(), e.status(), v.vt, static_cast<long long>(x));
    } else if (v.vt == kVtUi4) std::snprintf(b, sizeof b, "%s(%08x vt=%u %u)", n.c_str(), e.status(), v.vt, v.u32v);
    else std::snprintf(b, sizeof b, "%s(%08x vt=%u)", n.c_str(), e.status(), v.vt);
    std::string t = b;
    t += "[ext=" + guid_text(e.ext_type());
    for (const auto& a : e.attrs.items()) {
        if (a.vt == kVtUi8) std::snprintf(b, sizeof b, " %s=vt%u:%lld", guid_text(a.key).c_str(), a.vt, static_cast<long long>(a.u64v));
        else std::snprintf(b, sizeof b, " %s=vt%u", guid_text(a.key).c_str(), a.vt);
        t += b;
    }
    return t + "]";
}

TEST_P(EvrPlugins, EventSinkRowsReplay) {
    std::shared_ptr<EvrEventSink> obj;
    const GuestAddr es = EvrEventSink::create(mgr, marshaler, obj);
    ASSERT_NE(es, 0u);
    GuestAddr qs[2] = {0, 0};  // media sink, stream sink
    for (auto& q : qs) {
        const GuestAddr out = out_ptr();
        ASSERT_EQ(mgr.events().create_queue(marshaler, out), S_OK_HR);
        q = static_cast<GuestAddr>(rd_ptr(out));
    }
    std::vector<std::string> calls;
    EvrEventSink::Hooks h;
    h.sink_event = [&](Marshaler& m, const EvrEventSink::Event& e) { (void)EvrEventSink::queue(mgr, m, qs[0], e); };
    h.stream_event = [&](Marshaler& m, const EvrEventSink::Event& e) { (void)EvrEventSink::queue(mgr, m, qs[1], e); };
    // EvrPluginHost::display_changed (replayed for real by
    // EvrHostedPresenter.EventSinkSectionReplay): the renegotiation, then the
    // trusted-video check, of which a presenter without
    // IEVRTrustedVideoPlugin sees the one refused QI.
    h.display_changed = [&](Marshaler&) {
        calls.push_back("ProcessMessage(MFVP_MESSAGE_INVALIDATEMEDIATYPE)");
        calls.push_back("QI(presenter) {83a4ce40-7710-494b-a893-a472049af630} no");
    };
    obj->set_hooks(h);
    auto events = [&](GuestAddr q) {
        std::string list;
        for (int i = 0; i < 64; ++i) {
            const GuestAddr p = out_ptr();
            if (hr(MfIface::MediaEventQueue, q, 3, {1 /* MF_EVENT_FLAG_NO_WAIT */, p}) != S_OK_HR) break;
            const GuestAddr ev = static_cast<GuestAddr>(rd_ptr(p));
            auto e = mgr.table().find_as<MfMediaEventObject>(ev);
            EXPECT_TRUE(e);
            if (!e) break;
            list += (list.empty() ? "" : ",") + describe_event(*e);
            (void)mgr.table().release(marshaler, ev);
        }
        return list.empty() ? std::string("none") : list;
    };
    const GuestAddr lat = alloc(8);
    ASSERT_TRUE(memory.write_u64(lat, 1234567).is_ok());
    auto notify = [&](const std::string& row, u32 code, u64 p1, u64 p2) {
        put_row("events Notify(" + row, hr(MfIface::MediaEventSink, es, 3, {code, p1, p2}));
    };
    auto drain = [&](const std::string& tag, bool with_calls) {
        put_rows("events " + tag + " stream events", events(qs[1]));
        put_rows("events " + tag + " sink events", events(qs[0]));
        if (!with_calls) return;
        if (calls.empty()) put_rows("events " + tag + " calls", "none");
        for (const auto& c : calls) put_rows("events " + tag + " call", c);
        calls.clear();
    };
    using E = EvrEventSink;
    notify("EC_COMPLETE) untyped", E::kEC_COMPLETE, 0, 0);
    drain("untyped EC_COMPLETE", false);
    notify("EC_PROCESSING_LATENCY) stopped", E::kEC_PROCESSING_LATENCY, lat, 0);
    drain("stopped EC_PROCESSING_LATENCY", false);
    const struct {
        const char* name;
        u32 code;
        u64 p1, p2;
    } loop[] = {
        {"EC_PROCESSING_LATENCY", E::kEC_PROCESSING_LATENCY, lat, 0}, {"EC_SAMPLE_LATENCY", E::kEC_SAMPLE_LATENCY, lat, 0},
        {"EC_DISPLAY_CHANGED", E::kEC_DISPLAY_CHANGED, 0, 0},        {"EC_STEP_COMPLETE", E::kEC_STEP_COMPLETE, 0, 0},
        {"EC_SCRUB_TIME", E::kEC_SCRUB_TIME, 333333, 0},             {"unknown 0x1234", 0x1234, 0, 0},
        {"EC_USERABORT", E::kEC_USERABORT, 0, 0},                    {"EC_COMPLETE", E::kEC_COMPLETE, 0, 0},
        {"EC_COMPLETE(E_FAIL)", E::kEC_COMPLETE, 0x80004005u, 0},    {"EC_ERRORABORT", E::kEC_ERRORABORT, 0x80004005u, 0},
    };
    for (const auto& l : loop) {
        notify(std::string(l.name) + ")", l.code, l.p1, l.p2);
        drain(std::string("after ") + l.name, true);
    }
    notify("EC_COMPLETE) after marker", E::kEC_COMPLETE, 0, 0);
    drain("after marker EC_COMPLETE", false);
    // Shut down: S_OK, nothing raised.
    obj->detach();
    notify("EC_COMPLETE) after Shutdown", E::kEC_COMPLETE, 0, 0);
    notify("EC_DISPLAY_CHANGED) after Shutdown", E::kEC_DISPLAY_CHANGED, 0, 0);
    EXPECT_EQ(events(qs[0]), "none");
    EXPECT_EQ(events(qs[1]), "none");
    EXPECT_TRUE(calls.empty());
    qi_list("events event sink", MfIface::MediaEventSink, es);
    std::vector<std::string> want;
    for (const auto& l : rec.section("EVR event sink")) {
        if (l.find("call: mixer") != std::string::npos) continue;
        if (l.rfind("events Notify(", 0) == 0 || l.rfind("events untyped EC_COMPLETE", 0) == 0 ||
            l.rfind("events stopped EC_PROCESSING_LATENCY", 0) == 0 || l.rfind("events after ", 0) == 0 ||
            l.rfind("events event sink interfaces", 0) == 0)
            want.push_back(l);
    }
    // The interfaces row is recorded before the Notify rows.
    std::rotate(want.begin(), want.begin() + 1, want.end());
    EXPECT_EQ(got, want);
    for (auto q : qs) {
        (void)hr(MfIface::MediaEventQueue, q, 9);
        (void)mgr.runtime().release(marshaler, q);
    }
    (void)mgr.runtime().release(marshaler, es);
}

// mf_m6_session_probe "== EVR stream sink allocator" (tools/oracle_probe/
// mf_m6_renderer_sections.c ssa_sink_body): the EVR stream sink's
// IMFGetService, its MR_VIDEO_ACCELERATION_SERVICE IMFVideoSampleAllocator
// (D3D9 surface samples on the presenter's device), before and after the
// stream's type and after the sink's Shutdown.
TEST_P(EvrPlugins, StreamSinkAllocatorRowsReplay) {
    const MfGuid kIidAllocator = ms::IID_IMFVideoSampleAllocator;
    const MfGuid kIidCallback = mfdxgi::kIidIMFVideoSampleAllocatorCallback;
    const MfGuid kIidAllocatorEx = mfdxgi::kIidIMFVideoSampleAllocatorEx;
    const MfGuid kIidDxgiManager = mfdxgi::kIidIMFDXGIDeviceManager;
    const MfGuid kMrBufferService = ms::MR_BUFFER_SERVICE;
    // A device whose CreateOffscreenPlainSurface records what was asked;
    // each surface's GetDevice (slot 3) gives the device back.
    struct Asked { u32 w, h, format, pool; GuestAddr dev; };
    std::map<GuestAddr, Asked> asked;
    GuestAddr device = 0;
    mgr.runtime().services.d3d9.create_device = [&](Marshaler&, GuestAddr& dev) -> u32 {
        dev = device = make_fake({kIidD3D9Device});
        fake(dev).refs = 1;
        fake(dev).slots[36] = [&, dev](Marshaler& mm, const u64* a, usize) -> u32 {
            const u32 w = static_cast<u32>(a[1]), h = static_cast<u32>(a[2]);
            const GuestAddr surf = make_surface(w, h, static_cast<u32>(a[3]), static_cast<i32>(w * 4), w * h * 4);
            fake(surf).refs = 1;
            asked[surf] = Asked{w, h, static_cast<u32>(a[3]), static_cast<u32>(a[4]), dev};
            fake(surf).slots[3] = [&, dev](Marshaler& m3, const u64* b, usize) -> u32 {
                ++fake(dev).refs;
                return m3.write_ptr(static_cast<GuestAddr>(b[1]), dev).is_ok() ? S_OK_HR : E_POINTER_HR;
            };
            return mm.write_ptr(static_cast<GuestAddr>(a[5]), surf).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        return S_OK_HR;
    };
    auto service = [&](GuestAddr obj, MfIface face, const MfGuid& svc, const MfGuid& iid, u32& h) -> GuestAddr {
        auto [hq, gs] = qi(face, obj, ms::IID_IMFGetService);
        if (hq != S_OK_HR) {
            h = hq;
            return 0;
        }
        const GuestAddr out = out_ptr();
        h = hr(MfIface::GetService, gs, 3, {put_guid(svc), put_guid(iid), out});
        (void)release(MfIface::GetService, gs);
        return h == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(out)) : 0;
    };
    auto identity = [&](GuestAddr c) { return mgr.table().find(c) ? mgr.table().find(c)->object.get() : nullptr; };
    auto same = [&](GuestAddr a, GuestAddr b) { return identity(a) == identity(b) ? "same" : "other"; };
    auto drop = [&](GuestAddr c) {
        if (c) (void)mgr.runtime().release(marshaler, c);
    };
    // The presenter's device (ssa_presenter_device).
    auto presenter_device = [&](GuestAddr sink) -> GuestAddr {
        u32 h = 0;
        const GuestAddr dm = service(sink, MfIface::MediaSink, ms::MR_VIDEO_ACCELERATION_SERVICE, ms::IID_IDirect3DDeviceManager9, h);
        if (!dm) return 0;
        const GuestAddr hd = out_ptr(), dev = out_ptr();
        (void)marshaler.write_ptr(dev, 0);
        GuestAddr d = 0;
        if (hr(MfIface::D3D9DeviceManager, dm, 4, {hd}) == S_OK_HR) {
            if (hr(MfIface::D3D9DeviceManager, dm, 7, {rd_ptr(hd), dev, 1}) == S_OK_HR) {
                d = static_cast<GuestAddr>(rd_ptr(dev));
                (void)hr(MfIface::D3D9DeviceManager, dm, 8, {rd_ptr(hd), 0});
            }
            (void)hr(MfIface::D3D9DeviceManager, dm, 5, {rd_ptr(hd)});
        }
        drop(dm);
        return d;
    };
    auto sample_text = [&](GuestAddr smp, GuestAddr dev) -> std::string {
        const GuestAddr n = out_ptr();
        (void)hr(MfIface::Sample, smp, 39, {n});
        const u32 nb = rd32(n);
        (void)hr(MfIface::Sample, smp, 30, {n});
        const u32 na = rd32(n);
        const GuestAddr bo = out_ptr();
        if (hr(MfIface::Sample, smp, 40, {0, bo}) != S_OK_HR) return "buffers " + std::to_string(nb) + " attrs " + std::to_string(na) + " no buffer";
        const GuestAddr b = static_cast<GuestAddr>(rd_ptr(bo));
        u32 h = 0;
        const GuestAddr surf = service(b, MfIface::MediaBuffer, kMrBufferService, kIidD3D9Surface, h);
        drop(b);
        if (!surf || !asked.count(surf)) {
            drop(surf);
            return "buffers " + std::to_string(nb) + " attrs " + std::to_string(na) + " memory";
        }
        const Asked& a = asked.at(surf);
        // GetDevice through the surface (the probe's IDirect3DSurface9_GetDevice).
        const GuestAddr dout = out_ptr();
        std::string devt = "-";
        if (dev) {
            const u64 args[2] = {surf, dout};
            const GuestAddr sd = fake(surf).slots[3](marshaler, args, 2) == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(dout)) : 0;
            devt = sd == dev ? "presenter device" : "other device";
            if (sd) --fake(sd).refs;
        }
        --fake(surf).refs;
        char t[160];
        std::snprintf(t, sizeof t, "buffers %u attrs %u surface %ux%u format %08x type 1 usage 0 pool %u %s", nb, na, a.w, a.h,
                      a.format, a.pool, devt.c_str());
        return t;
    };
    auto free_row = [&](const std::string& tag, GuestAddr al) {
        auto [h, cb] = qi(MfIface::VideoSampleAllocator, al, kIidCallback);
        const GuestAddr n = out_ptr();
        (void)memory.write_u32(n, 0);
        if (h == S_OK_HR) h = hr(MfIface::VideoSampleAllocatorCallback, cb, 4, {n});
        put_rowv(tag, h, rd32(n));
        drop(cb);
    };
    auto alloc_rows = [&](const std::string& tag, GuestAddr al, GuestAddr dev, int count) {
        std::vector<GuestAddr> held;
        for (int i = 0; i < count; ++i) {
            const GuestAddr o = out_ptr();
            const u32 h = hr(MfIface::VideoSampleAllocator, al, 6, {o});
            const GuestAddr smp = h == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(o)) : 0;
            put_rowt(tag + " AllocateSample " + std::to_string(i + 1), h, smp ? sample_text(smp, dev) : "-");
            if (smp) held.push_back(smp);
        }
        for (GuestAddr smp : held) drop(smp);
        // The recycled samples come back on a work queue.
        (void)eventually([&] { return true; }, 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    };
    const std::pair<MfGuid, const char*> svcs[] = {{ms::MR_VIDEO_ACCELERATION_SERVICE, "MR_VIDEO_ACCELERATION_SERVICE"},
                                                   {ms::MR_VIDEO_RENDER_SERVICE, "MR_VIDEO_RENDER_SERVICE"},
                                                   {ms::MR_VIDEO_MIXER_SERVICE, "MR_VIDEO_MIXER_SERVICE"}};
    const std::pair<MfGuid, const char*> iids[] = {{kIidAllocator, "IMFVideoSampleAllocator"},
                                                   {kIidCallback, "IMFVideoSampleAllocatorCallback"},
                                                   {kIidAllocatorEx, "IMFVideoSampleAllocatorEx"},
                                                   {ms::IID_IDirect3DDeviceManager9, "IDirect3DDeviceManager9"},
                                                   {kIidDxgiManager, "IMFDXGIDeviceManager"},
                                                   {kIidUnknown, "IUnknown"}};
    auto service_rows = [&](const std::string& tag, GuestAddr ss) -> GuestAddr {
        for (const auto& [svc, sn] : svcs)
            for (const auto& [iid, in] : iids) {
                u32 h = 0;
                const GuestAddr p = service(ss, MfIface::StreamSink, svc, iid, h);
                put_rowt(tag + " MFGetService(" + sn + ", " + in + ")", h, p ? same(p, ss) : "NULL");
                drop(p);
            }
        u32 h = 0;
        return service(ss, MfIface::StreamSink, ms::MR_VIDEO_ACCELERATION_SERVICE, kIidAllocator, h);
    };

    put_rows("ssa probe window", "created");
    put_row("ssa MFCreateVideoRendererActivate", S_OK_HR);
    const GuestAddr so = out_ptr();
    put_row("ssa ActivateObject", mf_create_video_renderer(mgr, marshaler, put_guid(ms::IID_IMFMediaSink), so));
    const GuestAddr sink = static_cast<GuestAddr>(rd_ptr(so));
    const GuestAddr sso = out_ptr();
    put_row("ssa GetStreamSinkByIndex(0)", hr(MfIface::MediaSink, sink, 7, {0, sso}));
    const GuestAddr ss = static_cast<GuestAddr>(rd_ptr(sso));
    ASSERT_NE(ss, 0u);
    const GuestAddr dev = presenter_device(sink);
    put_rows("ssa presenter device", dev ? "yes" : "none");
    const GuestAddr a = service_rows("ssa untyped stream sink", ss);
    ASSERT_NE(a, 0u);
    {
        u32 h = 0;
        const GuestAddr a2 = service(ss, MfIface::StreamSink, ms::MR_VIDEO_ACCELERATION_SERVICE, kIidAllocator, h);
        put_rows("ssa allocator again", same(a, a2));
        drop(a2);
        for (const auto& [iid, name] : {std::pair<MfGuid, const char*>{kIidCallback, "IMFVideoSampleAllocatorCallback"},
                                        {kIidAllocatorEx, "IMFVideoSampleAllocatorEx"},
                                        {ms::IID_IMFGetService, "IMFGetService"},
                                        {ms::IID_IMFAttributes, "IMFAttributes"}}) {
            auto [hq, p] = qi(MfIface::VideoSampleAllocator, a, iid);
            put_row(std::string("ssa allocator QI ") + name, hq);
            if (hq == S_OK_HR) drop(p);
        }
    }
    free_row("ssa untyped allocator GetFreeSampleCount", a);
    put_row("ssa untyped allocator AllocateSample before init", hr(MfIface::VideoSampleAllocator, a, 6, {out_ptr()}));
    const GuestAddr nv12 = make_type(mfguid::MFVideoFormat_NV12, 176, 144, true);
    put_row("ssa untyped allocator InitializeSampleAllocator(2, NV12 176x144)", hr(MfIface::VideoSampleAllocator, a, 5, {2, nv12}));
    free_row("ssa untyped allocator GetFreeSampleCount after init", a);
    alloc_rows("ssa untyped allocator", a, dev, 3);
    free_row("ssa untyped allocator GetFreeSampleCount after release", a);
    const GuestAddr ho = out_ptr();
    ASSERT_EQ(hr(MfIface::StreamSink, ss, 9, {ho}), S_OK_HR);  // GetMediaTypeHandler
    const GuestAddr handler = static_cast<GuestAddr>(rd_ptr(ho));
    put_row("ssa SetCurrentMediaType NV12 176x144 full", hr(MfIface::MediaTypeHandler, handler, 6, {nv12}));
    const GuestAddr a2 = service_rows("ssa typed stream sink", ss);
    put_rows("ssa typed allocator vs untyped", same(a, a2));
    free_row("ssa typed allocator GetFreeSampleCount", a2);
    alloc_rows("ssa typed allocator", a2, dev, 1);
    const GuestAddr rgb = make_type(mfguid::MFVideoFormat_RGB32, 64, 32, true);
    put_row("ssa typed allocator InitializeSampleAllocator(1, RGB32 64x32)", hr(MfIface::VideoSampleAllocator, a2, 5, {1, rgb}));
    alloc_rows("ssa typed allocator RGB32", a2, dev, 2);
    put_row("ssa typed allocator UninitializeSampleAllocator", hr(MfIface::VideoSampleAllocator, a2, 4));
    free_row("ssa typed allocator GetFreeSampleCount after uninit", a2);
    put_row("ssa sink Shutdown", hr(MfIface::MediaSink, sink, 11));
    put_row("ssa allocator InitializeSampleAllocator after sink Shutdown", hr(MfIface::VideoSampleAllocator, a2, 5, {1, nv12}));
    put_rowt("ssa allocator AllocateSample after sink Shutdown", hr(MfIface::VideoSampleAllocator, a2, 6, {out_ptr()}), "-");
    {
        u32 h = 0;
        const GuestAddr p = service(ss, MfIface::StreamSink, ms::MR_VIDEO_ACCELERATION_SERVICE, kIidAllocator, h);
        put_rowt("ssa stream sink MFGetService(ACCELERATION, allocator) after Shutdown", h, p ? "set" : "NULL");
        drop(p);
    }
    drop(a);
    drop(a2);
    drop(handler);
    drop(ss);
    if (dev) --fake(dev).refs;
    drop(sink);
    std::vector<std::string> want;
    for (const auto& r : rec.section("EVR stream sink allocator")) {
        if (r.rfind("ssa session", 0) == 0) break;  // the session half: MfEvrSessionTest
        want.push_back(r);
    }
    EXPECT_GT(want.size(), 60u);
    ASSERT_EQ(got.size(), want.size());
    for (usize i = 0; i < want.size(); ++i) EXPECT_EQ(got[i], want[i]) << "row " << i;
}

// "== Class factories" (winoracle-gpu's desktop) and "== Class factories no
// display device" (winoracle): evr.dll's four COM classes through
// DllGetClassObject (mf_evr_dll_get_class_object), CoCreateInstance as ole32 makes it (the class object's
// CreateInstance(NULL, riid), then its Release), aggregation with the class
// object itself as the owner (tools/oracle_probe/mf_m6_renderer_sections.c
// cf_class), LockServer.
class EvrClassFactories : public EvrPlugins {
protected:
    u32 get_class_object(GuestAddr rclsid, GuestAddr riid, GuestAddr ppv) {
        return mf_evr_dll_get_class_object(mgr, marshaler, rclsid, riid, ppv);
    }
    GuestAddr class_object(const MfGuid& clsid) {
        const GuestAddr o = out_ptr();
        const u32 h = get_class_object(put_guid(clsid), put_guid(mfsrc::kIidIClassFactory), o);
        put_row(tag + " CoGetClassObject(IClassFactory)", h);
        return static_cast<GuestAddr>(rd_ptr(o));
    }
    std::pair<u32, GuestAddr> co_create(const MfGuid& clsid, const MfGuid& iid) {
        const GuestAddr o = out_ptr();
        if (get_class_object(put_guid(clsid), put_guid(mfsrc::kIidIClassFactory), o) != S_OK_HR)
            return {0xDEADBEEF, 0};
        const GuestAddr cf = static_cast<GuestAddr>(rd_ptr(o));
        const GuestAddr po = out_ptr();
        const u32 h = hr(MfIface::ClassFactory, cf, 3, {0, put_guid(iid), po});
        (void)release(MfIface::ClassFactory, cf);
        return {h, static_cast<GuestAddr>(rd_ptr(po))};
    }
    void cf_class(const MfGuid& clsid, const std::string& name) {
        tag = "cf " + name;
        const char* server = mf_evr_class_server(clsid);
        put_rows(tag + " InprocServer32", server ? server : "absent");
        {
            auto [h, u] = co_create(clsid, kIidUnknown);
            put_row(tag + " CoCreateInstance(IUnknown)", h);
            if (u) {
                const auto e = mgr.table().find(u);  // the object's IUnknown is its primary interface
                qi_list(tag + " object", e ? e->iface : MfIface::Unknown, u);
                (void)mgr.runtime().release(marshaler, u);
            }
        }
        for (const auto& [iid, n] : {std::pair{ms::IID_IMFTransform, "IMFTransform"},
                                     std::pair{ms::IID_IMFVideoPresenter, "IMFVideoPresenter"},
                                     std::pair{ms::IID_IMFAttributes, "IMFAttributes"}}) {
            auto [h, u] = co_create(clsid, iid);
            put_row(tag + " CoCreateInstance(" + n + ")", h);
            if (u) (void)mgr.runtime().release(marshaler, u);
        }
        const GuestAddr cf = class_object(clsid);
        ASSERT_NE(cf, 0u);
        for (const auto& [iid, n] : {std::pair{kIidUnknown, "IUnknown"}, std::pair{ms::IID_IMFTransform, "IMFTransform"}}) {
            const GuestAddr o = out_ptr();
            put_row(tag + " CreateInstance(aggregated, " + n + ")", hr(MfIface::ClassFactory, cf, 3, {cf, put_guid(iid), o}));
            if (const GuestAddr u = static_cast<GuestAddr>(rd_ptr(o))) (void)release(MfIface::Unknown, u);
        }
        put_row(tag + " CreateInstance(NULL out)", hr(MfIface::ClassFactory, cf, 3, {0, put_guid(kIidUnknown), 0}));
        put_row(tag + " LockServer(TRUE)", hr(MfIface::ClassFactory, cf, 4, {1}));
        put_row(tag + " LockServer(FALSE)", hr(MfIface::ClassFactory, cf, 4, {0}));
        (void)release(MfIface::ClassFactory, cf);
    }
    void all_classes() {
        cf_class(ms::CLSID_MFVideoMixer9, "CLSID_MFVideoMixer9");
        cf_class(ms::CLSID_MFVideoPresenter9, "CLSID_MFVideoPresenter9");
        cf_class(ms::CLSID_EVRTearlessWindowPresenter9, "CLSID_EVRTearlessWindowPresenter9");
        cf_class(ms::CLSID_EVRPlaybackPipelineOptimizer, "CLSID_EVRPlaybackPipelineOptimizer");
    }
    std::string tag;
};

TEST_P(EvrClassFactories, ClassFactoryRowsReplay) {
    const usize live = mgr.table().live_object_count();
    all_classes();
    EXPECT_EQ(got, rec.section("Class factories"));
    EXPECT_EQ(mgr.table().live_object_count(), live) << "every object and class object released";
}

TEST_P(EvrClassFactories, NoDisplayDeviceRowsReplay) {
    mgr.runtime().services.display_size = nullptr;
    const usize live = mgr.table().live_object_count();
    all_classes();
    EXPECT_EQ(got, rec.section("Class factories no display device"));
    EXPECT_EQ(mgr.table().live_object_count(), live);
}

TEST_P(EvrClassFactories, DllGetClassObjectRefusesOtherClasses) {
    const GuestAddr o = out_ptr();
    fill(o, 8, 0xCC);
    EXPECT_EQ(get_class_object(put_guid(ms::CLSID_EnhancedVideoRenderer), put_guid(mfsrc::kIidIClassFactory), o),
              0x80040111u);
    EXPECT_EQ(rd_ptr(o), 0u);
    EXPECT_EQ(get_class_object(0, put_guid(mfsrc::kIidIClassFactory), o), E_INVALIDARG_HR);
    EXPECT_EQ(get_class_object(put_guid(ms::CLSID_MFVideoMixer9), put_guid(ms::IID_IMFTransform), o),
              E_NOINTERFACE_HR);
    EXPECT_EQ(rd_ptr(o), 0u);
}

// Learn "Aggregation": an aggregated object's interfaces delegate
// QueryInterface / AddRef / Release to the controlling unknown; its inner
// IUnknown answers the object's own interfaces and counts the object.
TEST_P(EvrClassFactories, AggregatedMixerDelegatesToItsOwner) {
    const GuestAddr outer_out = out_ptr();
    ASSERT_EQ(mgr.create_object(marshaler, MfIface::Attributes, outer_out), S_OK_HR);
    const GuestAddr outer = static_cast<GuestAddr>(rd_ptr(outer_out));
    const usize live = mgr.table().live_object_count();
    const GuestAddr o = out_ptr();
    ASSERT_EQ(call(evr, "MFCreateVideoMixer", {outer, put_guid(kIidD3D9Device), put_guid(kIidUnknown), o}), S_OK_HR);
    const GuestAddr inner = static_cast<GuestAddr>(rd_ptr(o));
    ASSERT_NE(inner, 0u);
    EXPECT_EQ(call(evr, "MFCreateVideoMixer", {outer, put_guid(kIidD3D9Device), put_guid(ms::IID_IMFTransform), out_ptr()}),
              E_NOINTERFACE_HR);
    // The inner unknown: IUnknown is itself, IMFTransform the mixer's.
    auto [h1, self] = qi(MfIface::Unknown, inner, kIidUnknown);
    EXPECT_EQ(h1, S_OK_HR);
    EXPECT_EQ(self, inner);
    EXPECT_EQ(release(MfIface::Unknown, inner), 1u);
    auto [h2, t] = qi(MfIface::Unknown, inner, ms::IID_IMFTransform);
    ASSERT_EQ(h2, S_OK_HR);
    ASSERT_NE(t, 0u);
    // The mixer's IMFTransform: IUnknown is the owner's identity, an IID the
    // owner (an attribute store) lacks is refused by the owner, the counts
    // are the owner's.
    auto [h3, id] = qi(MfIface::Transform, t, kIidUnknown);
    EXPECT_EQ(h3, S_OK_HR);
    EXPECT_EQ(id, outer);
    (void)release(MfIface::Attributes, id);
    auto [h4, none] = qi(MfIface::Transform, t, ms::IID_IMFVideoDeviceID);
    EXPECT_EQ(h4, E_NOINTERFACE_HR);
    EXPECT_EQ(add_ref(MfIface::Transform, t), 2u);       // the owner: 1 + 1
    EXPECT_EQ(release(MfIface::Transform, t), 1u);
    EXPECT_EQ(add_ref(MfIface::Attributes, outer), 2u);  // nothing leaked onto the owner
    EXPECT_EQ(release(MfIface::Attributes, outer), 1u);
    // The QI through the inner took a reference on the mixer: the owner
    // releases it through the inner unknown (Learn: the outer's own pointer
    // to an inner interface is released with an AddRef of itself first).
    EXPECT_EQ(release(MfIface::Unknown, inner), 1u);
    EXPECT_EQ(release(MfIface::Unknown, inner), 0u);
    EXPECT_EQ(mgr.table().live_object_count(), live);
    EXPECT_EQ(release(MfIface::Attributes, outer), 0u);
}

INSTANTIATE_TEST_SUITE_P(Abi, EvrClassFactories, ::testing::Values(true, false), bits_name);

INSTANTIATE_TEST_SUITE_P(Abi, EvrPlugins, ::testing::Values(true, false), bits_name);

// ---------------------------------------------------------------------------
// The EVR media sink hosting a presenter it did not make.
// The probe presenter of tools/oracle_probe/mf_m6_renderer_sections.c
// (RpPres: IMFVideoPresenter, IMFVideoDeviceID,
// IMFTopologyServiceLookupClient, IMFGetService, every call logged; its
// InitServicePointers makes the recorded lookups, INVALIDATEMEDIATYPE lists
// the mixer's output types and sets RGB32, PROCESSINPUTNOTIFY pulls frames
// into D3D9 surface samples) as four fake guest objects, and the EVR rows
// "plugins presenter ..." of == EVR plugins replayed row for row.
class EvrHostedPresenter : public EvrPlugins {
protected:
    void flush_log(Probe& c, const std::string& tag) { flush_probe_log(c, tag, got); }

    // ---- the EVR side ----------------------------------------------------------
    GuestAddr new_sink() {
        const GuestAddr o = out_ptr();
        EXPECT_EQ(mf_create_video_renderer(mgr, marshaler, put_guid(ms::IID_IMFMediaSink), o), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(o));
    }
    u32 initialize(GuestAddr sink, GuestAddr mixer, GuestAddr presenter) {
        auto [h, vr] = qi(MfIface::MediaSink, sink, ms::IID_IMFVideoRenderer);
        EXPECT_EQ(h, S_OK_HR);
        const u32 r = hr(MfIface::VideoRenderer, vr, 3, {mixer, presenter});
        (void)release(MfIface::VideoRenderer, vr);
        return r;
    }
    /// MFGetService on the sink: one reference in *cell.
    u32 sink_service(GuestAddr sink, const MfGuid& svc, const MfGuid& iid, GuestAddr& cell) {
        auto [hq, gs] = qi(MfIface::MediaSink, sink, ms::IID_IMFGetService);
        EXPECT_EQ(hq, S_OK_HR);
        const GuestAddr out = out_ptr();
        const u32 h = hr(MfIface::GetService, gs, 3, {put_guid(svc), put_guid(iid), out});
        (void)release(MfIface::GetService, gs);
        cell = h == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(out)) : 0;
        return h;
    }
    std::string stream_events(GuestAddr ss) {
        static const std::map<u32, std::string> names = {
            {ms::kMEStreamSinkStarted, "MEStreamSinkStarted"}, {ms::kMEStreamSinkStopped, "MEStreamSinkStopped"},
            {ms::kMEStreamSinkPaused, "MEStreamSinkPaused"},   {ms::kMEStreamSinkMarker, "MEStreamSinkMarker"},
            {ms::kMEStreamSinkRequestSample, "MEStreamSinkRequestSample"}};
        std::string out;
        for (int i = 0; i < 64; ++i) {
            const GuestAddr p = out_ptr();
            if (hr(MfIface::StreamSink, ss, 3, {1, p}) != S_OK_HR) break;
            const GuestAddr ev = static_cast<GuestAddr>(rd_ptr(p));
            auto e = mgr.table().find_as<MfMediaEventObject>(ev);
            const u32 t = e ? e->type() : 0;
            const std::string tail = "MEStreamSinkRequestSample+";
            if (t == ms::kMEStreamSinkRequestSample) {
                if (out.size() < tail.size() || out.compare(out.size() - tail.size(), tail.size(), tail) != 0)
                    out += (out.empty() ? "" : ",") + tail;
            } else {
                out += (out.empty() ? "" : ",") + (names.count(t) ? names.at(t) : std::to_string(t)) + "(" + hex8(e->status()) + ")";
            }
            (void)mgr.table().release(marshaler, ev);
        }
        return out.empty() ? "none" : out;
    }
    /// rp_nv12_type(upto): NV12 176x144, PAR 12:11, progressive, 30 fps, then
    /// the attributes of k_rp_nv12_steps.
    GuestAddr nv12_type(int upto) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.create_object(marshaler, MfIface::MediaType, out), S_OK_HR);
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
        mfconv::Items items;
        mfconv::put_guid(items, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
        mfconv::put_guid(items, mfguid::MF_MT_SUBTYPE, mfguid::MFVideoFormat_NV12);
        mfconv::put_pair(items, mfguid::MF_MT_FRAME_SIZE, 176, 144);
        mfconv::put_pair(items, mfguid::MF_MT_PIXEL_ASPECT_RATIO, 12, 11);
        mfconv::put_u32(items, mfguid::MF_MT_INTERLACE_MODE, 2);
        mfconv::put_pair(items, mfguid::MF_MT_FRAME_RATE, 30, 1);
        std::vector<u8> area(16, 0);
        const u32 cx = 176, cy = 144;
        std::memcpy(area.data() + 8, &cx, 4);
        std::memcpy(area.data() + 12, &cy, 4);
        if (upto > 0) mfconv::put_u32(items, mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
        if (upto > 1) mfconv::put_u32(items, mfguid::MF_MT_FIXED_SIZE_SAMPLES, 1);
        if (upto > 2) mfconv::put_u32(items, mfguid::MF_MT_SAMPLE_SIZE, 176 * 144 * 3 / 2);
        if (upto > 3) mfconv::put_u32(items, mfguid::MF_MT_DEFAULT_STRIDE, 176);
        if (upto > 4) mfconv::put_blob(items, mfguid::MF_MT_MINIMUM_DISPLAY_APERTURE, area);
        if (upto > 5) mfconv::put_blob(items, mfguid::MF_MT_GEOMETRIC_APERTURE, area);
        if (upto > 6) mfconv::put_u32(items, mfguid::MF_MT_VIDEO_NOMINAL_RANGE, 2);
        if (upto > 7) mfconv::put_u32(items, mfguid::MF_MT_YUV_MATRIX, 2);
        if (upto > 8) mfconv::put_u32(items, mfguid::MF_MT_VIDEO_PRIMARIES, 2);
        if (upto > 9) mfconv::put_u32(items, mfguid::MF_MT_TRANSFER_FUNCTION, 5);
        if (upto > 10) mfconv::put_u32(items, mfguid::MF_MT_VIDEO_CHROMA_SITING, 5);
        mgr.table().find_as<MfAttributeObject>(t)->attrs.assign(marshaler, items);
        return t;
    }
    GuestAddr buffer_sample(bool two_d, i64 time) {
        const GuestAddr so = out_ptr(), bo = out_ptr();
        EXPECT_EQ(mgr.samples().create(marshaler, so), S_OK_HR);
        const GuestAddr s = static_cast<GuestAddr>(rd_ptr(so));
        if (two_d) EXPECT_EQ(mgr.buffers().create_2d(marshaler, 176, 144, kFourccNV12, false, bo), S_OK_HR);
        else EXPECT_EQ(mgr.buffers().create_memory(marshaler, 176 * 144 * 3 / 2, bo), S_OK_HR);
        const GuestAddr b = static_cast<GuestAddr>(rd_ptr(bo));
        EXPECT_EQ(hr(MfIface::Sample, s, 42, {b}), S_OK_HR);
        (void)release(MfIface::MediaBuffer, b);
        const u64 t = static_cast<u64>(time);
        if (is64) EXPECT_EQ(hr(MfIface::Sample, s, 36, {t}), S_OK_HR);
        else EXPECT_EQ(hr(MfIface::Sample, s, 36, {t & 0xFFFFFFFFu, t >> 32}), S_OK_HR);
        return s;
    }
    static void settle() { std::this_thread::sleep_for(std::chrono::milliseconds(50)); }

    /// rp_stream_phases("plugins presenter", sink, log).
    void stream_phases(const std::string& tag, GuestAddr sink, Probe& c) {
        const GuestAddr so = out_ptr();
        ASSERT_EQ(hr(MfIface::MediaSink, sink, 7, {0, so}), S_OK_HR);  // GetStreamSinkByIndex
        const GuestAddr ss = static_cast<GuestAddr>(rd_ptr(so));
        const GuestAddr ho = out_ptr();
        ASSERT_EQ(hr(MfIface::StreamSink, ss, 9, {ho}), S_OK_HR);  // GetMediaTypeHandler
        const GuestAddr h = static_cast<GuestAddr>(rd_ptr(ho));
        static const char* const steps[] = {
            "base", "+ALL_SAMPLES_INDEPENDENT", "+FIXED_SIZE_SAMPLES", "+SAMPLE_SIZE", "+DEFAULT_STRIDE",
            "+MINIMUM_DISPLAY_APERTURE", "+GEOMETRIC_APERTURE", "+NOMINAL_RANGE", "+YUV_MATRIX", "+PRIMARIES",
            "+TRANSFER_FUNCTION", "+CHROMA_SITING"};
        for (int i = 0; i <= 11; ++i) {
            const GuestAddr t = nv12_type(i);
            put_row(tag + " stream 0 IsMediaTypeSupported NV12 " + steps[i], hr(MfIface::MediaTypeHandler, h, 3, {t, 0}));
            (void)release(MfIface::MediaType, t);
        }
        flush_log(c, tag + " type steps");
        {
            const GuestAddr t = nv12_type(11);
            put_row(tag + " stream 0 SetCurrentMediaType NV12 176x144 full", hr(MfIface::MediaTypeHandler, h, 6, {t}));
            (void)release(MfIface::MediaType, t);
        }
        flush_log(c, tag + " set type");
        GuestAddr o = out_ptr();
        ASSERT_EQ(mf_create_presentation_clock(mgr, marshaler, o), S_OK_HR);
        const GuestAddr clock = static_cast<GuestAddr>(rd_ptr(o));
        auto clk = mgr.table().find_as<MfPresentationClockObject>(clock);
        o = out_ptr();
        ASSERT_EQ(mf_create_system_time_source(mgr, marshaler, o), S_OK_HR);
        const GuestAddr ts = static_cast<GuestAddr>(rd_ptr(o));
        ASSERT_EQ(clk->host_set_time_source(marshaler, ts), S_OK_HR);
        put_row(tag + " SetPresentationClock", hr(MfIface::MediaSink, sink, 9, {clock}));
        flush_log(c, tag + " set clock");
        put_row(tag + " clock Start(0)", clk->host_start(marshaler, 0));
        settle();
        put_rows(tag + " started stream events", stream_events(ss));
        flush_log(c, tag + " start");
        GuestAddr s = buffer_sample(false, 0);
        put_row(tag + " ProcessSample t=0 (1D memory buffer)", hr(MfIface::StreamSink, ss, 10, {s}));
        (void)release(MfIface::Sample, s);
        flush_log(c, tag + " 1D sample");
        s = buffer_sample(true, 0);
        put_row(tag + " ProcessSample t=0 (2D buffer)", hr(MfIface::StreamSink, ss, 10, {s}));
        (void)release(MfIface::Sample, s);
        flush_log(c, tag + " 2D sample");
        for (int k = 0; k < 3; ++k) {
            const GuestAddr surf = make_surface(176, 144, kFourccNV12, 176, 176 * 144 * 3 / 2);
            fill(surfaces[surf].bits, 176 * 144 * 3 / 2, 0x80);
            s = surface_sample(surf, static_cast<i64>(k) * 333333);
            put_row(tag + " ProcessSample t=" + std::to_string(k * 333333) + " (D3D9 surface)", hr(MfIface::StreamSink, ss, 10, {s}));
            (void)release(MfIface::Sample, s);
        }
        settle();
        put_rows(tag + " samples stream events", stream_events(ss));
        flush_log(c, tag + " samples");
        {
            const GuestAddr pv = alloc(24);
            fill(pv, 24, 0);
            (void)memory.write_u32(pv, kVtUi4);
            (void)memory.write_u32(pv + 8, 77);
            put_row(tag + " PlaceMarker(ENDOFSEGMENT)", hr(MfIface::StreamSink, ss, 11, {1, 0, pv}));
        }
        settle();
        put_rows(tag + " end of segment stream events", stream_events(ss));
        flush_log(c, tag + " end of segment");
        put_row(tag + " clock Pause", clk->host_pause(marshaler));
        settle();
        put_rows(tag + " paused stream events", stream_events(ss));
        flush_log(c, tag + " pause");
        put_row(tag + " clock Stop", clk->host_stop(marshaler));
        settle();
        put_rows(tag + " stopped stream events", stream_events(ss));
        flush_log(c, tag + " stop");
        put_row(tag + " Flush", hr(MfIface::StreamSink, ss, 12));
        flush_log(c, tag + " flush");
        put_row(tag + " SetPresentationClock(NULL)", hr(MfIface::MediaSink, sink, 9, {0}));
        clk->host_shutdown(marshaler);
        (void)mgr.runtime().release(marshaler, ts);
        (void)mgr.runtime().release(marshaler, clock);
        (void)release(MfIface::MediaTypeHandler, h);
        (void)release(MfIface::StreamSink, ss);
    }
};

TEST_P(EvrHostedPresenter, PluginRowsReplay) {
    // A probe presenter around the default mixer.
    {
        auto p = probe_presenter();
        const GuestAddr sink = new_sink();
        put_row("plugins presenter InitializeRenderer(NULL, probe presenter)", initialize(sink, 0, p->pres));
        flush_log(*p, "plugins presenter initialize");
        GuestAddr cell = 0;
        put_row("plugins presenter sink MR_VIDEO_RENDER_SERVICE IMFVideoDisplayControl",
                sink_service(sink, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoDisplayControl, cell));
        drop(cell);
        {
            const u32 h = sink_service(sink, ms::MR_VIDEO_ACCELERATION_SERVICE, ms::IID_IDirect3DDeviceManager9, cell);
            put_rowt("plugins presenter sink MR_VIDEO_ACCELERATION_SERVICE", h,
                     cell ? (cell == p->dm ? "probe manager" : "other") : "NULL");
            drop(cell);
        }
        {
            const u32 h = sink_service(sink, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoPresenter, cell);
            put_rowt("plugins presenter sink MR_VIDEO_RENDER_SERVICE IMFVideoPresenter", h,
                     cell ? (cell == p->pres ? "probe presenter" : "other") : "NULL");
            drop(cell);
        }
        put_row("plugins presenter sink MR_VIDEO_MIXER_SERVICE IMFVideoMixerControl",
                sink_service(sink, ms::MR_VIDEO_MIXER_SERVICE, ms::IID_IMFVideoMixerControl, cell));
        drop(cell);
        flush_log(*p, "plugins presenter services");
        put_row("plugins presenter InitializeRenderer again", initialize(sink, 0, p->pres));
        flush_log(*p, "plugins presenter initialize again");
        stream_phases("plugins presenter", sink, *p);
        put_rowt("plugins presenter mixer outputs", S_OK_HR,
                 p->outputs ? "some, first t=" + std::to_string(p->first_out) : std::string("none"));
        put_row("plugins presenter Shutdown", hr(MfIface::MediaSink, sink, 11));
        flush_log(*p, "plugins presenter shutdown");
        (void)release(MfIface::MediaSink, sink);
        release_probe(*p);
    }
    // A presenter with the wrong device id.
    {
        auto p = probe_presenter();
        p->bad_device_id = true;
        const GuestAddr sink = new_sink();
        put_row("plugins presenter wrong device id InitializeRenderer", initialize(sink, 0, p->pres));
        flush_log(*p, "plugins presenter wrong device id");
        (void)hr(MfIface::MediaSink, sink, 11);
        (void)release(MfIface::MediaSink, sink);
        release_probe(*p);
    }
    std::vector<std::string> want;
    for (const auto& l : rec.section("EVR plugins"))
        if (l.rfind("plugins presenter ", 0) == 0) want.push_back(l);
    EXPECT_EQ(got, want);
    for (usize i = 0; i < std::min(got.size(), want.size()); ++i)
        if (got[i] != want[i]) {
            ADD_FAILURE() << "first difference at row " << i << ":\n got  " << got[i] << "\n want " << want[i];
            break;
        }
}

// == EVR event sink through the sink: the probe presenter under the default
// mixer calls Notify on the IMediaEventSink it looked up; every row of the
// section but the probe's window / device bookkeeping.
TEST_P(EvrHostedPresenter, EventSinkSectionReplay) {
    auto p = probe_presenter();
    const GuestAddr sink = new_sink();
    auto gen_events = [&](MfIface iface, GuestAddr g) {
        std::string list;
        const std::string tail = "MEStreamSinkRequestSample+";
        for (int i = 0; i < 64; ++i) {
            const GuestAddr o = out_ptr();
            if (hr(iface, g, 3, {1, o}) != S_OK_HR) break;
            const GuestAddr ev = static_cast<GuestAddr>(rd_ptr(o));
            auto e = mgr.table().find_as<MfMediaEventObject>(ev);
            const std::string d = e ? describe_event(*e) : "?";
            const bool repeat = d == tail && list.size() >= tail.size() &&
                                list.compare(list.size() - tail.size(), tail.size(), tail) == 0;
            if (!repeat) list += (list.empty() ? "" : ",") + d;
            (void)mgr.table().release(marshaler, ev);
        }
        return list.empty() ? std::string("none") : list;
    };
    GuestAddr ss = 0, h = 0;
    auto [gq, gen] = qi(MfIface::MediaSink, sink, ms::IID_IMFMediaEventGenerator);
    ASSERT_EQ(gq, S_OK_HR);
    auto drain = [&](const std::string& tag) {
        settle();
        if (ss) put_rows(tag + " stream events", gen_events(MfIface::StreamSink, ss));
        put_rows(tag + " sink events", gen_events(MfIface::MediaEventGenerator, gen));
    };
    put_row("events InitializeRenderer(NULL, probe presenter)", initialize(sink, 0, p->pres));
    flush_log(*p, "events initialize");
    ASSERT_NE(p->events, 0u);
    const GuestAddr events = p->events;
    qi_list("events event sink", MfIface::MediaEventSink, events);
    {
        auto [ha, a] = qi(MfIface::MediaEventSink, events, kIidUnknown);
        auto [hb, b] = qi(MfIface::MediaSink, sink, kIidUnknown);
        put_rows("events event sink identity", a == b ? "the media sink" : "a separate object");
        drop_now(a);
        drop_now(b);
    }
    {
        const GuestAddr so = out_ptr();
        ASSERT_EQ(hr(MfIface::MediaSink, sink, 7, {0, so}), S_OK_HR);
        ss = static_cast<GuestAddr>(rd_ptr(so));
        const GuestAddr ho = out_ptr();
        ASSERT_EQ(hr(MfIface::StreamSink, ss, 9, {ho}), S_OK_HR);
        h = static_cast<GuestAddr>(rd_ptr(ho));
    }
    drain("events created");
    auto notify = [&](const std::string& row, u32 code, u64 p1, u64 p2) {
        put_row("events Notify(" + row, hr(MfIface::MediaEventSink, events, 3, {code, p1, p2}));
    };
    using E = EvrEventSink;
    const GuestAddr lat = alloc(8);
    ASSERT_TRUE(memory.write_u64(lat, 1234567).is_ok());
    notify("EC_COMPLETE) untyped", E::kEC_COMPLETE, 0, 0);
    drain("events untyped EC_COMPLETE");
    {
        const GuestAddr t = nv12_type(11);
        put_row("events SetCurrentMediaType NV12", hr(MfIface::MediaTypeHandler, h, 6, {t}));
        (void)release(MfIface::MediaType, t);
    }
    flush_log(*p, "events set type");
    GuestAddr o = out_ptr();
    ASSERT_EQ(mf_create_presentation_clock(mgr, marshaler, o), S_OK_HR);
    const GuestAddr clock = static_cast<GuestAddr>(rd_ptr(o));
    auto clk = mgr.table().find_as<MfPresentationClockObject>(clock);
    o = out_ptr();
    ASSERT_EQ(mf_create_system_time_source(mgr, marshaler, o), S_OK_HR);
    const GuestAddr ts = static_cast<GuestAddr>(rd_ptr(o));
    ASSERT_EQ(clk->host_set_time_source(marshaler, ts), S_OK_HR);
    put_row("events SetPresentationClock", hr(MfIface::MediaSink, sink, 9, {clock}));
    notify("EC_PROCESSING_LATENCY) stopped", E::kEC_PROCESSING_LATENCY, lat, 0);
    drain("events stopped EC_PROCESSING_LATENCY");
    put_row("events clock Start(0)", clk->host_start(marshaler, 0));
    drain("events started");
    flush_log(*p, "events start");
    const struct {
        const char* name;
        u32 code;
        u64 p1, p2;
    } loop[] = {
        {"EC_PROCESSING_LATENCY", E::kEC_PROCESSING_LATENCY, lat, 0}, {"EC_SAMPLE_LATENCY", E::kEC_SAMPLE_LATENCY, lat, 0},
        {"EC_DISPLAY_CHANGED", E::kEC_DISPLAY_CHANGED, 0, 0},        {"EC_STEP_COMPLETE", E::kEC_STEP_COMPLETE, 0, 0},
        {"EC_SCRUB_TIME", E::kEC_SCRUB_TIME, 333333, 0},             {"unknown 0x1234", 0x1234, 0, 0},
        {"EC_USERABORT", E::kEC_USERABORT, 0, 0},                    {"EC_COMPLETE", E::kEC_COMPLETE, 0, 0},
        {"EC_COMPLETE(E_FAIL)", E::kEC_COMPLETE, 0x80004005u, 0},    {"EC_ERRORABORT", E::kEC_ERRORABORT, 0x80004005u, 0},
    };
    for (const auto& l : loop) {
        notify(std::string(l.name) + ")", l.code, l.p1, l.p2);
        drain(std::string("events after ") + l.name);
        flush_log(*p, std::string("events after ") + l.name);
    }
    {
        const GuestAddr pv = alloc(24);
        fill(pv, 24, 0);
        (void)memory.write_u32(pv, kVtUi4);
        (void)memory.write_u32(pv + 8, 77);
        put_row("events PlaceMarker(ENDOFSEGMENT)", hr(MfIface::StreamSink, ss, 11, {1, 0, pv}));
    }
    drain("events end of segment");
    flush_log(*p, "events end of segment");
    notify("EC_COMPLETE) after marker", E::kEC_COMPLETE, 0, 0);
    drain("events after marker EC_COMPLETE");
    put_row("events clock Stop", clk->host_stop(marshaler));
    drain("events stopped");
    flush_log(*p, "events stop");
    mgr.runtime().add_ref(marshaler, events);
    put_row("events Shutdown", hr(MfIface::MediaSink, sink, 11));
    flush_log(*p, "events shutdown");
    notify("EC_COMPLETE) after Shutdown", E::kEC_COMPLETE, 0, 0);
    notify("EC_DISPLAY_CHANGED) after Shutdown", E::kEC_DISPLAY_CHANGED, 0, 0);
    (void)mgr.runtime().release(marshaler, events);
    clk->host_shutdown(marshaler);
    (void)mgr.runtime().release(marshaler, ts);
    (void)mgr.runtime().release(marshaler, clock);
    (void)release(MfIface::MediaTypeHandler, h);
    (void)release(MfIface::StreamSink, ss);
    (void)release(MfIface::MediaEventGenerator, gen);
    (void)release(MfIface::MediaSink, sink);
    release_probe(*p);
    std::vector<std::string> want;
    for (const auto& l : rec.section("EVR event sink"))
        if (l.rfind("events probe window", 0) != 0 && l.rfind("plugins probe presenter", 0) != 0) want.push_back(l);
    EXPECT_EQ(got, want);
    for (usize i = 0; i < std::min(got.size(), want.size()); ++i)
        if (got[i] != want[i]) {
            ADD_FAILURE() << "first difference at row " << i << ":\n got  " << got[i] << "\n want " << want[i];
            break;
        }
}

INSTANTIATE_TEST_SUITE_P(Abi, EvrHostedPresenter, ::testing::Values(true, false), bits_name);

// ---------------------------------------------------------------------------
// The EVR media sink hosting a mixer it did not make
// under its default presenter. The probe mixer of
// tools/oracle_probe/mf_m6_renderer_sections.c (RpMix: IMFTransform,
// IMFVideoDeviceID, IMFTopologyServiceLookupClient, IMFGetService around a
// default mixer, every call forwarded and logged with the inner HRESULT;
// other interfaces are the inner mixer's, "QI(...) ... inner hr") as four
// fake guest objects, and the EVR rows "plugins mixer ..." of == EVR
// plugins replayed row for row.
const char* mft_message_name(u32 v) {
    switch (v) {
        case 0: return "MFT_MESSAGE_COMMAND_FLUSH";
        case 1: return "MFT_MESSAGE_COMMAND_DRAIN";
        case 2: return "MFT_MESSAGE_SET_D3D_MANAGER";
        case 0x10000000: return "MFT_MESSAGE_NOTIFY_BEGIN_STREAMING";
        case 0x10000001: return "MFT_MESSAGE_NOTIFY_END_STREAMING";
        case 0x10000002: return "MFT_MESSAGE_NOTIFY_END_OF_STREAM";
        case 0x10000003: return "MFT_MESSAGE_NOTIFY_START_OF_STREAM";
        default: return "?";
    }
}

class EvrHostedMixer : public EvrHostedPresenter {
protected:
    struct Mix {
        GuestAddr x{0}, devid{0}, lc{0}, gs{0}, tp{0}, in{0};
        GuestAddr tin{0};           ///< the inner mixer's IEVRTrustedVideoPlugin (wrap_trusted)
        bool wrap_trusted{false};   ///< RpMix wrap_trusted
        Probe* shared{nullptr};     ///< RpMix shared: log into the presenter's log (one order)
        Probe log;  ///< only its log is used
        /// rpm_log: the shared log when set (the lookup rows stay in log).
        void add(const std::string& e) { (shared ? shared : &log)->add(e); }
    };
    std::string sub_name(Marshaler&, GuestAddr t) {
        if (t == 0) return "NULL";
        auto obj = mgr.table().find_as<MfAttributeObject>(t);
        if (!obj) return "?";
        return probe_iid(mfconv::get_guid(obj->attrs.items(), mfguid::MF_MT_SUBTYPE).value_or(MfGuid{}));
    }
    /// QueryInterface on the inner mixer: one reference in *out.
    u32 inner_qi(Marshaler& m, GuestAddr in, const MfGuid& iid, GuestAddr out) {
        return mgr.runtime().query(m, in, put_guid(iid), out);
    }
    std::shared_ptr<Mix> probe_mixer() {
        auto p = std::make_shared<Mix>();
        p->in = new_mixer();
        p->x = make_fake();
        p->devid = make_fake();
        p->lc = make_fake();
        p->gs = make_fake();
        p->tp = make_fake();
        Mix* c = p.get();
        auto qi_as = [this, c](const char* via) {
            return [this, c, via](Marshaler& m, const u64* a, usize) -> u32 {
                MfGuid iid{};
                (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), iid);
                const GuestAddr out = static_cast<GuestAddr>(a[2]);
                GuestAddr to = 0;
                if (iid == kIidUnknown || iid == ms::IID_IMFTransform) to = c->x;
                else if (iid == ms::IID_IMFVideoDeviceID) to = c->devid;
                else if (iid == ms::IID_IMFTopologyServiceLookupClient) to = c->lc;
                else if (iid == ms::IID_IMFGetService) to = c->gs;
                else if (iid == ms::kIidEvrTrustedVideoPlugin && c->wrap_trusted) {
                    u32 h = S_OK_HR;
                    if (c->tin == 0) {
                        const GuestAddr o = out_ptr();
                        h = mgr.runtime().query(m, c->in, a[1], o);
                        if (h == S_OK_HR) c->tin = static_cast<GuestAddr>(rd_ptr(o));
                    }
                    c->add(std::string("QI(") + via + ") IEVRTrustedVideoPlugin wrapped inner " + hex8(h));
                    if (h != S_OK_HR) {
                        (void)m.write_ptr(out, 0);
                        return h;
                    }
                    to = c->tp;
                }
                if (to == 0) {
                    const u32 h = mgr.runtime().query(m, c->in, a[1], out);
                    c->add(std::string("QI(") + via + ") " + probe_iid(iid) + " inner " + hex8(h));
                    return h;
                }
                if (iid != kIidUnknown) c->add(std::string("QI(") + via + ") " + probe_iid(iid));
                (void)m.write_ptr(out, to);
                ++fake(to).refs;
                return S_OK_HR;
            };
        };
        fake(p->x).slots[0] = qi_as("mixer");
        fake(p->devid).slots[0] = qi_as("deviceid");
        fake(p->lc).slots[0] = qi_as("lookupclient");
        fake(p->gs).slots[0] = qi_as("getservice");
        fake(p->tp).slots[0] = qi_as("trusted");
        // IEVRTrustedVideoPlugin forwarded to the inner mixer's, each call
        // logged with its result (and the BOOL out, -1 for NULL).
        for (u32 slot = 3; slot <= 6; ++slot) {
            fake(p->tp).slots[slot] = [this, c, slot](Marshaler& m, const u64* a, usize) -> u32 {
                const u64 args[2] = {c->tin, a[1]};
                const u32 h = mgr.runtime().call(m, c->tin, slot, args, 2);
                const GuestAddr y = static_cast<GuestAddr>(a[1]);
                const std::string out = y ? std::to_string(static_cast<i32>(m.read_u32(y).value_or(0))) : "-1";
                switch (slot) {
                    case 3: c->add("IsInTrustedVideoMode " + hex8(h) + " " + out); break;
                    case 4: c->add("CanConstrict " + hex8(h) + " " + out); break;
                    case 5: c->add("SetConstriction(" + std::to_string(static_cast<u32>(a[1])) + ") " + hex8(h)); break;
                    default: c->add(std::string("DisableImageExport(") + (static_cast<u32>(a[1]) ? "1" : "0") + ") " + hex8(h)); break;
                }
                return h;
            };
        }
        // IMFTransform 3..25 forwarded to the inner mixer (argument words per
        // slot; SetOutputBounds' LONGLONGs take two words each on x86).
        const u32 words[26] = {0, 0, 0, 5, 3, 5, 3, 3, 2, 3, 3, 2, 3, 4, 4, 4, 4, 3, 3, 3, 2, is64 ? 3u : 5u, 3, 3, 4, 5};
        for (u32 slot = 3; slot <= 25; ++slot) {
            const u32 n = words[slot];
            fake(p->x).slots[slot] = [this, c, slot, n](Marshaler& m, const u64* a, usize) -> u32 {
                std::vector<u64> args(a, a + n);
                args[0] = c->in;
                const u32 h = mgr.runtime().call(m, c->in, slot, args.data(), args.size());
                const std::string hs = " " + hex8(h);
                const std::string id = "(" + std::to_string(static_cast<u32>(a[1])) + ")";
                std::string e;
                switch (slot) {
                    case 3: e = "GetStreamLimits"; break;
                    case 4: e = "GetStreamCount"; break;
                    case 5: e = "GetStreamIDs"; break;
                    case 6: e = "GetInputStreamInfo" + id; break;
                    case 7: e = "GetOutputStreamInfo" + id; break;
                    case 8: e = "GetAttributes"; break;
                    case 9: e = "GetInputStreamAttributes" + id; break;
                    case 10: e = "GetOutputStreamAttributes" + id; break;
                    case 11: e = "DeleteInputStream" + id; break;
                    case 12: e = "AddInputStreams" + id; break;
                    case 13: case 14:
                        e = std::string(slot == 13 ? "GetInputAvailableType(" : "GetOutputAvailableType(") +
                            std::to_string(static_cast<u32>(a[1])) + "," + std::to_string(static_cast<u32>(a[2])) + ")";
                        break;
                    case 15: case 16:
                        e = std::string(slot == 15 ? "SetInputType(" : "SetOutputType(") + std::to_string(static_cast<u32>(a[1])) +
                            "," + sub_name(m, static_cast<GuestAddr>(a[2])) + "," + std::to_string(static_cast<u32>(a[3])) + ")";
                        break;
                    case 17: e = "GetInputCurrentType" + id; break;
                    case 18: e = "GetOutputCurrentType" + id; break;
                    case 19: e = "GetInputStatus" + id; break;
                    case 20: e = "GetOutputStatus"; break;
                    case 21: e = "SetOutputBounds"; break;
                    case 22: e = "ProcessEvent" + id; break;
                    case 23: {
                        const u32 msg = static_cast<u32>(a[1]);
                        e = std::string("ProcessMessage(") + mft_message_name(msg) +
                            (msg == 2 ? (a[2] ? ",manager" : ",0") : "") + ")";
                        break;
                    }
                    case 24: e = "ProcessInput" + id; break;
                    case 25: e = "ProcessOutput(" + std::to_string(static_cast<u32>(a[2])) + ")"; break;
                }
                c->add(e + hs);
                return h;
            };
        }
        fake(p->devid).slots[3] = [this, c](Marshaler& m, const u64* a, usize) -> u32 {
            const GuestAddr o = out_ptr();
            u32 h = inner_qi(m, c->in, ms::IID_IMFVideoDeviceID, o);
            if (h == S_OK_HR) {
                const GuestAddr d = static_cast<GuestAddr>(rd_ptr(o));
                const u64 args[2] = {d, a[1]};
                h = mgr.runtime().call(m, d, 3, args, 2);
                drop_now(d);
            }
            c->add("GetDeviceID " + hex8(h));
            return h;
        };
        fake(p->lc).slots[3] = [this, c](Marshaler& m, const u64* a, usize) -> u32 {
            c->add("InitServicePointers");
            const GuestAddr lk = static_cast<GuestAddr>(a[1]);
            if (lk) {
                drop_now(probe_lookup(c->log, m, lk, 5, 0, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMediaEventSink, 1));
                drop_now(probe_lookup(c->log, m, lk, 5, 0, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoPresenter, 1));
                drop_now(probe_lookup(c->log, m, lk, 5, 0, ms::MR_VIDEO_ACCELERATION_SERVICE, ms::IID_IDirect3DDeviceManager9, 1));
                drop_now(probe_lookup(c->log, m, lk, 5, 0, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFClock, 1));
            }
            const GuestAddr o = out_ptr();
            u32 h = inner_qi(m, c->in, ms::IID_IMFTopologyServiceLookupClient, o);
            if (h == S_OK_HR) {
                const GuestAddr l = static_cast<GuestAddr>(rd_ptr(o));
                const u64 args[2] = {l, lk};
                h = mgr.runtime().call(m, l, 3, args, 2);
                drop_now(l);
            }
            c->add("inner InitServicePointers " + hex8(h));
            return h;
        };
        fake(p->lc).slots[4] = [this, c](Marshaler& m, const u64*, usize) -> u32 {
            const GuestAddr o = out_ptr();
            u32 h = inner_qi(m, c->in, ms::IID_IMFTopologyServiceLookupClient, o);
            if (h == S_OK_HR) {
                const GuestAddr l = static_cast<GuestAddr>(rd_ptr(o));
                const u64 args[1] = {l};
                h = mgr.runtime().call(m, l, 4, args, 1);
                drop_now(l);
            }
            c->add("ReleaseServicePointers " + hex8(h));
            return h;
        };
        fake(p->gs).slots[3] = [this, c](Marshaler& m, const u64* a, usize) -> u32 {
            MfGuid svc{}, iid{};
            (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), svc);
            (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[2]), iid);
            const GuestAddr o = out_ptr();
            u32 h = inner_qi(m, c->in, ms::IID_IMFGetService, o);
            if (h == S_OK_HR) {
                const GuestAddr g = static_cast<GuestAddr>(rd_ptr(o));
                const u64 args[4] = {g, a[1], a[2], a[3]};
                h = mgr.runtime().call(m, g, 3, args, 4);
                drop_now(g);
            }
            c->add("GetService(" + probe_iid(svc) + "," + probe_iid(iid) + ") " + hex8(h));
            return h;
        };
        return p;
    }
};

TEST_P(EvrHostedMixer, PluginRowsReplay) {
    install_d3d9();
    auto p = probe_mixer();
    const GuestAddr sink = new_sink();
    const u32 h = initialize(sink, p->x, 0);
    put_row("plugins mixer InitializeRenderer(probe mixer, NULL)", h);
    flush_log(p->log, "plugins mixer initialize");
    ASSERT_EQ(h, S_OK_HR);
    GuestAddr dc = 0;
    put_row("plugins mixer sink display control", sink_service(sink, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoDisplayControl, dc));
    ASSERT_NE(dc, 0u);
    put_row("plugins mixer SetVideoWindow", hr(MfIface::VideoDisplayControl, dc, 9, {kWindow}));
    {
        GuestAddr cell = 0;
        const u32 r = sink_service(sink, ms::MR_VIDEO_MIXER_SERVICE, ms::IID_IMFTransform, cell);
        put_rowt("plugins mixer sink MR_VIDEO_MIXER_SERVICE IMFTransform", r,
                 cell ? (cell == p->x ? "probe mixer" : "other") : "NULL");
        drop(cell);
        put_row("plugins mixer sink MR_VIDEO_MIXER_SERVICE IMFVideoMixerControl",
                sink_service(sink, ms::MR_VIDEO_MIXER_SERVICE, ms::IID_IMFVideoMixerControl, cell));
        drop(cell);
    }
    flush_log(p->log, "plugins mixer services");
    const u32 shown = presents;
    stream_phases("plugins mixer", sink, p->log);
    // The default presenter put the mixer's frames into the window.
    EXPECT_GT(presents, shown);
    EXPECT_EQ(last_hwnd, kWindow);
    put_row("plugins mixer Shutdown", hr(MfIface::MediaSink, sink, 11));
    flush_log(p->log, "plugins mixer shutdown");
    drop(dc);
    (void)release(MfIface::MediaSink, sink);
    drop(p->in);
    std::vector<std::string> want;
    for (const auto& l : rec.section("EVR plugins"))
        if (l.rfind("plugins mixer ", 0) == 0) want.push_back(l);
    EXPECT_EQ(got, want);
    for (usize i = 0; i < std::min(got.size(), want.size()); ++i)
        if (got[i] != want[i]) {
            ADD_FAILURE() << "first difference at row " << i << ":\n got  " << got[i] << "\n want " << want[i];
            break;
        }
}

// == EVR rate probe "trusted mixer": a probe mixer wrapping the default
// mixer's IEVRTrustedVideoPlugin beside the default presenter: the EVR's
// trusted-video check (EvrPluginHost::trusted_check) ends InitializeRenderer.
TEST_P(EvrHostedMixer, TrustedMixerRowsReplay) {
    install_d3d9();
    auto p = probe_mixer();
    p->wrap_trusted = true;
    const GuestAddr sink = new_sink();
    const u32 h = initialize(sink, p->x, 0);
    put_row("trusted mixer InitializeRenderer(probe mixer, NULL)", h);
    flush_log(p->log, "trusted mixer initialize");
    ASSERT_EQ(h, S_OK_HR);
    GuestAddr dc = 0;
    if (sink_service(sink, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoDisplayControl, dc) == S_OK_HR) {
        put_row("trusted mixer SetVideoWindow", hr(MfIface::VideoDisplayControl, dc, 9, {kWindow}));
        flush_log(p->log, "trusted mixer window");
        drop(dc);
    }
    (void)hr(MfIface::MediaSink, sink, 11);
    flush_log(p->log, "trusted mixer shutdown");
    (void)release(MfIface::MediaSink, sink);
    drop(p->tin);
    drop(p->in);
    std::vector<std::string> want;
    for (const auto& l : rec.section("EVR rate probe"))
        if (l.rfind("trusted mixer ", 0) == 0) want.push_back(l);
    EXPECT_EQ(got, want);
    for (usize i = 0; i < std::min(got.size(), want.size()); ++i)
        if (got[i] != want[i]) {
            ADD_FAILURE() << "first difference at row " << i << ":\n got  " << got[i] << "\n want " << want[i];
            break;
        }
}

// == EVR rate probe "trusted pair <case>": the probe mixer (wrapping the
// default mixer's IEVRTrustedVideoPlugin) and a probe presenter logging into
// one log, the presenter refusing or answering IEVRTrustedVideoPlugin with
// each case's values (rp_trusted_pair_x).
TEST_P(EvrHostedMixer, TrustedPairRowsReplay) {
    install_d3d9();
    constexpr u32 kEFail = 0x80004005u;
    const struct {
        const char* tag;
        bool answers;
        u32 mode, mode_hr, can, can_hr;
    } cases[] = {
        {"trusted pair mode 0", true, 0, S_OK_HR, 0, S_OK_HR},
        {"trusted pair can 1", true, 1, S_OK_HR, 1, S_OK_HR},
        {"trusted pair can fails", true, 1, S_OK_HR, 0, kEFail},
        {"trusted pair mode fails", true, 1, kEFail, 0, S_OK_HR},
        {"trusted pair mode 0 can 1", true, 0, S_OK_HR, 1, S_OK_HR},
        {"trusted pair 0", false, 1, S_OK_HR, 0, S_OK_HR},
        {"trusted pair 1", true, 1, S_OK_HR, 0, S_OK_HR},
    };
    for (const auto& k : cases) {
        const std::string tag = k.tag;
        auto m = probe_mixer();
        m->wrap_trusted = true;
        auto p = probe_presenter();
        p->answer_trusted = k.answers;
        p->t_mode = k.mode;
        p->t_mode_hr = k.mode_hr;
        p->t_can = k.can;
        p->t_can_hr = k.can_hr;
        m->shared = p.get();
        const GuestAddr sink = new_sink();
        const u32 h = initialize(sink, m->x, p->pres);
        put_row(tag + " InitializeRenderer(probe mixer, probe presenter)", h);
        flush_log(*p, tag + " initialize");
        (void)hr(MfIface::MediaSink, sink, 11);
        flush_log(*p, tag + " shutdown");
        (void)release(MfIface::MediaSink, sink);
        m->shared = nullptr;
        release_probe(*p);
        drop(m->tin);
        drop(m->in);
    }
    std::vector<std::string> want;
    for (const auto& l : rec.section("EVR rate probe"))
        if (l.rfind("trusted pair ", 0) == 0) want.push_back(l);
    EXPECT_EQ(got, want);
    for (usize i = 0; i < std::min(got.size(), want.size()); ++i)
        if (got[i] != want[i]) {
            ADD_FAILURE() << "first difference at row " << i << ":\n got  " << got[i] << "\n want " << want[i];
            break;
        }
}

// The default presenter's source rectangle is the mixer's
// VIDEO_ZOOM_RECT (Learn "VIDEO_ZOOM_RECT attribute"): SetVideoPosition's
// source rectangle lands on the mixer's attributes, the mixer crops to it.
TEST_P(EvrHostedMixer, PresenterSourceRectIsMixerZoom) {
    install_d3d9();
    auto p = probe_mixer();
    const GuestAddr sink = new_sink();
    ASSERT_EQ(initialize(sink, p->x, 0), S_OK_HR);
    GuestAddr dc = 0;
    ASSERT_EQ(sink_service(sink, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoDisplayControl, dc), S_OK_HR);
    const GuestAddr src = alloc(16);
    const float r[4] = {0.25f, 0.0f, 0.75f, 0.5f};
    ASSERT_TRUE(memory.write_bytes(src, reinterpret_cast<const Byte*>(r), 16).is_ok());
    ASSERT_EQ(hr(MfIface::VideoDisplayControl, dc, 5, {src, 0}), S_OK_HR);
    auto inner = mgr.table().find_as<MfAttributeObject>(p->in);
    ASSERT_TRUE(inner);
    const auto items = inner->attrs.items();
    const auto* blob = mfconv::get_blob(items, ms::VIDEO_ZOOM_RECT);
    ASSERT_NE(blob, nullptr);
    ASSERT_EQ(blob->size(), 16u);
    float got_r[4];
    std::memcpy(got_r, blob->data(), 16);
    for (int i = 0; i < 4; ++i) EXPECT_EQ(got_r[i], r[i]) << i;
    // The mixer's output: a 4x2 NV12 picture whose left / right halves
    // differ, zoomed to the middle half.
    const GuestAddr dm = new_manager();
    ASSERT_EQ(x(p->in, kMessage, {kSetD3DManager, dm}), S_OK_HR);
    ASSERT_EQ(x(p->in, kSetIn, {0, make_type(mfguid::MFVideoFormat_NV12, 8, 4, true), 0}), S_OK_HR);
    ASSERT_EQ(x(p->in, kSetOut, {0, make_type(mfguid::MFVideoFormat_RGB32, 8, 4, true), 0}), S_OK_HR);
    const GuestAddr in_surf = make_surface(8, 4, kFourccNV12, 8, 8 * 4 * 3 / 2);
    // Luma: columns 0..3 dark (16), 4..7 bright (235); chroma neutral.
    for (u32 y = 0; y < 4; ++y)
        for (u32 xx = 0; xx < 8; ++xx) fill(surfaces[in_surf].bits + y * 8 + xx, 1, xx < 4 ? 16 : 235);
    fill(surfaces[in_surf].bits + 32, 16, 0x80);
    const GuestAddr s = surface_sample(in_surf, 0);
    ASSERT_EQ(x(p->in, kInput, {0, s, 0}), S_OK_HR);
    const GuestAddr out_surf = make_surface(8, 4, kD3dfmtX8R8G8B8, 32, 8 * 4 * 4);
    const GuestAddr os = surface_sample(out_surf, -1);
    ASSERT_EQ(process_output(p->in, os), S_OK_HR);
    // Zoom {0.25, 0, 0.75, 0.5}: source columns 2..5, rows 0..1, scaled to
    // 8x4: the left half of the output dark, the right half bright.
    auto px = [&](u32 xx, u32 yy) {
        u8 b[4];
        (void)memory.read_bytes(surfaces[out_surf].bits + yy * 32 + xx * 4, b, 4);
        return static_cast<u32>(b[1]);
    };
    EXPECT_LT(px(0, 3), 64u);
    EXPECT_LT(px(3, 0), 64u);
    EXPECT_GT(px(4, 3), 192u);
    EXPECT_GT(px(7, 0), 192u);
    (void)release(MfIface::Sample, s);
    (void)release(MfIface::Sample, os);
    drop(dc);
    (void)hr(MfIface::MediaSink, sink, 11);
    (void)release(MfIface::MediaSink, sink);
    drop(p->in);
    drop_now(dm);
}

INSTANTIATE_TEST_SUITE_P(Abi, EvrHostedMixer, ::testing::Values(true, false), bits_name);

}  // namespace
