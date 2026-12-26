// SPDX-License-Identifier: LGPL-2.1-only

/// @file evr_plugin_host.cpp
/// @brief The EVR media sink hosting a guest presenter; contract in the header.

#include "winapi/media/evr/evr_plugin_host.hpp"

#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "vitreo/graphics_iids.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

namespace vitreo::winapi::inline evr {

using namespace mfsession;

namespace {

constexpr u32 kSOk = 0, kEInvalidArg = 0x80070057u, kEOutOfMemory = 0x8007000Eu, kENoInterface = 0x80004002u;
// IMFVideoDeviceID::GetDeviceID 3, IMFGetService::GetService 3,
// IMFTopologyServiceLookupClient InitServicePointers 3 / ReleaseServicePointers 4,
// IMFVideoPresenter (IMFClockStateSink 3..7) ProcessMessage 8 (evr.h, mfidl.h).
constexpr u32 kGetDeviceId = 3, kGetService = 3, kInitServicePointers = 3, kReleaseServicePointers = 4,
              kProcessMessage = 8;
// MFVP_MESSAGE_TYPE (evr.h).
constexpr u32 kVpFlush = 0, kVpInvalidateMediaType = 1, kVpProcessInputNotify = 2, kVpBeginStreaming = 3,
              kVpEndStreaming = 4, kVpStep = 6;
// IMFTransform slots and MFT_MESSAGE_TYPE (mftransform.h).
constexpr u32 kXGetStreamCount = 4, kXGetStreamIds = 5, kXGetInputStreamInfo = 6, kXGetInputStreamAttributes = 9,
              kXDeleteInputStream = 11, kXSetInputType = 15, kXGetInputStatus = 19, kXProcessMessage = 23,
              kXProcessInput = 24;
constexpr u32 kSetTypeTestOnly = 1;  // MFT_SET_TYPE_TEST_ONLY
constexpr u32 kInputAcceptData = 1;  // MFT_INPUT_STATUS_ACCEPT_DATA (mftransform.h)
constexpr u32 kMftCommandFlush = 0, kMftSetD3DManager = 2, kMftBeginStreaming = 0x10000000u,
              kMftEndStreaming = 0x10000001u, kMftEndOfStream = 0x10000002u, kMftStartOfStream = 0x10000003u;
// IID_IDirect3DDevice9 (d3d9.h), IID_IDirect3DDeviceManager9 (dxva2api.h),
// IID_IMFQualityAdvise2 (mfidl.h), IID_IQualProp (amvideo.h).
// IEVRTrustedVideoPlugin (evr.h) slots.
constexpr u32 kTpIsInTrustedVideoMode = 3, kTpCanConstrict = 4, kTpDisableImageExport = 6;
constexpr MfGuid kIidQualityAdvise2 = mf_guid(0xdfcd8e4d, 0x30b5, 0x4567, 0xac, 0xaa, 0x8e, 0xb5, 0xb7, 0x85, 0x3d, 0xc9);
constexpr MfGuid kIidQualProp = mf_guid(0x1bd0ecb0, 0xf8e2, 0x11ce, 0xaa, 0xc6, 0x00, 0x20, 0xaf, 0x0b, 0x99, 0xa3);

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

void push64(std::vector<u64>& a, bool is64, i64 v) {
    const u64 u = static_cast<u64>(v);
    if (is64) {
        a.push_back(u);
    } else {
        a.push_back(u & 0xFFFFFFFFu);
        a.push_back(u >> 32);
    }
}

u32 float_bits(float f) {
    u32 b = 0;
    std::memcpy(&b, &f, sizeof b);
    return b;
}

}  // namespace

EvrPluginHost::EvrPluginHost(MfPlatManager& mgr, GuestAddr event_sink_cell, std::shared_ptr<EvrEventSink> events)
    : m_mgr(mgr), m_rt(mgr.runtime()), m_events(std::move(events)), m_event_cell(event_sink_cell) {}

bool EvrPluginHost::active() const {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_presenter != 0;
}

GuestAddr EvrPluginHost::manager() const {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_manager;
}

GuestAddr EvrPluginHost::qi(Marshaler& m, GuestAddr obj, const MfGuid& iid) {
    Tmp t(m_rt, 24);
    if (!t.at || obj == 0) return 0;
    (void)MfAttributeStore::write_guid(m, t.at, iid);
    (void)m.write_ptr(t.at + 16, 0);
    if (failed(m_rt.query(m, obj, t.at, t.at + 16))) return 0;
    return static_cast<GuestAddr>(m.read_ptr(t.at + 16).value_or(0));
}

u32 EvrPluginHost::device_id(Marshaler& m, GuestAddr obj, MfGuid& id) {
    const GuestAddr dev = qi(m, obj, IID_IMFVideoDeviceID);
    if (dev == 0) return kENoInterface;
    Tmp t(m_rt, 16);
    u32 hr = t.at ? vcall(m_rt, m, dev, kGetDeviceId, {t.at}) : kEOutOfMemory;
    if (!failed(hr) && !MfAttributeStore::read_guid(m, t.at, id)) hr = kEInvalidArg;
    (void)m_rt.release(m, dev);
    return hr;
}

u32 EvrPluginHost::get_service(Marshaler& m, GuestAddr obj, const MfGuid& svc, const MfGuid& iid, GuestAddr& out) {
    // MFGetService: QueryInterface(IMFGetService), then GetService.
    out = 0;
    const GuestAddr gs = qi(m, obj, IID_IMFGetService);
    if (gs == 0) return kENoInterface;
    Tmp t(m_rt, 40);
    u32 hr = kEOutOfMemory;
    if (t.at) {
        (void)MfAttributeStore::write_guid(m, t.at, svc);
        (void)MfAttributeStore::write_guid(m, t.at + 16, iid);
        (void)m.write_ptr(t.at + 32, 0);
        hr = vcall(m_rt, m, gs, kGetService, {t.at, t.at + 16, t.at + 32});
        if (!failed(hr)) out = static_cast<GuestAddr>(m.read_ptr(t.at + 32).value_or(0));
        if (out == 0 && !failed(hr)) hr = kENoInterface;
    }
    (void)m_rt.release(m, gs);
    return hr;
}

void EvrPluginHost::release_pointers(Marshaler& m, GuestAddr presenter) {
    const GuestAddr lc = qi(m, presenter, IID_IMFTopologyServiceLookupClient);
    if (lc == 0) return;
    (void)vcall(m_rt, m, lc, kReleaseServicePointers, {});
    (void)m_rt.release(m, lc);
}

void EvrPluginHost::event_pass(Marshaler& m, GuestAddr presenter) {
    // InitServicePointers with the lookup open. (The presenter's
    // MFGetService(RENDER, IMediaEventSink) + QI recorded before it come
    // from the mixer's IMediaEventSink lookup, EvrServiceLookup: recorded
    // "trusted pair" puts them before "inner InitServicePointers".)
    const GuestAddr lc = qi(m, presenter, IID_IMFTopologyServiceLookupClient);
    if (lc == 0) return;
    GuestAddr mixer = 0, clock = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        mixer = m_mixer;
        clock = m_clock;
    }
    m_lookup->open(EvrServiceLookup::Caller::Presenter, {mixer, presenter, m_event_cell, clock});
    (void)vcall(m_rt, m, lc, kInitServicePointers, {m_lookup_cell});
    m_lookup->close();
    (void)m_rt.release(m, lc);
}

