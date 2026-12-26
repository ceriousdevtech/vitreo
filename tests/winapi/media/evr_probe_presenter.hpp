// SPDX-License-Identifier: LGPL-2.1-only
//
// The probe presenter of
// tools/oracle_probe/mf_m6_renderer_sections.c (RpPres: IMFVideoPresenter,
// IMFVideoDeviceID, IMFTopologyServiceLookupClient, IMFGetService, every call
// logged as rp_logf logs it; InitServicePointers makes the recorded lookups,
// INVALIDATEMEDIATYPE lists the mixer's output types and sets RGB32,
// PROCESSINPUTNOTIFY pulls frames into D3D9 surface samples, ENDOFSTREAM
// notifies EC_COMPLETE once) as four fake guest objects, for any fixture
// derived from MfPlatformFixture: the standalone EVR sink fixtures of
// test_evr_plugins.cpp and the Media Session fixtures of
// test_mf_renderer_sessions.cpp. Every call the EVR makes on it may come from
// a work-queue thread, so it uses only the Marshaler it is called with (never
// the fixture's CPU) and guards its log and its surfaces.
#pragma once

#include "mf_platform_fixture.hpp"

#include "winapi/media/evr/dxva2_device_manager.hpp"
#include "winapi/media/evr/evr_d3d9_samples.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_image_layout.hpp"  // kD3dfmtX8R8G8B8
#include "winapi/media/mfplat/mf_media_type_convert.hpp"
#include "vitreo/graphics_iids.hpp"

#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace vitreo::winapi::mftest::evrprobe {

namespace ms = vitreo::winapi::mfsession;

inline constexpr MfGuid kIidD3D9Device = kIID_IDirect3DDevice9;
inline constexpr MfGuid kIidD3D9Surface = kIID_IDirect3DSurface9;
inline const MfGuid kIidUnknown = MfObjectTable::iid(MfIface::Unknown);

// IMFTransform slots (mftransform.h).
enum : u32 {
    kLimits = 3, kCount, kIds, kInInfo, kOutInfo, kAttrs, kInAttrs, kOutAttrs, kDelete, kAdd, kInAvail, kOutAvail,
    kSetIn, kSetOut, kInCur, kOutCur, kInStatus, kOutStatus, kBounds, kEvent, kMessage, kInput, kOutput,
};

inline std::string hex8(u32 v) {
    char b[16];
    std::snprintf(b, sizeof b, "%08x", v);
    return b;
}

/// rp_logf: a repeat of the last entry is counted (" xN") instead of added.
struct ProbeLog {
    std::vector<std::string> entries;
    std::string last;
    int repeat{0};
    void end_repeat() {
        if (repeat > 1 && !entries.empty()) entries.back() += " x" + std::to_string(repeat);
        repeat = 0;
    }
    void add(const std::string& e) {
        if (repeat && e == last) {
            ++repeat;
            return;
        }
        end_repeat();
        entries.push_back(e);
        last = e;
        repeat = 1;
    }
};

