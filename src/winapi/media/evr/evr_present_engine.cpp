// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/evr/evr_present_engine.hpp"

#include "winapi/media/evr/dxva2_device_manager.hpp"
#include "winapi/media/evr/evr_d3d9_samples.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mft_driver.hpp"
#include "winapi/media/mft/mft_constants.hpp"
#include "vitreo/graphics_iids.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <vector>

namespace vitreo::winapi::inline evr {

namespace {

using namespace mfsession;

// S_OK, E_POINTER, E_OUTOFMEMORY: kSOk, kEPointer, kEOutOfMemory (mft_constants.hpp).
// MF_E_TRANSFORM_STREAM_CHANGE (mferror.h).
constexpr u32 kTransformStreamChange = 0xc00d6d61u;
// D3DERR_NOTAVAILABLE (d3d9.h): no Direct3D 9 device can be made.
constexpr u32 kD3dErrNotAvailable = 0x8876086Au;
// IMFTransform slots (mftransform.h).
constexpr u32 kXGetAttributes = 8, kXGetOutputAvailableType = 14, kXSetOutputType = 16, kXProcessOutput = 25;
// IMFAttributes GetUINT64 8, GetGUID 10; IMFSample GetSampleTime 35 (mfobjects.h).
// IMFAttributes SetBlob 26 (mfobjects.h).
constexpr u32 kAttrGetUint64 = 8, kAttrGetGuid = 10, kAttrSetBlob = 26, kSampleGetTime = 35, kSampleGetDuration = 37;
// IMFTimer SetTimer 3 / CancelTimer 4 (mfidl.h).
constexpr u32 kTimerSet = 3, kTimerCancel = 4;
// IMFTopologyServiceLookup::LookupService 3, IMFVideoDeviceID::GetDeviceID 3,
// IMediaEventSink::Notify 3 (evr.h, strmif.h).
constexpr u32 kLookupService = 3, kGetDeviceId = 3, kNotify = 3;
// IDirect3DDevice9::CreateOffscreenPlainSurface 36; IDirect3DSurface9
// LockRect 13 / UnlockRect 14 (d3d9.h).
constexpr u32 kDevCreateOffscreenPlainSurface = 36, kSurfLockRect = 13, kSurfUnlockRect = 14;
constexpr u32 kFmtX8R8G8B8 = 22, kD3dPoolDefault = 0, kD3dLockReadOnly = 0x10;
// MFT_SET_TYPE_TEST_ONLY (mftransform.h); EC_COMPLETE (evcode.h).
constexpr u32 kSetTypeTestOnly = 1, kEcComplete = 0x01;
// EC_STEP_COMPLETE, EC_SCRUB_TIME (evcode.h, SDK 10.0.26100: 0x24, 0x23).
constexpr u32 kEcStepComplete = 0x24, kEcScrubTime = 0x23;
// evcode.h: EC_PROCESSING_LATENCY / EC_SAMPLE_LATENCY (EventParam1: a
// LONGLONG*). IMFClock::GetCorrelatedTime(DWORD, LONGLONG*, MFTIME*) (mfidl.h).
constexpr u32 kEcProcessingLatency = 0x21, kEcSampleLatency = 0x22, kClockGetCorrelatedTime = 4;
// IID_IMFVideoDeviceID (evr.h).
const MfGuid kIidVideoDeviceId = IID_IMFVideoDeviceID;
constexpr u32 kMaxTypes = 256;

[[nodiscard]] bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

struct Tmp {
    MfRuntime& rt;
    GuestAddr at;
    Tmp(MfRuntime& r, u32 n) : rt(r), at(r.task_alloc(n)) {}
    ~Tmp() { rt.task_free(at); }
};

u32 vcall(MfRuntime& rt, Marshaler& m, GuestAddr obj, u32 slot, std::vector<u64> rest) {
    rest.insert(rest.begin(), obj);
    return rt.call(m, obj, slot, rest.data(), rest.size());
}

void log_once(std::atomic<bool>& flag, const char* text) {
    if (!flag.exchange(true)) std::fprintf(stderr, "[vitreo] UNIMPLEMENTED evr!MFCreateVideoPresenter: %s\n", text);
}

/// GetGUID / GetUINT64 of @p key on any IMFAttributes (guest or Vitreo's).
bool attr_guid(MfRuntime& rt, Marshaler& m, GuestAddr obj, const MfGuid& key, MfGuid& out) {
    Tmp t(rt, 32);
    if (!t.at || !MfAttributeStore::write_guid(m, t.at, key)) return false;
    if (failed(vcall(rt, m, obj, kAttrGetGuid, {t.at, t.at + 16}))) return false;
    return MfAttributeStore::read_guid(m, t.at + 16, out);
}
bool attr_u64(MfRuntime& rt, Marshaler& m, GuestAddr obj, const MfGuid& key, u64& out) {
    Tmp t(rt, 24);
    if (!t.at || !MfAttributeStore::write_guid(m, t.at, key)) return false;
    if (failed(vcall(rt, m, obj, kAttrGetUint64, {t.at, t.at + 16}))) return false;
    out = m.read_u64(t.at + 16).value_or(0);
    return true;
}

/// The clock's IMFTimer (one reference), 0 when it has none.
GuestAddr timer_of(MfRuntime& rt, Marshaler& m, GuestAddr clock) {
    Tmp t(rt, 24);
    if (!t.at || !MfAttributeStore::write_guid(m, t.at, IID_IMFTimer)) return 0;
    (void)m.write_ptr(t.at + 16, 0);
    if (failed(rt.query(m, clock, t.at, t.at + 16))) return 0;
    return static_cast<GuestAddr>(m.read_ptr(t.at + 16).value_or(0));
}

}  // namespace

EvrPresentEngine::EvrPresentEngine(MfPlatManager& mgr, Hooks hooks)
    : m_mgr(mgr), m_rt(mgr.runtime()), m_hooks(std::move(hooks)) {}

bool EvrPresentEngine::has_mixer() const {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_mixer != 0;
}

GuestAddr EvrPresentEngine::own_manager(Marshaler& m, bool& made) {
    std::lock_guard<std::mutex> lock(m_mu);
    made = false;
    if (m_manager == 0) {
        m_manager = mf_dxva2_new_manager_cell(m_mgr, m);
        made = m_manager != 0;
    }
    return m_manager;
}

GuestAddr EvrPresentEngine::manager_cell(Marshaler& m) {
    bool made = false;
    const GuestAddr cell = own_manager(m, made);
    // The device goes into the manager as soon as there is one to make
    // (Learn: the presenter's D3DPresentEngine resets its manager with its
    // device before the mixer asks for MR_VIDEO_ACCELERATION_SERVICE).
    if (made && m_rt.services.d3d9.create_device) {
        GuestAddr dev = 0;
        (void)ensure_device(m, dev);
    }
    return cell;
}

u32 EvrPresentEngine::ensure_device(Marshaler& m, GuestAddr& device) {
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_device) {
            device = m_device;
            return kSOk;
        }
    }
    if (!m_rt.services.d3d9.create_device) {
        static std::atomic<bool> logged{false};
        log_once(logged, "no Direct3D 9 device (services.d3d9 unset): D3DERR_NOTAVAILABLE");
        return kD3dErrNotAvailable;
    }
    GuestAddr dev = 0;
    if (const u32 hr = m_rt.services.d3d9.create_device(m, dev); failed(hr) || dev == 0)
        return failed(hr) ? hr : kD3dErrNotAvailable;
    bool made = false;
    const GuestAddr mc = own_manager(m, made);
    GuestAddr extra = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_device) extra = dev;
        else m_device = dev;
        device = m_device;
    }
    if (extra) {
        (void)m_rt.release(m, extra);
        return kSOk;
    }
    if (auto obj = m_rt.table.find_as<MfD3D9DeviceManagerObject>(mc)) (void)obj->reset_device(m, dev, obj->token());
    return kSOk;
}