u32 EvrPluginHost::initialize(Marshaler& m, GuestAddr mixer, GuestAddr presenter, GuestAddr clock) {
    if (presenter == 0 || mixer == 0) return kEInvalidArg;
    // The presenter's device must be the mixer's (Learn; the default
    // plug-ins' is IID_IDirect3DDevice9): the presenter's first, then the
    // mixer's (recorded == EVR rate probe "trusted pair ... initialize call:
    // QI(presenter) IID_IMFVideoDeviceID, GetDeviceID, QI(mixer)
    // IID_IMFVideoDeviceID, GetDeviceID 00000000", both plug-ins in one log).
    MfGuid id{};
    if (failed(device_id(m, presenter, id)) || id != kIID_IDirect3DDevice9) return kEInvalidArg;
    if (failed(device_id(m, mixer, id)) || id != kIID_IDirect3DDevice9) return kEInvalidArg;
    // The mixer's streams (recorded "GetStreamCount 00000000, GetStreamIDs
    // 00000000"; the EVR feeds stream ids it made itself, so the answer
    // only has to be readable).
    {
        Tmp t(m_rt, 8 + 4 * 32);
        if (t.at) {
            (void)m.write_u32(t.at, 0);
            (void)m.write_u32(t.at + 4, 0);
            (void)vcall(m_rt, m, mixer, kXGetStreamCount, {t.at, t.at + 4});
            const u32 nin = std::min<u32>(m.read_u32(t.at).value_or(0), 16);
            const u32 nout = std::min<u32>(m.read_u32(t.at + 4).value_or(0), 16);
            (void)vcall(m_rt, m, mixer, kXGetStreamIds, {nin, t.at + 8, nout, t.at + 8 + 64});
        }
    }
    if (m_lookup_cell == 0) {
        m_lookup_cell = EvrServiceLookup::create(m_mgr, m, m_lookup);
        if (m_lookup_cell == 0) return kEOutOfMemory;
    }
    GuestAddr old = 0, old_mixer = 0, old_manager = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        old = m_presenter;
        old_mixer = m_mixer;
        old_manager = m_manager;
    }
    if (old) release_pointers(m, old);
    if (old_mixer) mixer_release(m, old_mixer);
    GuestAddr manager = 0;
    (void)get_service(m, presenter, MR_VIDEO_RENDER_SERVICE, IID_IDirect3DDeviceManager9, manager);
    // Recorded "trusted pair ... QI(mixer) IID_IMFQualityAdvise inner
    // 00000000, QI(presenter) IID_IMFQualityAdvise no, ... {dfcd8e4d-...}
    // no, ... {1bd0ecb0-...} no": the mixer's first (its quality stays its
    // own, as the presenter's).
    (void)m_rt.release(m, qi(m, mixer, IID_IMFQualityAdvise));
    for (const MfGuid* q : {&IID_IMFQualityAdvise, &kIidQualityAdvise2, &kIidQualProp}) (void)m_rt.release(m, qi(m, presenter, *q));
    m_rt.add_ref(m, presenter);
    m_rt.add_ref(m, mixer);
    {
        std::lock_guard<std::mutex> lock(m_mu);
        m_presenter = presenter;
        m_mixer = mixer;
        m_manager = manager;
        m_clock = clock;
    }
    (void)m_rt.release(m, old);
    (void)m_rt.release(m, old_mixer);
    (void)m_rt.release(m, old_manager);
    // The mixer's service pointers, then it draws on the presenter's device.
    mixer_init(m, mixer);
    event_pass(m, presenter);
    (void)device_id(m, presenter, id);
    // Stream 0's input requirements (recorded "GetInputStreamInfo(0)
    // 00000000, QI(mixer) IID_IMFAttributes inner 00000000"; the EVR hands
    // the mixer the samples it is given, so neither answer changes them).
    {
        Tmp t(m_rt, 32);
        if (t.at) (void)vcall(m_rt, m, mixer, kXGetInputStreamInfo, {0, t.at});
    }
    (void)m_rt.release(m, qi(m, mixer, IID_IMFAttributes));
    // Recorded (== EVR plugins, == EVR rate probe): the trusted-video check
    // ends InitializeRenderer.
    trusted_check(m);
    return kSOk;
}

