// SPDX-License-Identifier: LGPL-2.1-only
//
// Mf_m6_session_probe{64,32} "== Session rate components" replayed row for row.
// The probe (tools/oracle_probe/mf_m6_session_sections.c component_rate_rows)
// CoCreateInstance's each built-in transform as IUnknown, QIs IMFRateSupport and
// IMFGetService, asks GetService(MF_RATE_CONTROL_SERVICE, IMFRateSupport) when
// only IMFGetService answers, then prints GetSlowestRate / GetFastestRate for
// forward / reverse x thin 0 / 1 with both outputs preset to 99.0 (an untouched
// output prints 99.000). The same for the av.mp4 source.
#include "mf_oracle_replay.hpp"
#include "vitreo/com_iids.hpp"
#include "mf_source_harness.hpp"

#include "winapi/media/mft/mft_builtin_converters.hpp"
#include "winapi/media/mft/mft_builtin_decoders.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

constexpr MfGuid kIidUnknown = kIID_IUnknown;

class MfM6RateComponents : public MfSourceFixture {
protected:
    void SetUp() override {
        MfSourceFixture::SetUp();
        register_builtin_decoders(mgr);
        register_builtin_converters(mgr);
    }

    MfIface iface_of(GuestAddr cell) {
        const auto e = mgr.table().find(cell);
        EXPECT_TRUE(e.has_value());
        return e ? e->iface : MfIface::Unknown;
    }
    float rd_float(GuestAddr at) {
        float f = 0;
        EXPECT_TRUE(memory.read_bytes(at, reinterpret_cast<Byte*>(&f), 4).is_ok());
        return f;
    }
    GuestAddr put_float(float f) {
        const GuestAddr at = alloc(4);
        EXPECT_TRUE(memory.write_bytes(at, reinterpret_cast<const Byte*>(&f), 4).is_ok());
        return at;
    }
    static constexpr float kNinetyNine = 99.0f;
    u32 rd32(GuestAddr at) { return marshaler.read_u32(at).value_or(0xFFFFFFFFu); }
    static std::string hex(u32 h) {
        char b[16];
        std::snprintf(b, sizeof b, "%08x", h);
        return b;
    }

    // component_rate_rows in the probe's notation.
    void rows(const std::string& who, GuestAddr u, std::vector<std::string>& out) {
        const MfIface ui = iface_of(u);
        auto [hq, rs] = qi(ui, u, mfsrc::kIidIMFRateSupport);
        auto [hg, gs] = qi(ui, u, mfsrc::kIidIMFGetService);
        if (hq != S_OK_HR) rs = 0;
        if (hg != S_OK_HR) gs = 0;
        out.push_back(who + " QI IMFRateSupport -> " + hex(hq));
        out.push_back(who + " QI IMFGetService -> " + hex(hg));
        if (gs && !rs) {
            const GuestAddr po = out_ptr();
            const u32 h = hr(MfIface::GetService, gs, 3,
                             {put_guid(mfsrc::MF_RATE_CONTROL_SERVICE), put_guid(mfsrc::kIidIMFRateSupport), po});
            if (h == S_OK_HR) rs = static_cast<GuestAddr>(rd_ptr(po));
            out.push_back(who + " GetService(MF_RATE_CONTROL_SERVICE, IMFRateSupport) -> " + hex(h));
        }
        if (rs) {
            for (u32 dir = 0; dir < 2; ++dir)
                for (u32 thin = 0; thin < 2; ++thin) {
                    const GuestAddr lo = put_float(99.0f), hi = put_float(99.0f);
                    const u32 h1 = hr(MfIface::RateSupport, rs, 3, {dir, thin, lo});
                    const u32 h2 = hr(MfIface::RateSupport, rs, 4, {dir, thin, hi});
                    char b[200];
                    std::snprintf(b, sizeof b, "%s rate %s thin=%u: slowest -> %08x %.3f fastest -> %08x %.3f", who.c_str(),
                                  dir ? "reverse" : "forward", thin, h1, static_cast<double>(rd_float(lo)), h2,
                                  static_cast<double>(rd_float(hi)));
                    out.push_back(b);
                }
            (void)mgr.table().release(marshaler, rs);
        }
        if (gs) (void)mgr.table().release(marshaler, gs);
    }
};