u32 EvrPresentEngine::lookup(Marshaler& m, GuestAddr lk, const MfGuid& svc, const MfGuid& iid, GuestAddr& out) {
    out = 0;
    Tmp t(m_rt, 48);
    if (!t.at) return kEOutOfMemory;
    (void)MfAttributeStore::write_guid(m, t.at, svc);
    (void)MfAttributeStore::write_guid(m, t.at + 16, iid);
    (void)m.write_ptr(t.at + 32, 0);
    (void)m.write_u32(t.at + 40, 1);
    // LookupService(Type, dwIndex, guidService, riid, ppvObjects, pnObjects)
    const u32 hr = vcall(m_rt, m, lk, kLookupService, {kMF_SERVICE_LOOKUP_GLOBAL, 0, t.at, t.at + 16, t.at + 32, t.at + 40});
    if (failed(hr)) return hr;
    out = static_cast<GuestAddr>(m.read_ptr(t.at + 32).value_or(0));
    return out ? kSOk : kMF_E_NOT_FOUND;
}

u32 EvrPresentEngine::configure_mixer(Marshaler& m, GuestAddr mixer) {
    // Learn "Configuring the Mixer": the mixer's device must be ours.
    Tmp t(m_rt, 40);
    if (!t.at) return kEOutOfMemory;
    (void)MfAttributeStore::write_guid(m, t.at, kIidVideoDeviceId);
    (void)m.write_ptr(t.at + 16, 0);
    if (failed(m_rt.query(m, mixer, t.at, t.at + 16))) return kMF_E_INVALIDREQUEST;
    const GuestAddr id = static_cast<GuestAddr>(m.read_ptr(t.at + 16).value_or(0));
    const u32 hr = id ? vcall(m_rt, m, id, kGetDeviceId, {t.at + 24}) : kEPointer;
    MfGuid dev{};
    const bool ok = !failed(hr) && MfAttributeStore::read_guid(m, t.at + 24, dev) && dev == kIID_IDirect3DDevice9;
    (void)m_rt.release(m, id);
    return ok ? kSOk : kMF_E_INVALIDREQUEST;
}