void EvrPluginHost::mixer_release(Marshaler& m, GuestAddr mixer) {
    // Recorded "set clock call: QI(mixer) IID_IMFTopologyServiceLookupClient,
    // ReleaseServicePointers, QI(mixer) IID_IMFAttributes,
    // ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,0)".
    release_pointers(m, mixer);
    (void)m_rt.release(m, qi(m, mixer, IID_IMFAttributes));
    (void)vcall(m_rt, m, mixer, kXProcessMessage, {kMftSetD3DManager, 0});
}

void EvrPluginHost::mixer_init(Marshaler& m, GuestAddr mixer) {
    // Recorded "QI(mixer) IID_IMFTopologyServiceLookupClient,
    // InitServicePointers, QI(mixer) IID_IMFAttributes,
    // ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,manager)".
    GuestAddr presenter = 0, clock = 0, manager = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        presenter = m_presenter;
        clock = m_clock;
        manager = m_manager;
    }
    if (const GuestAddr lc = qi(m, mixer, IID_IMFTopologyServiceLookupClient)) {
        m_lookup->open(EvrServiceLookup::Caller::Mixer, {mixer, presenter, m_event_cell, clock});
        (void)vcall(m_rt, m, lc, kInitServicePointers, {m_lookup_cell});
        m_lookup->close();
        (void)m_rt.release(m, lc);
    }
    (void)m_rt.release(m, qi(m, mixer, IID_IMFAttributes));
    (void)vcall(m_rt, m, mixer, kXProcessMessage, {kMftSetD3DManager, manager});
}