TEST_P(MfM6RateComponents, RateComponentRowsReplay) {
    const auto rec = Recording::load("mf_m6_session_probe", is64 ? 64 : 32);
    struct K {
        MfGuid clsid;
        const char* name;
    };
    const K k[] = {
        {mft::CLSID_CMSH264DecoderMFT, "CLSID_CMSH264DecoderMFT"}, {mft::CLSID_MSAACDecMFT, "CLSID_MSAACDecMFT"},
        {mft::CLSID_CMP3DecMediaObject, "CLSID_CMP3DecMediaObject"}, {mft::CLSID_CColorConvertDMO, "CLSID_CColorConvertDMO"},
        {mft::CLSID_CResamplerMediaObject, "CLSID_CResamplerMediaObject"}, {mft::CLSID_VideoProcessorMFT, "CLSID_VideoProcessorMFT"},
    };
    std::vector<std::string> got;
    for (const auto& c : k) {
        const auto host = mgr.transforms().host_class(c.clsid);
        ASSERT_TRUE(host.has_value()) << c.name;
        const GuestAddr po = out_ptr();
        const u32 h = (*host)(marshaler, kIidUnknown, po);
        got.push_back(std::string(c.name) + " CoCreateInstance -> " + hex(h));
        if (h != S_OK_HR) continue;
        const GuestAddr u = static_cast<GuestAddr>(rd_ptr(po));
        rows(c.name, u, got);
        (void)mgr.table().release(marshaler, u);
    }
    Opened o = open("av.mp4");
    got.push_back("av.mp4 source -> " + hex(o.hr));
    if (o.hr == S_OK_HR) {
        rows("mp4 source", o.cell, got);
        EXPECT_EQ(o.src->shutdown(marshaler), S_OK_HR);
        (void)mgr.table().release(marshaler, o.cell);
    }
    EXPECT_EQ(got, rec.section("Session rate components"));
}