u32 EvrPresentEngine::init_services(Marshaler& m, GuestAddr lk) {
    if (lk == 0) return kEPointer;
    // Learn: "If the presenter is active, InitServicePointers fails with
    // MF_E_INVALIDREQUEST".
    if (m_hooks.running && m_hooks.running()) return kMF_E_INVALIDREQUEST;
    release_services(m);
    GuestAddr clock = 0, mixer = 0, sink = 0;
    (void)lookup(m, lk, MR_VIDEO_RENDER_SERVICE, IID_IMFClock, clock);  // optional
    u32 hr = lookup(m, lk, MR_VIDEO_MIXER_SERVICE, IID_IMFTransform, mixer);
    if (!failed(hr)) hr = configure_mixer(m, mixer);
    if (!failed(hr)) hr = lookup(m, lk, MR_VIDEO_RENDER_SERVICE, IID_IMediaEventSink, sink);
    if (failed(hr)) {
        for (GuestAddr p : {clock, mixer, sink}) (void)m_rt.release(m, p);
        return hr;
    }
    // The mixer's attributes (VIDEO_ZOOM_RECT) and IMFVideoMixerControl2.
    GuestAddr attrs = 0;
    {
        Tmp t(m_rt, 32);
        if (t.at) {
            (void)m.write_ptr(t.at, 0);
            if (!failed(vcall(m_rt, m, mixer, kXGetAttributes, {t.at})))
                attrs = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
            (void)MfAttributeStore::write_guid(m, t.at + 8, IID_IMFVideoMixerControl2);
            (void)m.write_ptr(t.at + 24, 0);
            if (!failed(m_rt.query(m, mixer, t.at + 8, t.at + 24)))
                (void)m_rt.release(m, static_cast<GuestAddr>(m.read_ptr(t.at + 24).value_or(0)));
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_mu);
        m_clock = clock;
        m_mixer = mixer;
        m_event_sink = sink;
        m_mixer_attrs = attrs;
        m_zoomed = false;
    }
    apply_zoom(m);
    // Recorded "plugins mixer initialize call: GetOutputAvailableType(0,0)
    // c00d6d60": the presenter tries the mixer's output type at once; an
    // untyped mixer is not an error here.
    (void)renegotiate(m);
    return kSOk;
}

void EvrPresentEngine::release_services(Marshaler& m) {
    GuestAddr drop[4];
    {
        std::lock_guard<std::mutex> lock(m_mu);
        drop[0] = m_clock;
        drop[1] = m_mixer;
        drop[2] = m_event_sink;
        drop[3] = m_mixer_attrs;
        m_clock = m_mixer = m_event_sink = m_mixer_attrs = 0;
        m_zoomed = false;
        m_pending = false;
    }
    for (GuestAddr p : drop) (void)m_rt.release(m, p);
}

void EvrPresentEngine::drop_target(Marshaler& m) {
    Target t;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        t = m_target;
        m_target = Target{};
    }
    (void)m_rt.release(m, t.sample);
    (void)m_rt.release(m, t.surface);
}

u32 EvrPresentEngine::make_target(Marshaler& m, i32 w, i32 h) {
    drop_target(m);
    GuestAddr dev = 0;
    if (const u32 hr = ensure_device(m, dev); failed(hr)) return hr;
    Tmp t(m_rt, 16);
    if (!t.at) return kEOutOfMemory;
    (void)m.write_ptr(t.at, 0);
    (void)m.write_ptr(t.at + 8, 0);
    // CreateOffscreenPlainSurface(Width, Height, Format, Pool, ppSurface, pSharedHandle)
    u32 hr = vcall(m_rt, m, dev, kDevCreateOffscreenPlainSurface,
                   {static_cast<u64>(w), static_cast<u64>(h), kFmtX8R8G8B8, kD3dPoolDefault, t.at, 0});
    const GuestAddr surface = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    if (failed(hr) || surface == 0) return failed(hr) ? hr : kEPointer;
    hr = mf_create_video_sample_from_surface(m_mgr, m, surface, t.at + 8);
    const GuestAddr sample = static_cast<GuestAddr>(m.read_ptr(t.at + 8).value_or(0));
    if (failed(hr) || sample == 0) {
        (void)m_rt.release(m, surface);
        return failed(hr) ? hr : kEPointer;
    }
    std::lock_guard<std::mutex> lock(m_mu);
    m_target = Target{surface, sample};
    return kSOk;
}