GuestAddr EvrPluginHost::mixer_ref(Marshaler& m) {
    std::lock_guard<std::mutex> lock(m_mu);
    if (m_mixer) m_rt.add_ref(m, m_mixer);
    return m_mixer;
}

u32 EvrPluginHost::type_supported(Marshaler& m, u32 id, GuestAddr type) {
    // Recorded "type steps call: GetInputStreamInfo(0) 00000000,
    // SetInputType(0,MFVideoFormat_NV12,1) c00d36b4": the mixer's answer.
    const GuestAddr x = mixer_ref(m);
    if (!x) return kEInvalidArg;
    Tmp t(m_rt, 32);
    if (t.at) (void)vcall(m_rt, m, x, kXGetInputStreamInfo, {id, t.at});
    const u32 hr = vcall(m_rt, m, x, kXSetInputType, {id, type, kSetTypeTestOnly});
    (void)m_rt.release(m, x);
    return hr;
}

u32 EvrPluginHost::mixer_service(Marshaler& m, const MfGuid& svc, GuestAddr riid, GuestAddr out) {
    // Recorded "plugins mixer services call: QI(mixer) IID_IMFGetService,
    // GetService(MR_VIDEO_MIXER_SERVICE,IID_IMFTransform) 80004002" and the
    // sink's answer the mixer's ("-> 80004002 NULL"): MFGetService only.
    const GuestAddr x = mixer_ref(m);
    if (!x) return kEInvalidArg;
    u32 hr = kENoInterface;
    if (const GuestAddr gs = qi(m, x, IID_IMFGetService)) {
        Tmp t(m_rt, 16);
        hr = t.at && MfAttributeStore::write_guid(m, t.at, svc) ? vcall(m_rt, m, gs, kGetService, {t.at, riid, out})
                                                               : kEOutOfMemory;
        (void)m_rt.release(m, gs);
    } else if (out) {
        (void)m.write_ptr(out, 0);
    }
    (void)m_rt.release(m, x);
    return hr;
}

void EvrPluginHost::set_clock(Marshaler& m, GuestAddr clock) {
    GuestAddr p = 0, x = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        m_clock = clock;
        p = m_presenter;
        x = m_mixer;
        if (p) m_rt.add_ref(m, p);
        if (x) m_rt.add_ref(m, x);
    }
    // Recorded "plugins presenter set clock call: ... ReleaseServicePointers,
    // QI(presenter) IID_IMFGetService, GetService(MR_VIDEO_RENDER_SERVICE,
    // IID_IMediaEventSink), ..., InitServicePointers": the presenter's
    // pointers go first, the mixer is set up again (its IMediaEventSink
    // lookup asks the presenter), then the presenter's.
    if (p) release_pointers(m, p);
    if (x) {
        mixer_release(m, x);
        mixer_init(m, x);
    }
    if (p) event_pass(m, p);
    (void)m_rt.release(m, p);
    (void)m_rt.release(m, x);
}

void EvrPluginHost::message(Marshaler& m, u32 msg, u64 param) {
    GuestAddr p = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        p = m_presenter;
        if (p) m_rt.add_ref(m, p);
    }
    if (!p) return;
    (void)vcall(m_rt, m, p, kProcessMessage, {msg, param});
    (void)m_rt.release(m, p);
}