inline std::string probe_iid(const MfGuid& g) {
    static const std::vector<std::pair<MfGuid, const char*>> names = {
        {MfObjectTable::iid(MfIface::Unknown), "IID_IUnknown"},
        {ms::IID_IMFVideoPresenter, "IID_IMFVideoPresenter"},
        {ms::IID_IMFClockStateSink, "IID_IMFClockStateSink"},
        {ms::IID_IMFVideoDeviceID, "IID_IMFVideoDeviceID"},
        {ms::IID_IMFTopologyServiceLookupClient, "IID_IMFTopologyServiceLookupClient"},
        {ms::IID_IMFGetService, "IID_IMFGetService"},
        {ms::IID_IMFTransform, "IID_IMFTransform"},
        {ms::IID_IMFVideoDisplayControl, "IID_IMFVideoDisplayControl"},
        {ms::IID_IMFQualityAdvise, "IID_IMFQualityAdvise"},
        {ms::IID_IDirect3DDeviceManager9, "IID_IDirect3DDeviceManager9"},
        {ms::IID_IMFClock, "IID_IMFClock"},
        {ms::IID_IMediaEventSink, "IID_IMediaEventSink"},
        {ms::IID_IMFVideoRenderer, "IID_IMFVideoRenderer"},
        {ms::IID_IMFMediaSink, "IID_IMFMediaSink"},
        {ms::IID_IMFVideoMixerControl, "IID_IMFVideoMixerControl"},
        {ms::IID_IMFVideoMixerControl2, "IID_IMFVideoMixerControl2"},
        {ms::IID_IMFAttributes, "IID_IMFAttributes"},
        {ms::IID_IMFRateSupport, "IID_IMFRateSupport"},
        {ms::MR_VIDEO_RENDER_SERVICE, "MR_VIDEO_RENDER_SERVICE"},
        {ms::MR_VIDEO_MIXER_SERVICE, "MR_VIDEO_MIXER_SERVICE"},
        {ms::MR_VIDEO_ACCELERATION_SERVICE, "MR_VIDEO_ACCELERATION_SERVICE"},
        {mfguid::MFVideoFormat_RGB32, "MFVideoFormat_RGB32"},
        {mfguid::MFVideoFormat_NV12, "MFVideoFormat_NV12"},
    };
    for (const auto& [id, n] : names)
        if (id == g) return n;
    // mf_probe_common.h guid_name: the FOURCC base GUIDs.
    const MfGuid base = mf_guid(0, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
    if (g.data2 == base.data2 && g.data3 == base.data3 && g.data4 == base.data4) {
        if (g.data1 == 0x32595559u) return "MFVideoFormat_YUY2";
        if (g.data1 < 0x10000) return "base-tag-" + std::to_string(g.data1);
    }
    char b[48];
    std::snprintf(b, sizeof b, "{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", g.data1, g.data2, g.data3, g.data4[0],
                  g.data4[1], g.data4[2], g.data4[3], g.data4[4], g.data4[5], g.data4[6], g.data4[7]);
    return b;
}

inline const char* vp_message_name(u32 v) {
    static const char* const n[] = {"MFVP_MESSAGE_FLUSH",          "MFVP_MESSAGE_INVALIDATEMEDIATYPE",
                                    "MFVP_MESSAGE_PROCESSINPUTNOTIFY", "MFVP_MESSAGE_BEGINSTREAMING",
                                    "MFVP_MESSAGE_ENDSTREAMING",   "MFVP_MESSAGE_ENDOFSTREAM",
                                    "MFVP_MESSAGE_STEP",           "MFVP_MESSAGE_CANCELSTEP"};
    return v < 8 ? n[v] : "?";
}

template <class Base>
class EvrProbeKit : public Base {
protected:
    using Base::alloc;
    using Base::fake;
    using Base::fill;
    using Base::is64;
    using Base::make_fake;
    using Base::marshaler;
    using Base::mgr;

    struct Surface {
        u32 w{0}, h{0}, format{0};
        i32 pitch{0};
        GuestAddr bits{0};
        u32 locks{0};
    };

    struct Probe {
        GuestAddr pres{0}, devid{0}, lc{0}, gs{0}, tp{0}, rs{0};
        /// answer_rates: IMFRateSupport answered "no limits" (RpPres
        /// answer_rates), each call logged.
        bool answer_rates{false};
        /// mixer_constrict: after negotiating, the mixer's CanConstrict and
        /// IsInTrustedVideoMode (RpPres probe_mixer_constrict).
        bool mixer_constrict{false};
        /// answer_trusted: IEVRTrustedVideoPlugin answered (RpPres
        /// answer_trusted / t_mode / t_can / t_*_hr), each call logged.
        bool answer_trusted{false};
        u32 t_mode{1}, t_can{0}, t_mode_hr{0}, t_can_hr{0};
        std::mutex mu;  ///< guards log (the EVR calls from its queues)
        ProbeLog log;
        bool bad_device_id{false};
        GuestAddr mixer{0}, events{0}, clock{0}, dm{0};
        bool typed{false};
        bool notified_complete{false};
        u32 out_w{0}, out_h{0};
        u32 outputs{0};
        i64 first_out{0};
        i64 last_out{0}, last_dur{0};  ///< the newest mixer output's time and duration
        bool eos_seen{false};          ///< MFVP_MESSAGE_ENDOFSTREAM arrived
        GuestAddr pull_surface{0};  ///< the pull target, made once per size
        void add(const std::string& e) {
            std::lock_guard<std::mutex> lock(mu);
            log.add(e);
        }
    };

    // ---- guest Direct3D 9 surfaces --------------------------------------------
    /// A guest IDirect3DSurface9 (GetDesc 12, LockRect 13, UnlockRect 14)
    /// over @p bytes of guest memory at @p pitch.
    GuestAddr make_surface(u32 w, u32 h, u32 format, i32 pitch, usize bytes) {
        const GuestAddr s = make_fake({kIidD3D9Surface});
        const GuestAddr bits = alloc(bytes);
        fill(bits, bytes, 0);
        {
            std::lock_guard<std::mutex> lock(surfaces_mu);
            surfaces[s] = Surface{w, h, format, pitch, bits, 0};
        }
        fake(s).slots[12] = [this, s](Marshaler& m, const u64* a, usize) -> u32 {
            const Surface d = surface(s);
            const u32 v[8] = {d.format, 1, 0, 0, 0, 0, d.w, d.h};
            for (u32 i = 0; i < 8; ++i) (void)m.write_u32(static_cast<GuestAddr>(a[1]) + 4 * i, v[i]);
            return S_OK_HR;
        };
        fake(s).slots[13] = [this, s](Marshaler& m, const u64* a, usize) -> u32 {
            Surface d;
            {
                std::lock_guard<std::mutex> lock(surfaces_mu);
                ++surfaces.at(s).locks;
                d = surfaces.at(s);
            }
            (void)m.write_u32(static_cast<GuestAddr>(a[1]), static_cast<u32>(d.pitch));
            (void)m.write_ptr(static_cast<GuestAddr>(a[1]) + (m.cpu_is_64bit() ? 8 : 4), d.bits);
            return S_OK_HR;
        };
        fake(s).slots[14] = [this, s](Marshaler&, const u64*, usize) -> u32 {
            std::lock_guard<std::mutex> lock(surfaces_mu);
            --surfaces.at(s).locks;
            return S_OK_HR;
        };
        return s;
    }
    Surface surface(GuestAddr s) {
        std::lock_guard<std::mutex> lock(surfaces_mu);
        return surfaces.at(s);
    }
    /// MFCreateVideoSampleFromSurface(@p surface) with sample time @p time.
    GuestAddr surface_sample(Marshaler& m, GuestAddr surface, i64 time) {
        const GuestAddr out = alloc(8);
        EXPECT_EQ(mf_create_video_sample_from_surface(mgr, m, surface, out), S_OK_HR);
        const GuestAddr s = static_cast<GuestAddr>(m.read_ptr(out).value_or(0));
        const u64 t = static_cast<u64>(time);
        const std::vector<u64> a = m.cpu_is_64bit() ? std::vector<u64>{s, t} : std::vector<u64>{s, t & 0xFFFFFFFFu, t >> 32};
        EXPECT_EQ(mgr.runtime().call(m, s, 36 /* SetSampleTime */, a.data(), a.size()), S_OK_HR);
        return s;
    }
    GuestAddr surface_sample(GuestAddr surface, i64 time) { return surface_sample(marshaler, surface, time); }
    /// DXVA2CreateDirect3DDeviceManager9; its reset token in @p token_out.
    GuestAddr new_manager(u32* token_out = nullptr) {
        const GuestAddr token = alloc(4), out = alloc(8);
        EXPECT_EQ(mf_dxva2_create_device_manager9(mgr, marshaler, token, out), S_OK_HR);
        if (token_out) *token_out = marshaler.read_u32(token).value_or(0);
        return static_cast<GuestAddr>(marshaler.read_ptr(out).value_or(0));
    }
    /// A guest IDirect3DDevice9 whose CreateOffscreenPlainSurface (slot 36)
    /// hands out make_surface surfaces of the asked size and format.
    GuestAddr make_device() {
        const GuestAddr dev = make_fake({kIidD3D9Device});
        fake(dev).slots[36] = [this](Marshaler& m, const u64* a, usize) -> u32 {
            const u32 w = static_cast<u32>(a[1]), h = static_cast<u32>(a[2]);
            const i32 pitch = static_cast<i32>((w * 4 + 15) & ~15u);
            const GuestAddr sf = make_surface(w, h, static_cast<u32>(a[3]), pitch, static_cast<usize>(pitch) * h * 2);
            return m.write_ptr(static_cast<GuestAddr>(a[5]), sf).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        return dev;
    }

    // ---- the probe presenter ---------------------------------------------------
    /// @p with_device: the presenter's device manager holds a guest
    /// Direct3D 9 device (the probe's own D3D9Ex device, "plugins probe
    /// presenter" bookkeeping rows), so the EVR's sample allocator makes
    /// surface samples for a decoder.
    std::shared_ptr<Probe> probe_presenter(bool with_device = false) {
        auto p = std::make_shared<Probe>();
        p->pres = make_fake();
        p->devid = make_fake();
        p->lc = make_fake();
        p->gs = make_fake();
        u32 token = 0;
        p->dm = new_manager(&token);
        if (with_device) {
            const GuestAddr dev = make_device();
            const u64 args[3] = {p->dm, dev, token};
            EXPECT_EQ(mgr.runtime().call(marshaler, p->dm, 3 /* ResetDevice */, args, 3), S_OK_HR);
        }
        Probe* c = p.get();
        auto qi_as = [this, c](const char* via) {
            return [this, c, via](Marshaler& m, const u64* a, usize) -> u32 { return probe_qi(*c, m, a[1], a[2], via); };
        };
        fake(p->pres).slots[0] = qi_as("presenter");
        fake(p->devid).slots[0] = qi_as("deviceid");
        fake(p->lc).slots[0] = qi_as("lookupclient");
        fake(p->gs).slots[0] = qi_as("getservice");
        p->tp = make_fake();
        fake(p->tp).slots[0] = qi_as("trusted");
        // IEVRTrustedVideoPlugin (evr.h): IsInTrustedVideoMode 3,
        // CanConstrict 4, SetConstriction 5, DisableImageExport 6.
        auto answer = [c](const char* text, u32 Probe::*v, u32 Probe::*h) {
            return [c, text, v, h](Marshaler& m, const u64* a, usize) -> u32 {
                c->add(text);
                if (a[1]) (void)m.write_u32(static_cast<GuestAddr>(a[1]), c->*v);
                return c->*h;
            };
        };
        fake(p->tp).slots[3] = answer("IsInTrustedVideoMode", &Probe::t_mode, &Probe::t_mode_hr);
        fake(p->tp).slots[4] = answer("CanConstrict", &Probe::t_can, &Probe::t_can_hr);
        fake(p->tp).slots[5] = [c](Marshaler&, const u64* a, usize) -> u32 {
            c->add("SetConstriction(" + std::to_string(static_cast<u32>(a[1])) + ")");
            return S_OK_HR;
        };
        fake(p->tp).slots[6] = [c](Marshaler&, const u64* a, usize) -> u32 {
            c->add(std::string("DisableImageExport(") + (static_cast<u32>(a[1]) ? "1" : "0") + ")");
            return S_OK_HR;
        };
        p->rs = make_fake();
        fake(p->rs).slots[0] = qi_as("ratesupport");
        // IMFRateSupport (mfidl.h): GetSlowestRate 3, GetFastestRate 4
        // (MFRATE_DIRECTION, BOOL fThin, float*), IsRateSupported 5 (BOOL,
        // float, float*): slowest 0, fastest +-FLT_MAX, any rate supported.
        auto limit = [c](bool fastest) {
            return [c, fastest](Marshaler& m, const u64* a, usize) -> u32 {
                const bool fwd = static_cast<u32>(a[1]) == 0;
                c->add(std::string(fastest ? "GetFastestRate(" : "GetSlowestRate(") + (fwd ? "forward" : "reverse") +
                       ",thin=" + (static_cast<u32>(a[2]) ? "1" : "0") + ")");
                const GuestAddr out = static_cast<GuestAddr>(a[3]);
                if (out == 0) return E_POINTER_HR;
                const float v = fastest ? (fwd ? 3.402823466e+38f : -3.402823466e+38f) : 0.0f;
                u32 bits = 0;
                std::memcpy(&bits, &v, 4);
                (void)m.write_u32(out, bits);
                return S_OK_HR;
            };
        };
        fake(p->rs).slots[3] = limit(false);
        fake(p->rs).slots[4] = limit(true);
        fake(p->rs).slots[5] = [c](Marshaler& m, const u64* a, usize) -> u32 {
            const u32 bits = static_cast<u32>(a[2]);
            float r = 0;
            std::memcpy(&r, &bits, 4);
            const GuestAddr near = static_cast<GuestAddr>(a[3]);
            char b[96];
            std::snprintf(b, sizeof b, "IsRateSupported(thin=%d,%g,%s)", static_cast<u32>(a[1]) ? 1 : 0, static_cast<double>(r),
                          near ? "nearest" : "NULL");
            c->add(b);
            if (near) (void)m.write_u32(near, bits);
            return S_OK_HR;
        };
        auto clockf = [c](const char* text) {
            return [c, text](Marshaler&, const u64*, usize) -> u32 {
                c->add(text);
                return S_OK_HR;
            };
        };
        fake(p->pres).slots[3] = [c](Marshaler& m, const u64* a, usize) -> u32 {
            const u64 off = m.cpu_is_64bit() ? a[2] : (a[3] | (a[4] << 32));
            c->add(off == 0x7fffffffffffffffull ? "OnClockStart(current)" : "OnClockStart(offset)");
            return S_OK_HR;
        };
        fake(p->pres).slots[4] = clockf("OnClockStop");
        fake(p->pres).slots[5] = clockf("OnClockPause");
        fake(p->pres).slots[6] = clockf("OnClockRestart");
        fake(p->pres).slots[7] = [c](Marshaler& m, const u64* a, usize) -> u32 {
            // OnClockSetRate(MFTIME, float): the float after the time.
            const u32 bits = static_cast<u32>(m.cpu_is_64bit() ? a[2] : a[3]);
            float r = 0;
            std::memcpy(&r, &bits, 4);
            char b[48];
            std::snprintf(b, sizeof b, "OnClockSetRate(%g)", static_cast<double>(r));
            c->add(b);
            return S_OK_HR;
        };
        fake(p->pres).slots[8] = [this, c](Marshaler& m, const u64* a, usize) -> u32 {
            const u32 msg = static_cast<u32>(a[1]);
            if (msg == 6) c->add(std::string("ProcessMessage(") + vp_message_name(msg) + "," + std::to_string(static_cast<u32>(a[2])) + ")");
            else c->add(std::string("ProcessMessage(") + vp_message_name(msg) + ")");
            if (msg == 1) probe_negotiate(*c, m);
            if (msg == 2) probe_pull(*c, m);
            if (msg == 5) c->eos_seen = true;
            if (msg == 5 && c->events && !c->notified_complete) {
                c->notified_complete = true;
                const u64 args[4] = {c->events, 1 /* EC_COMPLETE */, 0, 0};
                c->add("Notify(EC_COMPLETE) " + hex8(mgr.runtime().call(m, c->events, 3, args, 4)));
            }
            return S_OK_HR;
        };
        fake(p->devid).slots[3] = [c](Marshaler& m, const u64* a, usize) -> u32 {
            c->add("GetDeviceID");
            return MfAttributeStore::write_guid(m, static_cast<GuestAddr>(a[1]), c->bad_device_id ? kIidUnknown : kIidD3D9Device)
                       ? S_OK_HR
                       : E_POINTER_HR;
        };
        fake(p->lc).slots[3] = [this, c](Marshaler& m, const u64* a, usize) -> u32 {
            c->add("InitServicePointers");
            const GuestAddr lk = static_cast<GuestAddr>(a[1]);
            drop(m, c->clock);
            drop(m, c->mixer);
            drop(m, c->events);
            c->clock = probe_lookup(*c, m, lk, 5, 0, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFClock, 1);
            c->mixer = probe_lookup(*c, m, lk, 5, 0, ms::MR_VIDEO_MIXER_SERVICE, ms::IID_IMFTransform, 1);
            c->events = probe_lookup(*c, m, lk, 5, 0, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMediaEventSink, 1);
            drop_now(m, probe_lookup(*c, m, lk, 5, 0, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFTransform, 1));
            drop_now(m, probe_lookup(*c, m, lk, 5, 1, ms::MR_VIDEO_MIXER_SERVICE, ms::IID_IMFTransform, 1));
            drop_now(m, probe_lookup(*c, m, lk, 4, 0, ms::MR_VIDEO_MIXER_SERVICE, ms::IID_IMFTransform, 1));
            drop_now(m, probe_lookup(*c, m, lk, 5, 0, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoRenderer, 1));
            drop_now(m, probe_lookup(*c, m, lk, 5, 0, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFMediaSink, 1));
            drop_now(m, probe_lookup(*c, m, lk, 5, 0, ms::MR_VIDEO_ACCELERATION_SERVICE, ms::IID_IDirect3DDeviceManager9, 1));
            drop_now(m, probe_lookup(*c, m, lk, 5, 0, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFClock, 0));
            return S_OK_HR;
        };
        fake(p->lc).slots[4] = [this, c](Marshaler& m, const u64*, usize) -> u32 {
            c->add("ReleaseServicePointers");
            drop(m, c->clock);
            drop(m, c->mixer);
            drop(m, c->events);
            return S_OK_HR;
        };
        fake(p->gs).slots[3] = [this, c](Marshaler& m, const u64* a, usize) -> u32 {
            MfGuid svc{}, iid{};
            (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), svc);
            (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[2]), iid);
            c->add("GetService(" + probe_iid(svc) + "," + probe_iid(iid) + ")");
            const GuestAddr out = static_cast<GuestAddr>(a[3]);
            if (out == 0) return E_POINTER_HR;
            (void)m.write_ptr(out, 0);
            if (iid == ms::IID_IDirect3DDeviceManager9 && c->dm &&
                (svc == ms::MR_VIDEO_ACCELERATION_SERVICE || svc == ms::MR_VIDEO_RENDER_SERVICE))
                return mgr.runtime().query(m, c->dm, a[2], out);
            if (svc == ms::MR_VIDEO_RENDER_SERVICE) return probe_qi(*c, m, a[2], out, "service");
            return 0xC00D36BAu;
        };
        return p;
    }
    u32 probe_qi(Probe& c, Marshaler& m, u64 riid, u64 out, const char* via) {
        MfGuid iid{};
        (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(riid), iid);
        GuestAddr to = 0;
        if (iid == kIidUnknown || iid == ms::IID_IMFVideoPresenter || iid == ms::IID_IMFClockStateSink) to = c.pres;
        else if (iid == ms::IID_IMFVideoDeviceID) to = c.devid;
        else if (iid == ms::IID_IMFTopologyServiceLookupClient) to = c.lc;
        else if (iid == ms::IID_IMFGetService) to = c.gs;
        else if (iid == ms::kIidEvrTrustedVideoPlugin && c.answer_trusted) to = c.tp;
        else if (iid == ms::IID_IMFRateSupport && c.answer_rates) to = c.rs;
        (void)m.write_ptr(static_cast<GuestAddr>(out), to);
        if (to == 0) {
            c.add(std::string("QI(") + via + ") " + probe_iid(iid) + " no");
            return E_NOINTERFACE_HR;
        }
        if (iid != kIidUnknown) c.add(std::string("QI(") + via + ") " + probe_iid(iid));
        ++fake(to).refs;
        return S_OK_HR;
    }
    GuestAddr probe_lookup(Probe& c, Marshaler& m, GuestAddr lk, u32 type, u32 index, const MfGuid& svc, const MfGuid& iid,
                           u32 want) {
        const GuestAddr objs = alloc(16), pn = alloc(4), ps = alloc(16), pi = alloc(16);
        (void)m.write_ptr(objs, 0);
        (void)m.write_u32(pn, want);
        (void)MfAttributeStore::write_guid(m, ps, svc);
        (void)MfAttributeStore::write_guid(m, pi, iid);
        const u64 args[7] = {lk, type, index, ps, pi, objs, pn};
        const u32 h = mgr.runtime().call(m, lk, 3, args, 7);
        char b[256];
        std::snprintf(b, sizeof b, "LookupService(%s,%u,%s,%s) %08x n=%u", type == 5 ? "GLOBAL" : "ALL", index,
                      probe_iid(svc).c_str(), probe_iid(iid).c_str(), h, m.read_u32(pn).value_or(0));
        c.add(b);
        return h == S_OK_HR ? static_cast<GuestAddr>(m.read_ptr(objs).value_or(0)) : 0;
    }
    void drop(Marshaler& m, GuestAddr& p) {
        if (p) (void)mgr.runtime().release(m, p);
        p = 0;
    }
    void drop_now(Marshaler& m, GuestAddr p) { drop(m, p); }
    void drop(GuestAddr& p) { drop(marshaler, p); }
    void drop_now(GuestAddr p) { drop(marshaler, p); }
    void probe_negotiate(Probe& c, Marshaler& m) {
        if (!c.mixer) {
            c.add("negotiate: no mixer");
            return;
        }
        std::string subs;
        GuestAddr pick = 0;
        for (u32 i = 0; i < 16; ++i) {
            const GuestAddr o = alloc(8);
            (void)m.write_ptr(o, 0);
            const u64 args[4] = {c.mixer, 0, i, o};
            const u32 h = mgr.runtime().call(m, c.mixer, kOutAvail, args, 4);
            if (h != S_OK_HR) {
                subs += (subs.empty() ? "" : ",") + std::string("[") + std::to_string(i) + "]" + hex8(h);
                break;
            }
            const GuestAddr t = static_cast<GuestAddr>(m.read_ptr(o).value_or(0));
            const auto items = mgr.table().template find_as<MfAttributeObject>(t)->attrs.items();
            const MfGuid sub = mfconv::get_guid(items, mfguid::MF_MT_SUBTYPE).value_or(MfGuid{});
            subs += (subs.empty() ? "" : ",") + probe_iid(sub);
            if (i == 0) {
                const u64 fs = mfconv::get_u64(items, mfguid::MF_MT_FRAME_SIZE).value_or(0);
                subs += "(" + std::to_string(fs >> 32) + "x" + std::to_string(fs & 0xFFFFFFFFu) + ")";
            }
            if (!pick && sub == mfguid::MFVideoFormat_RGB32) {
                pick = t;
                const u64 fs = mfconv::get_u64(items, mfguid::MF_MT_FRAME_SIZE).value_or(0);
                c.out_w = static_cast<u32>(fs >> 32);
                c.out_h = static_cast<u32>(fs);
            } else {
                drop_now(m, t);
            }
        }
        c.add("mixer output types " + subs);
        if (pick) {
            const u64 t1[4] = {c.mixer, 0, pick, 1};
            c.add("mixer SetOutputType(test) " + hex8(mgr.runtime().call(m, c.mixer, kSetOut, t1, 4)));
            const u64 t2[4] = {c.mixer, 0, pick, 0};
            const u32 h = mgr.runtime().call(m, c.mixer, kSetOut, t2, 4);
            c.add("mixer SetOutputType " + hex8(h));
            c.typed = h == S_OK_HR;
            drop_now(m, pick);
        }
        if (c.mixer_constrict) {
            const GuestAddr o = alloc(8);
            (void)m.write_ptr(o, 0);
            const GuestAddr iid = alloc(16);
            (void)MfAttributeStore::write_guid(m, iid, ms::kIidEvrTrustedVideoPlugin);
            const u32 qh = mgr.runtime().query(m, c.mixer, iid, o);
            const GuestAddr t = qh == S_OK_HR ? static_cast<GuestAddr>(m.read_ptr(o).value_or(0)) : 0;
            if (t) {
                const GuestAddr y = alloc(4), z = alloc(4);
                (void)m.write_u32(y, 7);
                (void)m.write_u32(z, 7);
                const u64 a1[2] = {t, y}, a2[2] = {t, z};
                const u32 h1 = mgr.runtime().call(m, t, 4 /* CanConstrict */, a1, 2);
                const u32 h2 = mgr.runtime().call(m, t, 3 /* IsInTrustedVideoMode */, a2, 2);
                c.add("typed mixer CanConstrict " + hex8(h1) + " " + std::to_string(static_cast<i32>(m.read_u32(y).value_or(0))) +
                      " IsInTrustedVideoMode " + hex8(h2) + " " + std::to_string(static_cast<i32>(m.read_u32(z).value_or(0))));
                drop_now(m, t);
            } else {
                c.add("typed mixer QI trusted " + hex8(qh));
            }
        }
    }
    void probe_pull(Probe& c, Marshaler& m) {
        if (!c.mixer || !c.typed) {
            c.add("pull: not ready");
            return;
        }
        for (;;) {
            const i32 pitch = static_cast<i32>(c.out_w * 4);
            if (c.pull_surface) {
                const Surface d = surface(c.pull_surface);
                if (d.w != c.out_w || d.h != c.out_h) c.pull_surface = 0;
            }
            if (!c.pull_surface)
                c.pull_surface = make_surface(c.out_w, c.out_h, kD3dfmtX8R8G8B8, pitch, static_cast<usize>(pitch) * c.out_h);
            const GuestAddr s = surface_sample(m, c.pull_surface, -1);
            const GuestAddr b = alloc(32);
            fill(b, 32, 0);
            (void)m.write_ptr(b + (m.cpu_is_64bit() ? 8 : 4), s);
            const GuestAddr st = alloc(4);
            const u64 args[5] = {c.mixer, 0, 1, b, st};
            const u32 h = mgr.runtime().call(m, c.mixer, kOutput, args, 5);
            c.add("mixer ProcessOutput " + hex8(h));
            if (h == S_OK_HR) {
                const GuestAddr tm = alloc(8);
                const u64 ga[2] = {s, tm};
                if (mgr.runtime().call(m, s, 35 /* GetSampleTime */, ga, 2) == S_OK_HR) {
                    c.last_out = static_cast<i64>(m.read_u64(tm).value_or(0));
                    if (c.outputs == 0) c.first_out = c.last_out;
                }
                ++c.outputs;
                if (mgr.runtime().call(m, s, 37 /* GetSampleDuration */, ga, 2) == S_OK_HR)
                    c.last_dur = static_cast<i64>(m.read_u64(tm).value_or(0));
            }
            (void)mgr.runtime().release(m, s);
            if (h != S_OK_HR) return;
        }
    }
    /// The probe's rp_flush: the log as "<tag> call: <entry>" rows (or
    /// "<tag> calls: none"), then cleared.
    void flush_probe_log(Probe& c, const std::string& tag, std::vector<std::string>& out) {
        std::lock_guard<std::mutex> lock(c.mu);
        c.log.end_repeat();
        if (c.log.entries.empty()) out.push_back(tag + " calls: none");
        for (const auto& e : c.log.entries) out.push_back(tag + " call: " + e);
        c.log = ProbeLog{};
    }
    void release_probe(Probe& c) {
        drop(c.clock);
        drop(c.mixer);
        drop(c.events);
        drop(c.dm);
    }

    std::mutex surfaces_mu;
    std::map<GuestAddr, Surface> surfaces;
};

}  // namespace vitreo::winapi::mftest::evrprobe