u32 EvrPresentEngine::renegotiate(Marshaler& m) {
    GuestAddr mixer = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        mixer = m_mixer;
        if (mixer) m_rt.add_ref(m, mixer);
    }
    if (mixer == 0) return kMF_E_INVALIDREQUEST;
    Tmp t(m_rt, 8);
    std::vector<GuestAddr> types;
    u32 last = kMF_E_NO_MORE_TYPES;
    // Recorded "set type call: mixer output types MFVideoFormat_RGB32(176x144),
    // MFVideoFormat_NV12,MFVideoFormat_YUY2,base-tag-35,[4]c00d36b9": every
    // type is listed before one is chosen.
    for (u32 i = 0; t.at && i < kMaxTypes; ++i) {
        (void)m.write_ptr(t.at, 0);
        const u32 hr = vcall(m_rt, m, mixer, kXGetOutputAvailableType, {0, i, t.at});
        if (failed(hr)) {
            last = hr;
            break;
        }
        if (const GuestAddr ty = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0))) types.push_back(ty);
    }
    GuestAddr chosen = 0;
    for (GuestAddr ty : types) {
        MfGuid sub{};
        if (attr_guid(m_rt, m, ty, mfguid::MF_MT_SUBTYPE, sub) && sub == mfguid::MFVideoFormat_RGB32) {
            chosen = ty;
            break;
        }
    }
    u32 hr = chosen ? kSOk : (types.empty() ? last : kMF_E_INVALIDMEDIATYPE);
    if (!failed(hr)) hr = vcall(m_rt, m, mixer, kXSetOutputType, {0, chosen, kSetTypeTestOnly});
    if (!failed(hr)) hr = vcall(m_rt, m, mixer, kXSetOutputType, {0, chosen, 0});
    u64 size = 0, par = 0;
    if (!failed(hr) && !attr_u64(m_rt, m, chosen, mfguid::MF_MT_FRAME_SIZE, size)) hr = kMF_E_INVALIDMEDIATYPE;
    if (!failed(hr) && (!attr_u64(m_rt, m, chosen, mfguid::MF_MT_PIXEL_ASPECT_RATIO, par) || par == 0))
        par = (u64{1} << 32) | 1;
    const i32 w = static_cast<i32>(size >> 32), h = static_cast<i32>(size & 0xFFFFFFFFu);
    if (!failed(hr) && (w <= 0 || h <= 0)) hr = kMF_E_INVALIDMEDIATYPE;
    if (!failed(hr)) {
        hr = make_target(m, w, h);
        // Learn "Negotiating Formats": without samples for the type, clear it.
        if (failed(hr)) (void)vcall(m_rt, m, mixer, kXSetOutputType, {0, 0, 0});
    }
    for (GuestAddr ty : types) (void)m_rt.release(m, ty);
    (void)m_rt.release(m, mixer);
    {
        std::lock_guard<std::mutex> lock(m_mu);
        m_typed = !failed(hr);
        m_w = m_typed ? w : 0;
        m_h = m_typed ? h : 0;
        m_prerolled = false;
    }
    if (m_hooks.typed) {
        if (failed(hr)) m_hooks.typed(0, 0, 1, 1);
        else m_hooks.typed(w, h, static_cast<u32>(par >> 32), static_cast<u32>(par & 0xFFFFFFFFu));
    }
    return hr;
}

u32 EvrPresentEngine::read_target(Marshaler& m, const Target& tg, EvrMixPicture& pic, i64& time) {
    i32 w = 0, h = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        w = m_w;
        h = m_h;
    }
    Tmp t(m_rt, 16);
    if (!t.at) return kEOutOfMemory;
    (void)m.write_u64(t.at, 0);
    if (!failed(vcall(m_rt, m, tg.sample, kSampleGetTime, {t.at}))) time = static_cast<i64>(m.read_u64(t.at).value_or(0));
    // LockRect(D3DLOCKED_RECT* {INT Pitch; void* pBits}, const RECT*, DWORD)
    (void)m.write_u64(t.at, 0);
    (void)m.write_u64(t.at + 8, 0);
    if (const u32 hr = vcall(m_rt, m, tg.surface, kSurfLockRect, {t.at, 0, kD3dLockReadOnly}); failed(hr)) return hr;
    const i32 pitch = static_cast<i32>(m.read_u32(t.at).value_or(0));
    const GuestAddr bits = static_cast<GuestAddr>(m.read_ptr(t.at + (m.cpu_is_64bit() ? 8 : 4)).value_or(0));
    u32 hr = kSOk;
    if (bits == 0 || pitch < w * 4) {
        hr = kEPointer;
    } else {
        pic.w = w;
        pic.h = h;
        pic.px.assign(static_cast<usize>(w) * static_cast<usize>(h) * 4, 0);
        for (i32 y = 0; y < h && hr == kSOk; ++y)
            if (m.memory()
                    .read_bytes(bits + static_cast<GuestAddr>(y) * static_cast<GuestAddr>(pitch),
                                reinterpret_cast<Byte*>(pic.px.data() + static_cast<usize>(y) * static_cast<usize>(w) * 4),
                                static_cast<usize>(w) * 4)
                    .is_err())
                hr = kEPointer;
    }
    (void)vcall(m_rt, m, tg.surface, kSurfUnlockRect, {});
    return hr;
}