void EvrPluginHost::mixer_message(Marshaler& m, u32 msg, u64 param) {
    GuestAddr x = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        x = m_mixer;
        if (x) m_rt.add_ref(m, x);
    }
    if (!x) return;
    (void)vcall(m_rt, m, x, kXProcessMessage, {msg, param});
    (void)m_rt.release(m, x);
}

u32 EvrPluginHost::stream_typed(Marshaler& m, u32 id, GuestAddr type) {
    GuestAddr x = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        x = m_mixer;
        if (x) m_rt.add_ref(m, x);
    }
    if (!x) return kSOk;
    const u32 hr = vcall(m_rt, m, x, kXSetInputType, {id, type, 0});
    if (failed(hr)) {
        (void)m_rt.release(m, x);
        return hr;
    }
    if (id == 0) message(m, kVpInvalidateMediaType);
    // Recorded "set type call: ... SetOutputType(0,MFVideoFormat_RGB32,0),
    // GetInputStreamAttributes(0) 00000000" (the stream's attributes are
    // the mixer's; the EVR keeps none of them).
    Tmp t(m_rt, 8);
    if (t.at) {
        (void)m.write_ptr(t.at, 0);
        if (!failed(vcall(m_rt, m, x, kXGetInputStreamAttributes, {id, t.at})))
            (void)m_rt.release(m, static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0)));
    }
    (void)m_rt.release(m, x);
    return kSOk;
}

u32 EvrPluginHost::sample(Marshaler& m, u32 id, GuestAddr sample, bool gate_on_status) {
    GuestAddr x = 0;
    bool first = false;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        x = m_mixer;
        if (x) m_rt.add_ref(m, x);
        first = m_streaming && !m_started_stream;
        if (first) m_started_stream = true;
    }
    if (!x) return kSOk;
    if (first) (void)vcall(m_rt, m, x, kXProcessMessage, {kMftStartOfStream, 0});
    Tmp t(m_rt, 4);
    if (t.at) {
        (void)m.write_u32(t.at, kInputAcceptData);
        const u32 sh = vcall(m_rt, m, x, kXGetInputStatus, {id, t.at});
        // @p gate_on_status (the default pair): a mixer that does not accept
        // data is not given the sample (recorded == EVR stream sink holders:
        // the default EVR calls GetInputStatus and ProcessInput only when it
        // accepts; no ProcessInput answers MF_E_NOTACCEPTING).
        if (gate_on_status && !failed(sh) && !(m.read_u32(t.at).value_or(kInputAcceptData) & kInputAcceptData)) {
            (void)m_rt.release(m, x);
            return kMF_E_NOTACCEPTING;
        }
    }
    const u32 hr = vcall(m_rt, m, x, kXProcessInput, {id, sample, 0});
    (void)m_rt.release(m, x);
    if (failed(hr)) return hr;
    message(m, kVpProcessInputNotify);
    return kSOk;
}

void EvrPluginHost::end_of_segment(Marshaler& m, u32 id) { mixer_message(m, kMftEndOfStream, id); }

void EvrPluginHost::clock(Marshaler& m, Clock note, i64 system, i64 offset, float rate) {
    GuestAddr p = 0;
    bool begin = false, end = false, step = false;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        p = m_presenter;
        if (p) m_rt.add_ref(m, p);
        if (note == Clock::Rate) m_rate = rate;
        // Learn "Scrubbing" / "How to Write an EVR Presenter" Frame
        // Stepping: a Start while the clock's rate is 0 asks the presenter
        // for one frame. Recorded == EVR scrub session "scrub 0.2 s call:
        // ProcessMessage(MFVP_MESSAGE_BEGINSTREAMING), OnClockStart(offset),
        // ProcessMessage(MFVP_MESSAGE_STEP,1)", the same after each later
        // Start at rate 0 (offset and current position).
        step = note == Clock::Start && m_rate == 0.0f;
        if (note == Clock::Start && !m_streaming) {
            begin = true;
            m_streaming = true;
            m_started_stream = false;
        }
        if (note == Clock::Stop && m_streaming) {
            end = true;
            m_streaming = false;
        }
    }
    if (!p) return;
    // The messages go to the presenter this call holds: a Shutdown racing
    // the clock's Stop must not cut the stop's sequence short (recorded
    // == EVR scrub session "closed call: OnClockStop, FLUSH, ENDSTREAMING").
    auto send = [&](u32 msg, u64 param) { (void)vcall(m_rt, m, p, kProcessMessage, {msg, param}); };
    if (begin) {
        send(kVpBeginStreaming, 0);
        mixer_message(m, kMftBeginStreaming, 0);
    }
    const bool is64 = m.cpu_is_64bit();
    std::vector<u64> a{p};
    push64(a, is64, system);
    if (note == Clock::Start) push64(a, is64, offset);
    if (note == Clock::Rate) a.push_back(float_bits(rate));
    (void)m_rt.call(m, p, static_cast<u32>(note), a.data(), a.size());
    if (step) send(kVpStep, 1);
    if (note == Clock::Stop) {
        send(kVpFlush, 0);
        if (end) send(kVpEndStreaming, 0);
        mixer_message(m, kMftCommandFlush, 0);
        if (end) mixer_message(m, kMftEndStreaming, 0);
    }
    (void)m_rt.release(m, p);
}