// mf_m6_mft_service_probe{64,32} "== MFT GetService" replayed row for row
// (tools/oracle_probe/mf_m6_mft_service_probe.c): GetService per service /
// iid with *ppv preset to 0x1234 ("untouched"), the RATE_CONTROL identity,
// and the H.264 decoder's IMFRateControl.
TEST_P(MfM6RateComponents, MftGetServiceRowsReplay) {
    const auto rec = Recording::load("mf_m6_mft_service_probe", is64 ? 64 : 32);
    const MfGuid unknown_service = mf_guid(0x01234567, 0x89ab, 0xcdef, 0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef);
    const MfGuid mr_accel = mft::MR_VIDEO_ACCELERATION_SERVICE, mr_buffer = mft::MR_BUFFER_SERVICE;
    const MfGuid mr_render = mf_guid(0x1092a86c, 0xab1a, 0x459a, 0xa3, 0x36, 0x83, 0x1f, 0xbc, 0x4d, 0x11, 0xff);  // evr.h
    const MfGuid iid_d3d9mgr = MfObjectTable::iid(MfIface::D3D9DeviceManager);
    const MfGuid iid_dxgimgr = MfObjectTable::iid(MfIface::DxgiDeviceManager);
    const MfGuid iid_2dbuffer = MfObjectTable::iid(MfIface::Buffer2D);
    const MfGuid iid_rate_control = MfObjectTable::iid(MfIface::RateControl);
    struct Q {
        MfGuid s;
        const char* sn;
        MfGuid i;
        const char* in;
    };
    const Q q[] = {
        {mfsrc::MF_RATE_CONTROL_SERVICE, "MF_RATE_CONTROL_SERVICE", mfsrc::kIidIMFRateSupport, "IMFRateSupport"},
        {mfsrc::MF_RATE_CONTROL_SERVICE, "MF_RATE_CONTROL_SERVICE", iid_rate_control, "IMFRateControl"},
        {mfsrc::MF_RATE_CONTROL_SERVICE, "MF_RATE_CONTROL_SERVICE", kIidUnknown, "IUnknown"},
        {mr_accel, "MR_VIDEO_ACCELERATION_SERVICE", iid_d3d9mgr, "IDirect3DDeviceManager9"},
        {mr_accel, "MR_VIDEO_ACCELERATION_SERVICE", iid_dxgimgr, "IMFDXGIDeviceManager"},
        {mr_buffer, "MR_BUFFER_SERVICE", iid_2dbuffer, "IMF2DBuffer"},
        {mr_render, "MR_VIDEO_RENDER_SERVICE", kIidUnknown, "IUnknown"},
        {MfGuid{}, "GUID_NULL", mft::IID_IMFTransform, "IMFTransform"},
        {MfGuid{}, "GUID_NULL", kIidUnknown, "IUnknown"},
        {unknown_service, "unknown service", kIidUnknown, "IUnknown"},
        {unknown_service, "unknown service", mfsrc::kIidIMFRateSupport, "IMFRateSupport"},
    };
    const struct {
        MfGuid clsid;
        const char* name;
    } k[] = {{mft::CLSID_CMSH264DecoderMFT, "H264"}, {mft::CLSID_CColorConvertDMO, "CC"}, {mft::CLSID_VideoProcessorMFT, "VP"}};
    std::vector<std::string> got{};
    auto line = [&](const char* fmt, auto... a) {
        char b[256];
        std::snprintf(b, sizeof b, fmt, a...);
        got.push_back(b);
    };
    auto set_xmm2 = [&](float f) {
        u32 bits = 0;
        std::memcpy(&bits, &f, 4);
        cpu.sse.xmm[2].u32_[0] = bits;
        return static_cast<u64>(bits);
    };
    for (const auto& c : k) {
        const auto host = mgr.transforms().host_class(c.clsid);
        ASSERT_TRUE(host.has_value()) << c.name;
        const GuestAddr po = out_ptr();
        const u32 h = (*host)(marshaler, kIidUnknown, po);
        line("%s CoCreateInstance -> %08x", c.name, h);
        if (h != S_OK_HR) continue;
        const GuestAddr u = static_cast<GuestAddr>(rd_ptr(po));
        const MfIface ui = iface_of(u);
        const auto [hg, gs] = qi(ui, u, mfsrc::kIidIMFGetService);
        line("%s QI IMFGetService -> %08x", c.name, hg);
        if (hg == S_OK_HR) {
            auto get = [&](const MfGuid& s, const MfGuid& i, GuestAddr& p) {
                const GuestAddr o = alloc(8);
                (void)marshaler.write_ptr(o, 0x1234);
                const u32 r = hr(MfIface::GetService, gs, 3, {put_guid(s), put_guid(i), o});
                p = static_cast<GuestAddr>(rd_ptr(o));
                return r;
            };
            for (const auto& e : q) {
                GuestAddr p = 0;
                const u32 r = get(e.s, e.i, p);
                line("%s GetService(%s, %s) -> %08x %s", c.name, e.sn, e.in, r,
                     p == 0x1234 ? "untouched" : p ? "set" : "NULL");
                if (r == S_OK_HR && p && p != 0x1234) (void)mgr.table().release(marshaler, p);
            }
            const auto [hrc, rcq] = qi(ui, u, iid_rate_control);
            line("%s QI IMFRateControl -> %08x", c.name, hrc);
            if (hrc == S_OK_HR) (void)mgr.table().release(marshaler, rcq);
            const auto [hrs, rsq] = qi(ui, u, mfsrc::kIidIMFRateSupport);
            line("%s QI IMFRateSupport -> %08x", c.name, hrs);
            if (hrs == S_OK_HR) (void)mgr.table().release(marshaler, rsq);
            GuestAddr b = 0;
            if (get(mfsrc::MF_RATE_CONTROL_SERVICE, kIidUnknown, b) == S_OK_HR && b) {
                line("%s GetService(MF_RATE_CONTROL_SERVICE, IUnknown) identity: %s", c.name,
                     mgr.table().primary_cell(*mgr.table().find(b)->object) == mgr.table().primary_cell(*mgr.table().find(u)->object)
                         ? "same"
                         : "other");
                (void)mgr.table().release(marshaler, b);
            }
            GuestAddr rc = 0;
            if (get(mfsrc::MF_RATE_CONTROL_SERVICE, iid_rate_control, rc) == S_OK_HR && rc) {
                auto get_rate = [&](const char* label) {
                    const GuestAddr t = alloc(4), r = alloc(4);
                    (void)marshaler.write_u32(t, 7);
                    (void)memory.write_bytes(r, reinterpret_cast<const Byte*>(&kNinetyNine), 4);
                    const u32 x = hr(MfIface::RateControl, rc, 4, {t, r});
                    line("%s rate control %s -> %08x thin=%d rate=%.3f", c.name, label, x, static_cast<int>(rd32(t)),
                         static_cast<double>(rd_float(r)));
                    return x;
                };
                auto set_rate = [&](u32 thin, float f) { return hr(MfIface::RateControl, rc, 3, {thin, set_xmm2(f)}); };
                (void)get_rate("GetRate");
                line("%s rate control SetRate(0, 2.0) -> %08x", c.name, set_rate(0, 2.0f));
                (void)get_rate("GetRate after");
                line("%s rate control SetRate(1, -1.0) -> %08x", c.name, set_rate(1, -1.0f));
                line("%s rate control GetRate(NULL, NULL) -> %08x", c.name, hr(MfIface::RateControl, rc, 4, {0, 0}));
                const struct {
                    u32 t;
                    float r;
                } sr[] = {{0, 1000.0f}, {0, -3.0f}, {1, 200.0f}, {1, 0.0f}, {0, 0.0f}, {0, 1.0f}};
                for (const auto& e : sr) {
                    const u32 hs = set_rate(e.t, e.r);
                    const GuestAddr t = alloc(4), r = alloc(4);
                    (void)marshaler.write_u32(t, 7);
                    (void)memory.write_bytes(r, reinterpret_cast<const Byte*>(&kNinetyNine), 4);
                    const u32 hg2 = hr(MfIface::RateControl, rc, 4, {t, r});
                    line("%s rate control SetRate(%d, %.3f) -> %08x then GetRate -> %08x thin=%d rate=%.3f", c.name,
                         static_cast<int>(e.t), static_cast<double>(e.r), hs, hg2, static_cast<int>(rd32(t)),
                         static_cast<double>(rd_float(r)));
                }
                const GuestAddr r = alloc(4), t = alloc(4);
                (void)memory.write_bytes(r, reinterpret_cast<const Byte*>(&kNinetyNine), 4);
                const u32 h1 = hr(MfIface::RateControl, rc, 4, {0, r});
                line("%s rate control GetRate(NULL, &rate) -> %08x rate=%.3f", c.name, h1, static_cast<double>(rd_float(r)));
                (void)marshaler.write_u32(t, 7);
                const u32 h2 = hr(MfIface::RateControl, rc, 4, {t, 0});
                line("%s rate control GetRate(&thin, NULL) -> %08x thin=%d", c.name, h2, static_cast<int>(rd32(t)));
                (void)mgr.table().release(marshaler, rc);
            }
            line("%s GetService(out NULL) -> %08x", c.name,
                 hr(MfIface::GetService, gs, 3, {put_guid(mfsrc::MF_RATE_CONTROL_SERVICE), put_guid(mfsrc::kIidIMFRateSupport), 0}));
            (void)mgr.table().release(marshaler, gs);
        }
        (void)mgr.table().release(marshaler, u);
    }
    EXPECT_EQ(got, rec.section("MFT GetService"));
}

INSTANTIATE_TEST_SUITE_P(, MfM6RateComponents, ::testing::Bool(), bits_name);

}  // namespace