u32 EvrPresentEngine::output_loop(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_mu);
        // A nested call (the mixer's input handed on from inside a pass:
        // PROCESSINPUTNOTIFY while ProcessOutput's frame is taken) asks the
        // running pass for another round.
        if (m_looping) {
            m_loop_again = true;
            return kSOk;
        }
        m_looping = true;
    }
    for (;;) {
        const u32 hr = output_pass(m);
        std::lock_guard<std::mutex> lock(m_mu);
        if (!failed(hr) && m_loop_again) {
            m_loop_again = false;
            continue;
        }
        m_loop_again = false;
        m_looping = false;
        return hr;
    }
}

u32 EvrPresentEngine::output_pass(Marshaler& m) {
    const bool is64 = m.cpu_is_64bit();
    const u32 ps = is64 ? 8 : 4;
    // MFT_OUTPUT_DATA_BUFFER {DWORD dwStreamID; IMFSample* pSample; DWORD
    // dwStatus; IMFCollection* pEvents} (pointer-aligned).
    const u32 off_sample = ps, off_events = 3 * ps;
    Tmp t(m_rt, 4 * ps + 8);
    if (!t.at) return kEOutOfMemory;
    for (;;) {
        Target tg;
        GuestAddr mixer = 0;
        bool prerolled = false;
        usize queued = 0;
        {
            std::lock_guard<std::mutex> lock(m_mu);
            if (!m_typed) return kMF_E_TRANSFORM_TYPE_NOT_SET;
            tg = m_target;
            mixer = m_mixer;
            prerolled = m_prerolled;
            queued = m_queue.size();
            if (mixer) m_rt.add_ref(m, mixer);
        }
        if (mixer == 0) return kMF_E_INVALIDREQUEST;
        const bool running = m_hooks.running && m_hooks.running();
        Step st = Step::None;
        {
            std::lock_guard<std::mutex> lock(m_mu);
            st = m_step;
        }
        // A step waiting for the clock, or one whose frame is shown, holds
        // the frames in the mixer (Learn "Frame Stepping"); so do a clock
        // that is not running once the preroll frame is shown, and a full
        // schedule (the mixer keeps its input until a frame is presented).
        if (st == Step::WaitingStart || st == Step::Complete || (!running && prerolled) ||
            (st == Step::None && running && queued >= kQueueDepth)) {
            (void)m_rt.release(m, mixer);
            std::lock_guard<std::mutex> lock(m_mu);
            m_pending = true;
            return kSOk;  // the samples wait in the mixer
        }
        // Learn "How to Write an EVR Presenter", Processing Output: the
        // clock time T1 before ProcessOutput and T2 after; EC_PROCESSING_LATENCY
        // = T2 - T1 for every frame, EC_SAMPLE_LATENCY (the frame's lag,
        // positive late) when a frame is presented while the clock runs.
        // None without a clock. Recorded == EVR quality values decoder
        // session: one latency per frame, 0 for the preroll frame.
        i64 t1 = 0;
        const bool clocked = clock_time(m, t1);
        for (u32 i = 0; i < 4 * ps + 8; i += 4) (void)m.write_u32(t.at + i, 0);
        (void)m.write_ptr(t.at + off_sample, tg.sample);
        const GuestAddr status = t.at + 4 * ps;
        const u32 hr = vcall(m_rt, m, mixer, kXProcessOutput, {0, 1, t.at, status});
        (void)m_rt.release(m, mixer);
        if (const GuestAddr ev = static_cast<GuestAddr>(m.read_ptr(t.at + off_events).value_or(0))) (void)m_rt.release(m, ev);
        if (hr == kMF_E_TRANSFORM_NEED_MORE_INPUT) {
            {
                std::lock_guard<std::mutex> lock(m_mu);
                m_pending = false;
            }
            check_complete(m);
            return kSOk;
        }
        if (hr == kTransformStreamChange || hr == kMF_E_TRANSFORM_TYPE_NOT_SET) {
            if (const u32 r = renegotiate(m); failed(r)) return r;
            continue;
        }
        if (failed(hr)) return hr;
        EvrMixPicture pic;
        i64 time = 0;
        if (const u32 r = read_target(m, tg, pic, time); failed(r)) return r;
        i64 duration = 0;
        {
            Tmp d(m_rt, 8);
            if (d.at) {
                (void)m.write_u64(d.at, 0);
                if (!failed(vcall(m_rt, m, tg.sample, kSampleGetDuration, {d.at})))
                    duration = static_cast<i64>(m.read_u64(d.at).value_or(0));
            }
        }
        if (clocked) processing_latency(m, t1);
        bool zoomed = false;
        bool skip = false, last = false, schedule = false;
        {
            std::lock_guard<std::mutex> lock(m_mu);
            m_prerolled = true;
            zoomed = m_zoomed;
            if (m_step == Step::Pending) {
                // N - 1 frames are dropped, the Nth is presented.
                if (m_steps > 1) {
                    --m_steps;
                    skip = true;
                } else {
                    m_steps = 0;
                    m_step = Step::Complete;
                    last = true;
                }
            } else if (running) {
                // The scheduler: presented at its time on the clock.
                m_queue.push_back(Scheduled{std::move(pic), time, duration, zoomed});
                schedule = true;
            }
        }
        // The mixer's input is free again: a sample the stream sink kept
        // goes in now (it may come back here as a nested pass).
        if (m_hooks.taken) m_hooks.taken(m);
        if (skip) continue;
        if (schedule) {
            (void)present_due(m);
            continue;
        }
        // The preroll frame (the clock not running) and a stepped frame are
        // presented at once.
        if (m_hooks.frame) m_hooks.frame(std::move(pic), time, zoomed);
        if (last) complete_step(m, time);
    }
}