bool EvrPluginHost::rate_support(Marshaler& m, u32 slot, u64 a1, u64 a2, GuestAddr out, u32& hr) {
    GuestAddr p = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        p = m_presenter;
        if (p) m_rt.add_ref(m, p);
    }
    if (!p) return false;
    // Recorded == EVR scrub session: each rate query the session makes on
    // the EVR is one "QI(presenter) IID_IMFRateSupport" (Learn "How to
    // Write an EVR Presenter", IMFRateSupport: the presenter sets the
    // rates); a presenter without it leaves the answer to the EVR.
    // Recorded == EVR rate probe "EVR GetFastestRate(forward,0) -> 00000000
    // -99" (likewise GetSlowestRate, IsRateSupported's nearest rate): the
    // presenter is asked into the EVR's own cell ("IsRateSupported(thin=0,
    // 2,nearest)"; NULL stays NULL, "IsRateSupported(thin=0,2,NULL)" under
    // the session's SetRate) and the caller's value is left untouched.
    const GuestAddr rs = qi(m, p, IID_IMFRateSupport);
    (void)m_rt.release(m, p);
    if (!rs) return false;
    Tmp t(m_rt, 8);
    const GuestAddr cell = out ? t.at : 0;
    hr = out && !cell ? kEOutOfMemory : vcall(m_rt, m, rs, slot, {a1, a2, cell});
    (void)m_rt.release(m, rs);
    return true;
}

void EvrPluginHost::flush(Marshaler& m) {
    message(m, kVpFlush);
    mixer_message(m, kMftCommandFlush, 0);
}

void EvrPluginHost::display_changed(Marshaler& m) {
    // Recorded == EVR event sink "after EC_DISPLAY_CHANGED call:
    // ProcessMessage(MFVP_MESSAGE_INVALIDATEMEDIATYPE), ..., QI(presenter)
    // {83a4ce40-...} no".
    message(m, kVpInvalidateMediaType);
    trusted_check(m);
}

