// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mft/mft_companions.hpp"

#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_d3d11_bridge.hpp"
#include "winapi/media/mfplat/mf_dxgi_guids.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mft/mft_constants.hpp"

#include <atomic>
#include <cstdio>

namespace vitreo::winapi::inline mft {

using namespace mft;

namespace {

// IMFQualityAdvise(2) (mfidl.h).
enum : u32 { kSetDropMode = 3, kSetQualityLevel, kGetDropMode, kGetQualityLevel, kDropTime, kNotifyQualityEvent };
// IMFRealTimeClient / IMFRealTimeClientEx.
enum : u32 { kRegisterThreads = 3, kUnregisterThreads, kSetWorkQueue };
// IMFDXGIDeviceManager: OpenDeviceHandle 6, CloseDeviceHandle 3.
// IDirect3DDeviceManager9: OpenDeviceHandle 4, CloseDeviceHandle 5.
enum : u32 { kDxgiClose = 3, kDxgiOpen = 6, kD3d9Open = 4, kD3d9Close = 5 };

bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

}  // namespace

u32 mft_quality_advise_call(const MftVideoProfile& p, u32 slot, Marshaler& m) {
    switch (slot) {
        case kSetDropMode:
        case kSetQualityLevel:
            // H.264 "SetDropMode(0..6) -> 80004005"; HEVC "-> 80004003".
            return p.quality_advise_fails ? kEFail : kEPointer;
        case kGetDropMode:
        case kGetQualityLevel:
            if (m.arg_ptr(1) == 0) return kEInvalidArg;  // "GetDropMode(NULL) -> 80070057"
            if (p.quality_advise_fails) return kEFail;   // "H264 GetDropMode initial -> 80004005" (untouched)
            (void)m.write_u32(m.arg_ptr(1), 0);          // "HEVC GetDropMode initial -> 00000000 0"
            return kSOk;
        case kDropTime:
            return p.quality_advise_fails ? kEFail : kMfEDropTimeNotSupported;  // "HEVC DropTime(0) -> c00da02a"
        case kNotifyQualityEvent:
            if (m.arg_ptr(1) == 0) return kEPointer;  // deviation: an access violation on Windows
            if (m.arg_ptr(2) == 0) return kEPointer;
            (void)m.write_u32(m.arg_ptr(2), 0);  // "NotifyQualityEvent(MEQualityNotify) -> 00000000 flags=0"
            return kSOk;
        default:
            return kENotImpl;
    }
}

u32 mft_realtime_call(const MftVideoProfile& p, MfIface iface, u32 slot, Marshaler& m) {
    const bool ex = iface == MfIface::RealTimeClientEx;
    switch (slot) {
        case kRegisterThreads: {
            u32 task = 0;
            if (ex) {
                const GuestAddr pt = m.arg_ptr(1);
                if (pt == 0) return kEPointer;  // deviation: an access violation on Windows
                task = m.read_u32(pt).value_or(0);
            } else {
                task = m.arg32(1);
            }
            // "RegisterThreads(0, Playback) -> 80070057", "(1, Audio) -> 00000000",
            // "(0, NULL) -> 80070057", "RegisterThreadsEx(7, Playback, 2) -> 00000000 task=7".
            if (task == 0 || m.arg_ptr(2) == 0) return kEInvalidArg;
            return kSOk;
        }
        case kUnregisterThreads:
            return kSOk;  // "UnregisterThreads -> 00000000", "twice -> 00000000"
        case kSetWorkQueue:
            if (ex) return kENotImpl;  // "SetWorkQueueEx(STANDARD, 0) -> 80004001"
            return p.set_work_queue_supported ? kSOk : kENotImpl;
        default:
            return kENotImpl;
    }
}

u32 mft_get_service_call(MftServices kind, MfObjectTable& table, u32 slot, Marshaler& m) {
    if (slot != 3) return kENotImpl;
    // GetService(REFGUID guidService, REFIID riid, LPVOID* ppvObject).
    const GuestAddr out = m.arg_ptr(3);
    if (out == 0) return kEPointer;  // "GetService(out NULL) -> 80004003"
    if (kind == MftServices::NoServices) return kMfEUnsupportedService;  // "-> c00d36ba untouched"
    const GuestAddr service = m.arg_ptr(1);
    bool rate_control = false;
    if (service != 0) {
        auto g = m.read_struct<MfGuid>(service);
        rate_control = g.is_ok() && g.value() == mft::MF_RATE_CONTROL_SERVICE;
    }
    if (rate_control)
        return table.query_interface(m, m.arg_ptr(0), m.arg_ptr(2), out);
    (void)m.write_ptr(out, 0);
    return kMfEUnsupportedService;  // "-> c00d36ba NULL"
}

u32 mft_probe_d3d_manager(const MftVideoProfile& p, MfRuntime& rt, Marshaler& m, GuestAddr manager, GuestAddr& kept,
                          MftD3DAttach* attach) {
    const GuestAddr scratch = rt.task_alloc(48);
    if (scratch == 0) return kEOutOfMemory;
    const GuestAddr riid = scratch, out = scratch + 16, handle = scratch + 32;
    u32 result = kEFail;
    bool opened = false;
    bool answered = false;
    bool accepted = false;
    // One QueryInterface + n OpenDeviceHandle calls on the interface @p iid.
    auto round = [&](const MfGuid& iid, u32 open_slot, u32 close_slot, int opens) -> bool {
        (void)MfAttributeStore::write_guid(m, riid, iid);
        (void)m.write_ptr(out, 0);
        if (rt.query(m, manager, riid, out) != kSOk) return false;
        const GuestAddr face = static_cast<GuestAddr>(m.read_ptr(out).value_or(0));
        if (face == 0) return false;
        answered = true;
        for (int i = 0; i < opens; ++i) {
            (void)m.write_ptr(handle, 0);
            const u64 a[2] = {face, handle};
            const u32 hr = rt.call(m, face, open_slot, a, 2);
            result = hr;
            if (!failed(hr)) {
                opened = true;
                const u64 h = m.read_ptr(handle).value_or(0);
                if (attach != nullptr && rt.services.d3d11 && open_slot == kDxgiOpen) {
                    // GetVideoService(h, IID_ID3D11Device): a Vitreo device takes D3D mode.
                    (void)MfAttributeStore::write_guid(m, riid, mfdxgi::kIidID3D11Device);
                    (void)m.write_ptr(out, 0);
                    const u64 g[4] = {face, h, riid, out};
                    const GuestAddr dev = rt.call(m, face, 4, g, 4) == kSOk
                                              ? static_cast<GuestAddr>(m.read_ptr(out).value_or(0))
                                              : 0;
                    const bool ours = dev != 0 && rt.services.d3d11->device_of(dev) != 0;
                    (void)rt.release(m, dev);
                    if (ours) {
                        attach->manager = face;  // the QueryInterface reference
                        attach->handle = h;
                        accepted = true;
                        break;
                    }
                }
                const u64 c[2] = {face, h};
                (void)rt.call(m, face, close_slot, c, 2);
                break;
            }
        }
        if (!accepted) (void)rt.release(m, face);
        return true;
    };
    if (p.d3d9_manager_supported) {
        // H.264: "calls=QI(dxgi),Open,QI(dxgi),Open" / "QI(dxgi)*2,QI(d3d9),Open".
        for (int k = 0; k < 2 && !opened; ++k) (void)round(IID_IMFDXGIDeviceManager, kDxgiOpen, kDxgiClose, 1);
        if (!answered) (void)round(IID_IDirect3DDeviceManager9, kD3d9Open, kD3d9Close, 1);
        if (!answered) result = kENoInterface;
    } else {
        // HEVC: "QI(dxgi),Open,QI(dxgi),Open*4,QI(dxgi),Open,QI(dxgi),Open*4" / "QI(dxgi)*4" -> 80004005.
        const int opens[4] = {1, 4, 1, 4};
        for (int k = 0; k < 4 && !opened; ++k) (void)round(IID_IMFDXGIDeviceManager, kDxgiOpen, kDxgiClose, opens[k]);
        if (!answered) result = kEFail;
    }
    rt.task_free(scratch);
    if (accepted) return kSOk;
    if (opened) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mfplat!%s: MFT_MESSAGE_SET_D3D_MANAGER with a device that is not "
                                 "one of Vitreo's D3D11 devices\n",
                         p.name);
        result = kENoInterface;
    }
    if (p.keeps_failed_manager && kept != manager) {
        // "refs after=2": the last manager offered is held, released at
        // SET_D3D_MANAGER(0) or final release ("refs after release: dxgi=1 d3d9=1").
        rt.add_ref(m, manager);
        if (kept != 0) (void)rt.release(m, kept);
        kept = manager;
    }
    return result;
}

}  // namespace vitreo::winapi::mft