bool EvrPresentEngine::present_due(Marshaler& m) {
    bool presented = false;
    for (;;) {
        if (!(m_hooks.running && m_hooks.running())) break;
        i64 head = 0, dur = 0;
        {
            std::lock_guard<std::mutex> lock(m_mu);
            if (m_step != Step::None || m_queue.empty()) break;
            head = m_queue.front().time;
            dur = m_queue.front().duration;
        }
        i64 now = 0;
        const bool clocked = clock_time(m, now);
        // Learn (the SDK presenter's scheduler): a sample due within a
        // quarter of its frame is presented now; a later one waits for the
        // timer; a late one is presented at once.
        if (clocked && head - now > (dur > 0 ? dur / 4 : 0)) {
            arm_timer(m, head);
            break;
        }
        Scheduled f;
        {
            std::lock_guard<std::mutex> lock(m_mu);
            if (m_queue.empty() || m_queue.front().time != head) continue;
            f = std::move(m_queue.front());
            m_queue.pop_front();
        }
        presented = true;
        if (m_hooks.frame) m_hooks.frame(std::move(f.pic), f.time, f.zoomed);
        if (clocked) sample_latency(m, now, f.time);
    }
    check_complete(m);
    return presented;
}

void EvrPresentEngine::arm_timer(Marshaler& m, i64 due) {
    GuestAddr clock = 0, cb = 0, stale = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_timer_arming || m_clock == 0) return;
        if (m_timer_key != 0 && m_timer_due <= due) return;  // an earlier one fires first
        stale = std::exchange(m_timer_key, 0);
        clock = m_clock;
        m_rt.add_ref(m, clock);
    }
    if (stale) {
        if (const GuestAddr tm = timer_of(m_rt, m, clock)) {
            (void)vcall(m_rt, m, tm, kTimerCancel, {stale});
            (void)m_rt.release(m, tm);
        }
        (void)m_rt.release(m, stale);
    }
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_timer_cb == 0) {
            std::weak_ptr<void> owner = m_owner;
            EvrPresentEngine* self = this;
            m_timer_cb = m_rt.table.create(m,
                                           std::make_shared<MfHostCallbackObject>([owner, self](Marshaler& wm, GuestAddr result) {
                                               auto keep = owner.lock();
                                               if (!keep) return;
                                               self->on_timer(wm, result);
                                           }),
                                           MfIface::AsyncCallback);
        }
        cb = m_timer_cb;
        m_timer_arming = cb != 0;
        m_timer_fired_early = false;
    }
    const GuestAddr tm = cb ? timer_of(m_rt, m, clock) : 0;
    (void)m_rt.release(m, clock);
    GuestAddr key = 0;
    if (tm) {
        Tmp t(m_rt, 8);
        if (t.at) {
            (void)m.write_ptr(t.at, 0);
            std::vector<u64> a{tm, 0};
            if (m.cpu_is_64bit()) {
                a.push_back(static_cast<u64>(due));
            } else {
                a.push_back(static_cast<u64>(due) & 0xFFFFFFFFull);
                a.push_back(static_cast<u64>(due) >> 32);
            }
            a.push_back(cb);
            a.push_back(0);
            a.push_back(t.at);
            if (!failed(m_rt.call(m, tm, kTimerSet, a.data(), a.size())))
                key = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
        }
        (void)m_rt.release(m, tm);
    }
    bool keep = false;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (key && m_timer_key == 0 && !m_timer_fired_early) {
            m_timer_key = key;
            m_timer_due = due;
            keep = true;
        }
        m_timer_arming = false;
        m_timer_fired_early = false;
    }
    if (key && !keep) (void)m_rt.release(m, key);
}

void EvrPresentEngine::cancel_timer(Marshaler& m) {
    GuestAddr key = 0, clock = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        key = std::exchange(m_timer_key, 0);
        clock = m_clock;
        if (key && clock) m_rt.add_ref(m, clock);
    }
    if (key == 0) return;
    if (clock) {
        if (const GuestAddr tm = timer_of(m_rt, m, clock)) {
            (void)vcall(m_rt, m, tm, kTimerCancel, {key});
            (void)m_rt.release(m, tm);
        }
        (void)m_rt.release(m, clock);
    }
    (void)m_rt.release(m, key);
}