void EvrPluginHost::trusted_check(Marshaler& m) {
    // Recorded == EVR rate probe (a probe mixer wrapping the default
    // mixer's IEVRTrustedVideoPlugin and a probe presenter, one log): each
    // pass asks the mixer, then the presenter, a fresh QI per call (released
    // after it). A refused QI ends the check ("trusted pair 0": the
    // presenter's refusal, nothing after it); a pass whose last call failed
    // ends it ("can fails", "mode fails"; the default mixer's
    // MF_E_TRANSFORM_TYPE_NOT_SET before the presenter's S_OK does not).
    // Passes: CanConstrict; IsInTrustedVideoMode; when a plug-in is not in
    // trusted video mode, CanConstrict again ("mode 0"); then
    // DisableImageExport(FALSE). SetConstriction was never called in any
    // recorded combination (the default mixer cannot constrict before its
    // output type is set), so the EVR asks nothing more.
    GuestAddr plugins[2]{};
    {
        std::lock_guard<std::mutex> lock(m_mu);
        plugins[0] = m_mixer;
        plugins[1] = m_presenter;
        for (GuestAddr p : plugins)
            if (p) m_rt.add_ref(m, p);
    }
    Tmp t(m_rt, 8);
    // One pass of IEVRTrustedVideoPlugin slot @p slot; false ends the check.
    // @p all_true gathers the BOOL outs (IsInTrustedVideoMode).
    auto pass = [&](u32 slot, bool with_out, u64 arg, bool& all_true) {
        u32 hr = kSOk;
        all_true = true;
        for (GuestAddr p : plugins) {
            if (p == 0) continue;
            const GuestAddr tp = qi(m, p, kIidEvrTrustedVideoPlugin);
            if (tp == 0) return false;
            if (with_out && t.at) (void)m.write_u32(t.at, 0);
            hr = vcall(m_rt, m, tp, slot, {with_out ? static_cast<u64>(t.at) : arg});
            if (with_out && (failed(hr) || !t.at || m.read_u32(t.at).value_or(0) == 0)) all_true = false;
            (void)m_rt.release(m, tp);
        }
        return !failed(hr);
    };
    bool unused = false, trusted = false;
    if (t.at && pass(kTpCanConstrict, true, 0, unused) && pass(kTpIsInTrustedVideoMode, true, 0, trusted) &&
        (trusted || pass(kTpCanConstrict, true, 0, unused)))
        (void)pass(kTpDisableImageExport, false, 0, unused);
    for (GuestAddr p : plugins) (void)m_rt.release(m, p);
}

u32 EvrPluginHost::presenter_service(Marshaler& m, const MfGuid& svc, GuestAddr riid, GuestAddr out) {
    GuestAddr p = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        p = m_presenter;
        if (p) m_rt.add_ref(m, p);
    }
    if (!p) return kEInvalidArg;
    u32 hr = kENoInterface;
    const GuestAddr gs = qi(m, p, IID_IMFGetService);
    if (gs) {
        Tmp t(m_rt, 16);
        hr = t.at && MfAttributeStore::write_guid(m, t.at, svc) ? vcall(m_rt, m, gs, kGetService, {t.at, riid, out})
                                                               : kEOutOfMemory;
        (void)m_rt.release(m, gs);
    } else if (out) {
        (void)m.write_ptr(out, 0);
    }
    (void)m_rt.release(m, p);
    return hr;
}

void EvrPluginHost::reset(Marshaler& m) {
    GuestAddr p = 0, x = 0, dm = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        p = m_presenter;
        x = m_mixer;
        dm = m_manager;
        m_presenter = m_mixer = m_manager = 0;
        m_streaming = false;
    }
    if (p) release_pointers(m, p);
    if (x) mixer_release(m, x);
    (void)m_rt.release(m, p);
    (void)m_rt.release(m, x);
    (void)m_rt.release(m, dm);
}

void EvrPluginHost::shutdown(Marshaler& m, const std::vector<u32>& streams) {
    GuestAddr p = 0, x = 0, dm = 0, lk = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        p = m_presenter;
        x = m_mixer;
        dm = m_manager;
        lk = m_lookup_cell;
        m_presenter = m_mixer = m_manager = m_lookup_cell = 0;
        m_clock = 0;
        m_streaming = false;
    }
    // Recorded "trusted pair ... shutdown call:
    // ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH) 00000000,
    // ProcessMessage(MFVP_MESSAGE_FLUSH), DeleteInputStream(0) c00d36b3 x2"
    // with one stream: the mixer flushed first; each input is removed when
    // its stream sink goes and again when the media sink drops its streams
    // (the order for several streams is not recorded).
    if (x) (void)vcall(m_rt, m, x, kXProcessMessage, {kMftCommandFlush, 0});
    if (p) (void)vcall(m_rt, m, p, kProcessMessage, {kVpFlush, 0});
    if (x) {
        for (u32 id : streams)
            for (int pass = 0; pass < 2; ++pass) (void)vcall(m_rt, m, x, kXDeleteInputStream, {id});
    }
    if (p) release_pointers(m, p);
    if (x) mixer_release(m, x);
    if (m_events) m_events->detach();
    (void)m_rt.release(m, p);
    (void)m_rt.release(m, x);
    (void)m_rt.release(m, dm);
    (void)m_rt.release(m, lk);
}

}  // namespace vitreo::winapi::evr