void EvrPresentEngine::on_timer(Marshaler& m, GuestAddr result) {
    GuestAddr key = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_timer_key != 0 && m_timer_key == result) {
            key = m_timer_key;
            m_timer_key = 0;
        } else if (m_timer_arming) {
            // Fired before SetTimer returned its key (arm_timer drops it).
            m_timer_fired_early = true;
        }
    }
    if (key) (void)m_rt.release(m, key);
    // A presented frame frees a place in the schedule: the mixer is asked
    // again only when it kept input for it (recorded == EVR stream sink
    // holders: one ProcessOutput per presented frame, never a
    // NEED_MORE_INPUT pull from the timer).
    if (!present_due(m)) return;
    bool pull = false;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        pull = m_pending;
        if (pull) m_pending = false;
    }
    if (pull) (void)output_loop(m);
}

void EvrPresentEngine::check_complete(Marshaler& m) {
    GuestAddr sink = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_eos || !m_queue.empty() || m_pending) return;
        m_eos = false;
        sink = m_event_sink;
        if (sink) m_rt.add_ref(m, sink);
    }
    if (sink == 0) return;
    // Learn "End of Stream": EC_COMPLETE once the mixer is drained and
    // every scheduled frame is presented.
    (void)vcall(m_rt, m, sink, kNotify, {kEcComplete, kSOk, 0});
    (void)m_rt.release(m, sink);
}

void EvrPresentEngine::drop_schedule(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_mu);
        m_queue.clear();
        m_eos = false;
    }
    cancel_timer(m);
}

usize EvrPresentEngine::scheduled() const {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_queue.size();
}

void EvrPresentEngine::set_owner(std::weak_ptr<void> owner) {
    std::lock_guard<std::mutex> lock(m_mu);
    m_owner = std::move(owner);
}

bool EvrPresentEngine::clock_time(Marshaler& m, i64& out) {
    GuestAddr c = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        c = m_clock;
        if (c) m_rt.add_ref(m, c);
    }
    if (c == 0) return false;
    Tmp t(m_rt, 16);
    bool ok = false;
    if (t.at) {
        (void)m.write_u64(t.at, 0);
        (void)m.write_u64(t.at + 8, 0);
        ok = !failed(vcall(m_rt, m, c, kClockGetCorrelatedTime, {0, t.at, t.at + 8}));
        if (ok) out = static_cast<i64>(m.read_u64(t.at).value_or(0));
    }
    (void)m_rt.release(m, c);
    return ok;
}

void EvrPresentEngine::processing_latency(Marshaler& m, i64 t1) {
    GuestAddr sink = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        sink = m_event_sink;
        if (sink) m_rt.add_ref(m, sink);
    }
    if (sink == 0) return;
    i64 t2 = t1;
    Tmp t(m_rt, 8);
    if (t.at && clock_time(m, t2)) {
        (void)m.write_u64(t.at, static_cast<u64>(t2 > t1 ? t2 - t1 : 0));
        (void)vcall(m_rt, m, sink, kNotify, {kEcProcessingLatency, t.at, 0});
    }
    (void)m_rt.release(m, sink);
}

void EvrPresentEngine::sample_latency(Marshaler& m, i64 now, i64 time) {
    GuestAddr sink = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        sink = m_event_sink;
        if (sink) m_rt.add_ref(m, sink);
    }
    if (sink == 0) return;
    Tmp t(m_rt, 8);
    if (t.at) {
        (void)m.write_u64(t.at, static_cast<u64>(now - time));
        (void)vcall(m_rt, m, sink, kNotify, {kEcSampleLatency, t.at, 0});
    }
    (void)m_rt.release(m, sink);
}

void EvrPresentEngine::complete_step(Marshaler& m, i64 time) {
    GuestAddr sink = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        sink = m_event_sink;
        if (sink) m_rt.add_ref(m, sink);
    }
    if (sink == 0) return;
    // Learn "Frame Stepping": when scrubbing, EC_SCRUB_TIME with the frame's
    // time (low DWORD, high DWORD), then EC_STEP_COMPLETE (FALSE, 0).
    if (m_hooks.scrubbing && m_hooks.scrubbing()) {
        const u64 t = static_cast<u64>(time);
        (void)vcall(m_rt, m, sink, kNotify, {kEcScrubTime, t & 0xFFFFFFFFull, t >> 32});
    }
    (void)vcall(m_rt, m, sink, kNotify, {kEcStepComplete, 0, 0});
    (void)m_rt.release(m, sink);
}

u32 EvrPresentEngine::step(Marshaler& m, u32 frames) {
    const bool running = m_hooks.running && m_hooks.running();
    bool go = false;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        // A new request adds to a step not yet complete; after a completed
        // step it starts afresh.
        if (m_step == Step::Complete) m_steps = 0;
        m_steps += frames;
        if (m_steps == 0) m_steps = 1;
        m_step = running ? Step::Pending : Step::WaitingStart;
        go = running && m_typed && m_mixer != 0;
        if (go) m_pending = false;
    }
    if (!go) return kSOk;
    step_queued(m);
    const u32 hr = output_loop(m);
    return hr == kMF_E_INVALIDREQUEST || hr == kMF_E_TRANSFORM_TYPE_NOT_SET ? kSOk : hr;
}

void EvrPresentEngine::step_queued(Marshaler& m) {
    // Scheduled frames are the next ones out of the mixer: a step counts
    // them first.
    for (;;) {
        Scheduled f;
        bool last = false;
        {
            std::lock_guard<std::mutex> lock(m_mu);
            if (m_step != Step::Pending || m_queue.empty()) break;
            f = std::move(m_queue.front());
            m_queue.pop_front();
            if (m_steps > 1) {
                --m_steps;
                continue;
            }
            m_steps = 0;
            m_step = Step::Complete;
            last = true;
        }
        if (m_hooks.frame) m_hooks.frame(std::move(f.pic), f.time, f.zoomed);
        if (last) complete_step(m, f.time);
    }
}

void EvrPresentEngine::cancel_step(Marshaler& m) {
    const bool running = m_hooks.running && m_hooks.running();
    bool resume = false;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_step == Step::None) return;
        m_step = Step::None;
        m_steps = 0;
        resume = m_pending && m_typed && m_mixer != 0 && running;
        if (resume) m_pending = false;
    }
    if (running) (void)present_due(m);
    if (resume) (void)output_loop(m);
}

u32 EvrPresentEngine::process_input_notify(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_mu);
        // Learn "Processing Output": no media type yet MF_E_TRANSFORM_TYPE_NOT_SET.
        if (!m_typed) return kMF_E_TRANSFORM_TYPE_NOT_SET;
    }
    return output_loop(m);
}

void EvrPresentEngine::clock_started(Marshaler& m) {
    bool pull = false;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        // A step waiting for the clock starts counting now.
        const bool stepping = m_step == Step::WaitingStart;
        if (stepping) m_step = Step::Pending;
        if (!m_typed || m_mixer == 0) return;
        pull = m_pending || stepping;
        m_pending = false;
    }
    step_queued(m);
    (void)present_due(m);
    if (pull) (void)output_loop(m);
}

void EvrPresentEngine::flush(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_mu);
        m_prerolled = false;
        m_pending = false;
    }
    drop_schedule(m);
}

void EvrPresentEngine::clock_stopped(Marshaler& m) {
    cancel_step(m);
    flush(m);
}

void EvrPresentEngine::set_zoom(Marshaler& m, const float (&r)[4]) {
    {
        std::lock_guard<std::mutex> lock(m_mu);
        std::memcpy(m_zoom, r, sizeof m_zoom);
    }
    apply_zoom(m);
}

void EvrPresentEngine::apply_zoom(Marshaler& m) {
    GuestAddr attrs = 0;
    float r[4];
    {
        std::lock_guard<std::mutex> lock(m_mu);
        attrs = m_mixer_attrs;
        std::memcpy(r, m_zoom, sizeof r);
        if (attrs) m_rt.add_ref(m, attrs);
    }
    if (attrs == 0) return;
    // SetBlob(VIDEO_ZOOM_RECT, MFVideoNormalizedRect, 16).
    Tmp t(m_rt, 32);
    bool ok = false;
    if (t.at && MfAttributeStore::write_guid(m, t.at, VIDEO_ZOOM_RECT) &&
        m.memory().write_bytes(t.at + 16, reinterpret_cast<const Byte*>(r), 16).is_ok())
        ok = !failed(vcall(m_rt, m, attrs, kAttrSetBlob, {t.at, t.at + 16, 16}));
    (void)m_rt.release(m, attrs);
    std::lock_guard<std::mutex> lock(m_mu);
    if (m_mixer_attrs == attrs) m_zoomed = ok;
}

u32 EvrPresentEngine::end_of_stream(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_event_sink == 0) return kSOk;
        m_eos = true;
    }
    // Learn "End of Stream": the mixer is drained into the schedule, and
    // EC_COMPLETE goes once the schedule is presented (check_complete).
    bool typed = false;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        typed = m_typed && m_mixer != 0;
        if (typed) m_pending = false;
    }
    if (typed) (void)output_loop(m);
    if (m_hooks.running && m_hooks.running()) (void)present_due(m);
    check_complete(m);
    return kSOk;
}

void EvrPresentEngine::release_all(Marshaler& m) {
    drop_schedule(m);
    release_services(m);
    GuestAddr cb = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        cb = std::exchange(m_timer_cb, 0);
    }
    (void)m_rt.table.release(m, cb);
    drop_target(m);
    GuestAddr dev = 0, mc = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        dev = m_device;
        mc = m_manager;
        m_device = m_manager = 0;
        m_typed = false;
    }
    (void)m_rt.release(m, mc);
    (void)m_rt.release(m, dev);
}

}  // namespace vitreo::winapi::evr
