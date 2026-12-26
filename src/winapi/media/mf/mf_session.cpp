// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_session.cpp
/// @brief IMFMediaSession: the state machine, the topology queue, the
/// capabilities and the session events.
///
/// Rules (Learn IMFMediaSession::*, "Media Session Events"; the recorded
/// rows win where they differ, each cited where it is applied):
///  - Every operation is queued and runs in call order on the session's
///    serial work queue; each one ends with its event.
///  - SetTopology resolves at once on the queue (not at Start: recorded
///    "caps immediately -> 0", "caps after 500 ms -> START|SEEK|...", and
///    MESessionTopologySet, MESessionNotifyPresentationTime,
///    MESessionCapabilitiesChanged, MF_TOPOSTATUS_READY with no Start).
///    Output nodes holding an IMFActivate are bound first
///    (ActivateObject(IID_IMFMediaSink), GetStreamSinkById(MF_TOPONODE_STREAMID)).
///    A topology set while another one is current is resolved
///    (MESessionTopologySet) and queued; it plays after the current one
///    ends, continuing its presentation time (recorded "two": MEEndOfPresentation,
///    MF_TOPOSTATUS_ENDED t1, MESessionNotifyPresentationTime start=8666665,
///    MF_TOPOSTATUS_SINK_SWITCHED t2, READY t2, STARTED_SOURCE t2).
///  - NORESOLUTION defers everything to Start (recorded "noresolution
///    full": GetFullTopology(CURRENT) before Start c00d36b2); a topology that
///    is not a full one then gets MF_TOPOSTATUS_READY E_FAIL and
///    MESessionStarted MF_E_INVALIDREQUEST.
///  - CLEAR_CURRENT with a current topology: MESessionTopologySet S_FALSE,
///    VT_EMPTY, nothing else (recorded "clear current").
///  - Unknown SetTopology flags are ignored (recorded "flags").
///  - Capabilities: START and SEEK (source CAN_SEEK) while a topology is
///    current and the session is not closed, PAUSE while started (source
///    CAN_PAUSE), RATE_FORWARD / RATE_REVERSE when every sink answers
///    IMFRateSupport (recorded custom sink caps) and the direction has a
///    rate range, DOES_NOT_USE_NETWORK from the source; every change posts
///    MESessionCapabilitiesChanged with the caps and the delta.
///  - Close: MESessionCapabilitiesChanged (-START|SEEK) then MESessionClosed;
///    the media sinks are shut down (recorded custom sink "after Shutdown
///    calls: Shutdown"), the application's source is not. Calls after Close
///    return S_OK and post nothing (recorded "twice ... after Close").
///  - After Shutdown every method is MF_E_SHUTDOWN (M0 "after Shutdown ...").
///  - Rates (recorded "== Session rates"): a direction change or rate 0
///    while started or paused is ignored (S_OK, no event); an unsupported
///    rate posts MESessionRateChanged with the failure; with no topology
///    MESessionRateChanged MF_E_INVALIDREQUEST; the event value is the rate
///    (VT_R4).

#include "winapi/media/mf/mf_session.hpp"

#include "winapi/media/mf/mf_session_services.hpp"

#include "winapi/media/mf/mf_aggregate_source.hpp"
#include "winapi/media/mf/mf_clock.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mf/mf_topo_loader.hpp"
#include "winapi/media/mf/mf_topology.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_events.hpp"
#include "winapi/media/mfplat/mf_export_args.hpp"
#include "winapi/media/mfplat/mf_work_queues.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace vitreo::winapi::inline mf {

namespace {

using namespace mfsession;
using mfsession::MF_LOW_LATENCY;
using mfsession::MF_RATE_CONTROL_SERVICE;
using Item = MfAttributeStore::Item;

constexpr u32 S_OK_HR = 0;
constexpr u32 S_FALSE_HR = 1;
constexpr u32 E_NOTIMPL_HR = 0x80004001u;
constexpr u32 E_NOINTERFACE_HR = 0x80004002u;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_FAIL_HR = 0x80004005u;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr u16 kVtR4 = 4;

[[nodiscard]] bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

// mfidl.h: IMFActivate ActivateObject 33; IMFMediaSink GetStreamSinkById 8;
// IMFTopoLoader Load 3.
constexpr u32 kActivateObject = 33, kSinkById = 8, kLoaderLoad = 3;
// IPersist (objidl.h): GetClassID 3.
constexpr u32 kPersistGetClassID = 3;
const MfGuid kIidIPersist = MfObjectTable::iid(MfIface::Persist);
// IMFQualityManager (mfidl.h): NotifyTopology 3, NotifyPresentationClock 4,
// NotifyProcessInput 5, NotifyProcessOutput 6, NotifyQualityEvent 7, Shutdown 8.
constexpr u32 kQmTopology = 3, kQmClock = 4, kQmInput = 5, kQmOutput = 6, kQmEvent = 7, kQmShutdown = 8;
// IMFTransform::GetAttributes 8; IMFAttributes::SetUINT32 21.
constexpr u32 kMftGetAttributes = 8, kAttrSetUint32 = 21;
constexpr u32 REGDB_E_CLASSNOTREG_HR = 0x80040154u;

struct Tmp {
    MfRuntime& rt;
    GuestAddr at;
    Tmp(MfRuntime& r, u32 n) : rt(r), at(r.task_alloc(n)) {}
    ~Tmp() { rt.task_free(at); }
};

u32 vcall(MfRuntime& rt, Marshaler& m, GuestAddr obj, u32 slot, std::initializer_list<u64> rest) {
    std::vector<u64> a{obj};
    a.insert(a.end(), rest.begin(), rest.end());
    return rt.call(m, obj, slot, a.data(), a.size());
}

GuestAddr qi(MfRuntime& rt, Marshaler& m, GuestAddr obj, const MfGuid& iid) {
    if (obj == 0) return 0;
    Tmp t(rt, 24);
    if (!t.at || !MfAttributeStore::write_guid(m, t.at, iid)) return 0;
    (void)m.write_ptr(t.at + 16, 0);
    if (failed(rt.query(m, obj, t.at, t.at + 16))) return 0;
    return static_cast<GuestAddr>(m.read_ptr(t.at + 16).value_or(0));
}

Item u32_attr(const MfGuid& key, u32 v) {
    Item it;
    it.key = key;
    it.vt = kVtUi4;
    it.u32v = v;
    return it;
}
Item u64_attr(const MfGuid& key, u64 v) {
    Item it;
    it.key = key;
    it.vt = kVtUi8;
    it.u64v = v;
    return it;
}
Item unknown_value(GuestAddr p) {
    Item it;
    if (p == 0) return it;
    it.vt = kVtUnknown;
    it.punk = p;
    return it;
}
Item r4_value(float f) {
    Item it;
    it.vt = kVtR4;
    std::memcpy(it.raw.data(), &f, 4);
    return it;
}

void unimplemented(const char* what) {
    static std::mutex mu;
    static std::vector<std::string> seen;
    std::lock_guard<std::mutex> lock(mu);
    for (const auto& s : seen)
        if (s == what) return;
    seen.emplace_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mf!IMFMediaSession: %s\n", what);
}

}  // namespace

// ---------------------------------------------------------------------------
// Creation
// ---------------------------------------------------------------------------

MfMediaSessionObject::MfMediaSessionObject(MfPlatManager& mgr) : m_mgr(mgr), m_rt(mgr.runtime()) {}

MfMediaSessionObject::~MfMediaSessionObject() = default;

u32 MfMediaSessionObject::create(MfPlatManager& mgr, Marshaler& m, GuestAddr config, GuestAddr out, bool pmp_proxy) {
    // Recorded "config MFCreateMediaSession(NULL, NULL): exception": Windows
    // faults; Vitreo answers E_POINTER.
    if (out == 0) return E_POINTER_HR;
    (void)m.write_ptr(out, 0);
    MfRuntime& rt = mgr.runtime();
    auto s = std::make_shared<MfMediaSessionObject>(mgr);
    s->m_pmp_proxy = pmp_proxy;
    const GuestAddr cell = rt.table.create(m, s, MfIface::MediaSession);
    if (cell == 0) return E_OUTOFMEMORY_HR;
    if (const u32 hr = s->init(m, cell, config); failed(hr)) {
        (void)s->shutdown(m);
        (void)rt.release(m, cell);
        return hr;
    }
    if (m.write_ptr(out, cell).is_err()) {
        (void)s->shutdown(m);
        (void)rt.release(m, cell);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u32 mf_create_media_session(MfPlatManager& mgr, Marshaler& m, GuestAddr config, GuestAddr out) {
    return MfMediaSessionObject::create(mgr, m, config, out);
}

u32 mf_create_pmp_media_session(MfPlatManager& mgr, Marshaler& m, u32 flags, GuestAddr config, GuestAddr out,
                                GuestAddr enabler_out) {
    // Learn MFCreatePMPMediaSession. Every flag value is accepted (recorded
    // "create 4 / 0x80000000 -> 00000000"); *ppEnablerActivate is NULL for
    // clear content ("session NULL"), and the pointer may be NULL. Vitreo
    // has no protected media path process: without MFPMPSESSION_IN_PROCESS
    // (2) the session is the in-process one behind the proxy's interface
    // list (its clock and time source stay in-process; plan open rows).
    if (enabler_out) (void)m.write_ptr(enabler_out, 0);
    constexpr u32 kInProcess = 2;
    return MfMediaSessionObject::create(mgr, m, config, out, (flags & kInProcess) == 0);
}

MfSessionPresentation::Hooks MfMediaSessionObject::hooks(std::shared_ptr<std::weak_ptr<MfSessionPresentation>> weak_pres) {
    std::weak_ptr<MfMediaSessionObject> w = weak_from_this();
    MfSessionPresentation::Hooks h;
    h.post = [w](Marshaler& pm, std::function<void(Marshaler&)> f, std::function<void(Marshaler&)> drop) {
        if (auto self = w.lock()) self->post(pm, std::move(f), std::move(drop));
        else if (drop) drop(pm);  // the session is gone
    };
    h.note = [w, weak_pres](Marshaler& nm, MfSessionPresentation::Note n, u32 status, GuestAddr node) {
        if (auto self = w.lock()) self->on_note(nm, *weak_pres, n, status, node);
    };
    if (m_qm) {
        h.quality = [w](Marshaler& qm, MfSessionPresentation::Quality q, GuestAddr a, GuestAddr b) {
            if (auto self = w.lock()) self->notify_quality(qm, q, a, b);
        };
    }
    h.forward = [w](Marshaler& fm, GuestAddr ev) {
        // The source's event object as it is (recorded "sequencer event
        // MENewPresentation -> 00000000 value=VT_UNKNOWN": the application
        // reads the next segment's descriptor from it).
        auto self = w.lock();
        if (!self) return;
        {
            std::lock_guard<std::mutex> lock(self->m_forward_mutex);
            if (self->m_defer_forward) {
                self->m_rt.add_ref(fm, ev);
                self->m_deferred_forward.push_back(ev);
                return;
            }
        }
        if (self->m_queue && !self->m_closed) (void)self->m_queue->queue_event(fm, ev);
    };
    h.shared_source = [w](Marshaler& sm, GuestAddr identity) -> std::shared_ptr<MfReaderSource> {
        auto self = w.lock();
        if (!self) return nullptr;
        for (auto& e : self->presentations())
            if (auto rs = e->pres->reader_for(sm, identity)) return rs;
        return nullptr;
    };
    h.shared_stream_sink = [w](Marshaler&, GuestAddr identity) -> std::shared_ptr<MfStreamSinkDriver> {
        auto self = w.lock();
        if (!self) return nullptr;
        for (auto& e : self->presentations())
            if (auto d = e->pres->stream_sink_for(identity)) return d;
        return nullptr;
    };
    h.shared_media_sink = [w](Marshaler&, GuestAddr ms) -> std::shared_ptr<MfSinkDriver> {
        auto self = w.lock();
        if (!self) return nullptr;
        for (auto& e : self->presentations())
            if (auto d = e->pres->media_sink_for(ms)) return d;
        return nullptr;
    };
    return h;
}

void MfMediaSessionObject::notify_quality(Marshaler& m, MfSessionPresentation::Quality q, GuestAddr a, GuestAddr b) {
    // Learn IMFQualityManager::NotifyProcessInput / NotifyProcessOutput /
    // NotifyQualityEvent; the manager's answers change nothing (recorded
    // "first NotifyProcessInput(...) -> c00da02c" and the run playing on).
    const GuestAddr qm = m_qm;
    if (!qm) return;
    switch (q) {
        case MfSessionPresentation::Quality::ProcessInput: (void)vcall(m_rt, m, qm, kQmInput, {a, 0, b}); break;
        case MfSessionPresentation::Quality::ProcessOutput: (void)vcall(m_rt, m, qm, kQmOutput, {a, 0, b}); break;
        case MfSessionPresentation::Quality::Event: (void)vcall(m_rt, m, qm, kQmEvent, {a, b}); break;
    }
}

u32 MfMediaSessionObject::init(Marshaler& m, GuestAddr self, GuestAddr config) {
    m_self = self;
    Tmp t(m_rt, 16);
    if (!t.at) return E_OUTOFMEMORY_HR;
    if (const u32 hr = m_mgr.events().create_queue(m, t.at); failed(hr)) return hr;
    m_queue_cell = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    m_queue = m_rt.table.find_as<MfEventQueueObject>(m_queue_cell);
    (void)m.write_u32(t.at, 0);
    if (const u32 hr = m_mgr.queues().allocate_serial(m, MfWorkQueues::kStandard, t.at); failed(hr)) return hr;
    m_work_queue = m.read_u32(t.at).value_or(0);
    (void)m.write_ptr(t.at, 0);
    if (const u32 hr = mf_create_presentation_clock(m_mgr, m, t.at); failed(hr)) return hr;
    m_clock_cell = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    m_clock = m_rt.table.find_as<MfPresentationClockObject>(m_clock_cell);
    (void)m.write_ptr(t.at, 0);
    if (const u32 hr = mf_create_system_time_source(m_mgr, m, t.at); failed(hr)) return hr;
    m_time_source = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    if (!m_queue || !m_clock) return E_OUTOFMEMORY_HR;
    // The clock gets its time source at the first Start (recorded "config
    // plain time source -> c00d9c41" once READY, "running time source ->
    // 00000000 ... characteristics=0000000a").
    return configure(m, config);
}

u32 MfMediaSessionObject::configure(Marshaler& m, GuestAddr config) {
    // Learn "Media Session Attributes" (MF_SESSION_*), MF_LOW_LATENCY; the
    // recorded == Session config rows decide every case below. A key of
    // another type than the documented one is ignored (recorded "as UINT32",
    // "GLOBAL_TIME as GUID" -> S_OK, the default behaviour).
    std::optional<MfGuid> loader_clsid, qm_clsid;
    if (config) {
        u32 hr = 0;
        auto items = MfAttributeStore::read_any(m_rt, m, config, hr);
        if (!items) return hr;
        for (const auto& it : *items) {
            if (it.key == MF_SESSION_TOPOLOADER && it.vt == kVtClsid) loader_clsid = it.guid;
            else if (it.key == MF_SESSION_QUALITY_MANAGER && it.vt == kVtClsid) qm_clsid = it.guid;
            else if (it.key == MF_SESSION_CONTENT_PROTECTION_MANAGER && it.vt == kVtClsid) m_cpm_clsid = it.guid;
            else if (it.key == MF_SESSION_GLOBAL_TIME && it.vt == kVtUi4) m_global_time = it.u32v != 0;
            else if (it.key == MF_LOW_LATENCY && it.vt == kVtUi4) m_low_latency = it.u32v != 0;
            // MF_SESSION_REMOTE_SOURCE_MODE and MF_SESSION_SERVER_CONTEXT
            // only matter to a remote (PMP server) source; there is none
            // (recorded "REMOTE_SOURCE_MODE=1", "SERVER_CONTEXT blob" -> S_OK).
        }
    }
    Tmp t(m_rt, 8);
    if (!t.at) return E_OUTOFMEMORY_HR;
    if (loader_clsid && !(*loader_clsid == MfGuid{})) {
        // CoCreateInstance(clsid, IID_IMFTopoLoader) now; a class that
        // cannot be made leaves the in-box loader (recorded "TOPOLOADER
        // unregistered / failing factory / = qm class -> 00000000" and the
        // runs over them playing).
        (void)m.write_ptr(t.at, 0);
        const u32 hr = m_rt.services.co_create_instance
                           ? m_rt.services.co_create_instance(m, *loader_clsid, IID_IMFTopoLoader, t.at)
                           : REGDB_E_CLASSNOTREG_HR;
        const GuestAddr l = failed(hr) ? 0 : static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
        if (l) m_loader = l;
    }
    if (qm_clsid && !(*qm_clsid == MfGuid{})) {
        // CoCreateInstance(clsid, IID_IMFQualityManager): its failure is the
        // creation's (recorded "unregistered -> 80040154", "failing factory
        // -> 80004005", "= loader class -> 80004002"), then
        // NotifyPresentationClock(the session's clock) (recorded "qm calls:
        // qm factory CreateInstance(...), NotifyPresentationClock(clock)").
        // GUID_NULL: no quality manager (recorded: no call, plays).
        (void)m.write_ptr(t.at, 0);
        const u32 hr = m_rt.services.co_create_instance
                           ? m_rt.services.co_create_instance(m, *qm_clsid, IID_IMFQualityManager, t.at)
                           : REGDB_E_CLASSNOTREG_HR;
        if (failed(hr)) return hr;
        m_qm = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
        if (!m_qm) return E_POINTER_HR;
        (void)vcall(m_rt, m, m_qm, kQmClock, {m_clock_cell});
    }
    // No MF_SESSION_QUALITY_MANAGER: Learn names the standard quality
    // manager. Vitreo's (mf_quality_manager.hpp) answers every per-sample
    // notification MF_E_QM_INVALIDSTATE and changes nothing (recorded "==
    // Quality", and "config plain node 5 ... IMFQualityAdvise: drop 0 level
    // 0" equal to the run with a probe manager), so the session makes no
    // calls when none was configured.
    return S_OK_HR;
}

u32 MfMediaSessionObject::load(Marshaler& m, GuestAddr partial, GuestAddr& full) {
    full = 0;
    // pCurrentTopo is the previous Load's output (recorded "Load(input=t2,
    // current=t1 previous output)", "SetTopology(IMMEDIATE) t1 ... current=t2
    // previous output"); NULL for the first.
    u32 hr;
    if (m_loader) {
        Tmp t(m_rt, 8);
        if (!t.at) return E_OUTOFMEMORY_HR;
        (void)m.write_ptr(t.at, 0);
        hr = vcall(m_rt, m, m_loader, kLoaderLoad, {partial, t.at, m_last_full});
        full = failed(hr) ? 0 : static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
        if (!failed(hr) && !full) hr = E_POINTER_HR;
    } else {
        hr = mf_topo_load(m_mgr, m, partial, m_last_full, full);
    }
    if (failed(hr)) {
        if (full) (void)m_rt.release(m, full);
        full = 0;
        return hr;
    }
    if (m_last_full) (void)m_rt.release(m, m_last_full);
    m_rt.add_ref(m, full);
    m_last_full = full;
    return S_OK_HR;
}

void MfMediaSessionObject::apply_low_latency(Marshaler& m, GuestAddr full) {
    // Recorded "low latency 1 topology MF_LOW_LATENCY -> 00000000 1", "node
    // 2 ...: node MF_LOW_LATENCY -> 00000000 1, mft MF_LOW_LATENCY ->
    // 00000000 1" for every transform node (the session writes the topology,
    // the node and the MFT's own attribute store); without the attribute
    // nothing is written ("low latency 0 ... c00d36e6").
    if (!m_low_latency || !full) return;
    Tmp t(m_rt, 24);
    if (!t.at || !MfAttributeStore::write_guid(m, t.at, MF_LOW_LATENCY)) return;
    (void)vcall(m_rt, m, full, kAttrSetUint32, {t.at, 1});
    MfTopologyView v;
    if (failed(mf_read_topology(m_rt, m, full, v))) return;
    for (const auto& n : v.nodes) {
        if (n.type != static_cast<u32>(MfNodeType::Transform)) continue;
        (void)vcall(m_rt, m, n.cell, kAttrSetUint32, {t.at, 1});
        const GuestAddr x = qi(m_rt, m, n.object, mfsession::IID_IMFTransform);
        if (!x) continue;
        (void)m.write_ptr(t.at + 16, 0);
        if (!failed(vcall(m_rt, m, x, kMftGetAttributes, {t.at + 16}))) {
            if (const GuestAddr a = static_cast<GuestAddr>(m.read_ptr(t.at + 16).value_or(0))) {
                (void)vcall(m_rt, m, a, kAttrSetUint32, {t.at, 1});
                (void)m_rt.release(m, a);
            }
        }
        (void)m_rt.release(m, x);
    }
    v.release(m_rt, m);
}

// ---------------------------------------------------------------------------
// Interfaces
// ---------------------------------------------------------------------------

std::optional<MfIface> MfMediaSessionObject::query(const MfGuid& iid) const {
    // Recorded "session QI yes: IMFMediaEventGenerator, IMFGetService,
    // IMFRateSupport, IMFRateControl, IMarshal, IMFMediaSession" (no
    // IMFShutdown; IMarshal: answers_marshal).
    if (iid == MfObjectTable::iid(MfIface::MediaSession) || iid == MfObjectTable::iid(MfIface::MediaEventGenerator))
        return MfIface::MediaSession;
    if (iid == MfObjectTable::iid(MfIface::GetService)) return MfIface::GetService;
    // The PMP session outside MFPMPSESSION_IN_PROCESS is a proxy answering
    // only these three (recorded "config pmp 0 QI yes: IMFMediaSession,
    // IMFMediaEventGenerator, IMFGetService").
    if (m_pmp_proxy) return std::nullopt;
    if (iid == MfObjectTable::iid(MfIface::RateSupport)) return MfIface::RateSupport;
    if (iid == MfObjectTable::iid(MfIface::RateControl)) return MfIface::RateControl;
    return std::nullopt;
}

u64 MfMediaSessionObject::call(MfIface iface, u32 slot, Marshaler& m) {
    switch (iface) {
        case MfIface::GetService: {
            if (slot != 3) return E_NOTIMPL_HR;
            MfGuid svc{}, iid{};
            if (!MfAttributeStore::read_guid(m, m.arg_ptr(1), svc) || !MfAttributeStore::read_guid(m, m.arg_ptr(2), iid))
                return E_POINTER_HR;
            if (m.arg_ptr(3) == 0) return E_POINTER_HR;
            return get_service(m, svc, iid, m.arg_ptr(3));
        }
        case MfIface::RateSupport: {
            if (slot == 3 || slot == 4) {
                float r = 0.0f;
                const u32 hr = rate_limit(m, m.arg32(1), m.arg32(2) != 0, slot == 4, r);
                if (failed(hr)) return hr;
                if (m.arg_ptr(3) == 0) return E_POINTER_HR;
                u32 bits = 0;
                std::memcpy(&bits, &r, 4);
                return m.write_u32(m.arg_ptr(3), bits).is_ok() ? S_OK_HR : E_POINTER_HR;
            }
            if (slot == 5) {
                float nearest = 0.0f;
                const u32 hr = is_rate_supported(m, m.arg32(1) != 0, m.arg_f32(2), &nearest);
                if (const GuestAddr p = m.arg_ptr(3)) {
                    u32 bits = 0;
                    std::memcpy(&bits, &nearest, 4);
                    (void)m.write_u32(p, bits);
                }
                return hr;
            }
            return E_NOTIMPL_HR;
        }
        case MfIface::RateControl: {
            if (slot == 3) return set_rate(m, m.arg32(1) != 0, m.arg_f32(2));
            if (slot == 4) {
                bool thin = false;
                float r = 1.0f;
                const u32 hr = get_rate(thin, r);
                if (failed(hr)) return hr;
                if (const GuestAddr p = m.arg_ptr(1)) (void)m.write_u32(p, thin ? 1u : 0u);
                if (const GuestAddr p = m.arg_ptr(2)) {
                    u32 bits = 0;
                    std::memcpy(&bits, &r, 4);
                    (void)m.write_u32(p, bits);
                }
                return S_OK_HR;
            }
            return E_NOTIMPL_HR;
        }
        case MfIface::MediaSession: break;
        default: return E_NOTIMPL_HR;
    }
    if (slot >= 3 && slot <= 6) {
        // IMFMediaEventGenerator over the session's event queue (QueueEvent
        // is the queue's QueueEventParamVar).
        std::shared_ptr<MfEventQueueObject> q;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_shutdown) return kMF_E_SHUTDOWN;
            q = m_queue;
        }
        return q->call(MfIface::MediaEventQueue, slot == 6 ? 7 : slot, m);
    }
    switch (slot) {
        case 7: return set_topology(m, m.arg32(1), m.arg_ptr(2));
        case 8: return clear_topologies(m);
        case 9: {
            // Recorded "Start(NULL guid) -> 80004003", "Start(GUID_NULL, NULL) -> 80004003".
            if (is_shut_down_locked_free()) return kMF_E_SHUTDOWN;
            MfGuid fmt{};
            if (m.arg_ptr(1) == 0 || m.arg_ptr(2) == 0) return E_POINTER_HR;
            if (!MfAttributeStore::read_guid(m, m.arg_ptr(1), fmt)) return E_POINTER_HR;
            Item pos;
            if (!MfAttributeStore::read_propvariant(m, m.arg_ptr(2), pos)) return E_POINTER_HR;
            return start(m, fmt, pos);
        }
        case 10: return pause(m);
        case 11: return stop(m);
        case 12: return close(m);
        case 13: return shutdown(m);
        case 14: {  // GetClock(IMFClock**)
            if (is_shut_down_locked_free()) return kMF_E_SHUTDOWN;
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_HR;
            m_rt.add_ref(m, m_clock_cell);
            return m.write_ptr(out, m_clock_cell).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 15: {  // GetSessionCapabilities(DWORD*)
            if (is_shut_down_locked_free()) return kMF_E_SHUTDOWN;
            if (m.arg_ptr(1) == 0) return E_POINTER_HR;
            u32 caps = 0;
            (void)capabilities(caps);
            return m.write_u32(m.arg_ptr(1), caps).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 16: {  // GetFullTopology(DWORD, TOPOID, IMFTopology**)
            const mfx::Args a(m, "pdqp");
            if (is_shut_down_locked_free()) return kMF_E_SHUTDOWN;
            const GuestAddr out = a.p(3);
            if (out == 0) return E_POINTER_HR;
            (void)m.write_ptr(out, 0);
            GuestAddr t = 0;
            const u32 hr = full_topology(m, a.d(1), a.q(2), t);
            if (failed(hr)) return hr;
            return m.write_ptr(out, t).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        default: return E_NOTIMPL_HR;
    }
}

bool MfMediaSessionObject::is_shut_down_locked_free() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_shutdown;
}

void MfMediaSessionObject::on_final_release(Marshaler& m) {
    // Learn: the application must call Shutdown; the last Release without
    // it does the same work, so nothing calls into a released object.
    (void)shutdown(m);
}

// ---------------------------------------------------------------------------
// The serial queue
// ---------------------------------------------------------------------------

void MfMediaSessionObject::post(Marshaler& m, std::function<void(Marshaler&)> f, std::function<void(Marshaler&)> drop) {
    // @p drop runs instead of @p f when the work can no longer run on the
    // serial queue (shut down, or the session gone): the engine's re-posted
    // events drop the references they carry there.
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) {
            if (drop) drop(m);
            return;
        }
        ++m_pending;
    }
    std::weak_ptr<MfMediaSessionObject> w = weak_from_this();
    auto work = std::make_shared<std::pair<std::function<void(Marshaler&)>, std::function<void(Marshaler&)>>>(
        std::move(f), std::move(drop));
    const u32 hr = m_mgr.queues().put_host(m, m_work_queue, [w, work](Marshaler& wm) {
        auto self = w.lock();
        if (!self) {
            if (work->second) work->second(wm);
            return;
        }
        {
            std::lock_guard<std::recursive_mutex> exec(self->m_exec);
            bool live = false;
            {
                std::lock_guard<std::mutex> lock(self->m_mutex);
                live = !self->m_shutdown;
            }
            if (live) work->first(wm);
            else if (work->second) work->second(wm);
        }
        std::lock_guard<std::mutex> lock(self->m_mutex);
        if (self->m_pending) --self->m_pending;
    });
    if (failed(hr)) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_pending) --m_pending;
        }
        if (work->second) work->second(m);
    }
}

u32 MfMediaSessionObject::enqueue(Marshaler& m, Op op) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_SHUTDOWN;
        m_ops.push_back(std::move(op));
    }
    post(m, [this](Marshaler& wm) { run_next(wm); });
    return S_OK_HR;
}

void MfMediaSessionObject::run_next(Marshaler& m) {
    Op op;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_busy || m_ops.empty()) return;
        op = std::move(m_ops.front());
        m_ops.pop_front();
        m_busy = true;
    }
    op(m);
}

void MfMediaSessionObject::op_done(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_busy = false;
    }
    run_next(m);
}

bool MfMediaSessionObject::idle() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_ops.empty() && !m_busy && m_pending == 0;
}

// ---------------------------------------------------------------------------
// Events and capabilities
// ---------------------------------------------------------------------------

void MfMediaSessionObject::event(Marshaler& m, u32 type, u32 status, const Item& value, const std::vector<Item>& attrs) {
    const GuestAddr ev = m_mgr.events().new_event(m, type, MfGuid{}, status, value);
    if (ev == 0) return;
    if (auto obj = m_rt.table.find_as<MfMediaEventObject>(ev))
        for (const auto& a : attrs) obj->attrs.set(m, a);
    if (m_queue) (void)m_queue->queue_event(m, ev);
    (void)m_rt.release(m, ev);
}

void MfMediaSessionObject::topology_status(Marshaler& m, const Entry& e, u32 status, u32 hr) {
    event(m, kMESessionTopologyStatus, hr, unknown_value(e.full ? e.full : e.partial),
          {u32_attr(MF_EVENT_TOPOLOGY_STATUS, status)});
}

u32 MfMediaSessionObject::compute_caps(Marshaler& m) const {
    (void)m;
    if (!m_current || !m_current->pres) return 0;
    const u32 chars = m_current->pres->source_characteristics();
    u32 caps = m_rate_caps;
    if (!m_closed) {
        caps |= kMFSESSIONCAP_START;
        if (chars & mfsrc::kMfMediaSourceCanSeek) caps |= kMFSESSIONCAP_SEEK;
    }
    if (m_state == State::Started && (chars & mfsrc::kMfMediaSourceCanPause)) caps |= kMFSESSIONCAP_PAUSE;
    if (chars & mfsrc::kMfMediaSourceDoesNotUseNetwork) caps |= kMFSESSIONCAP_DOES_NOT_USE_NETWORK;
    return caps;
}

void MfMediaSessionObject::evaluate_sink_rates(Marshaler& m) {
    if (!m_current || !m_current->pres) return;
    bool fwd = false, rev = false;
    m_current->pres->sink_rate_pair(m, fwd, rev);
    u32 caps = m_base_rate_caps;
    if (!fwd) caps &= ~kMFSESSIONCAP_RATE_FORWARD;
    if (!rev) caps &= ~kMFSESSIONCAP_RATE_REVERSE;
    m_rate_caps = caps;
}

void MfMediaSessionObject::update_caps(Marshaler& m) {
    // Recorded == EVR rate phases (a probe presenter answering the EVR's
    // IMFRateSupport): every capability update (topology ready, Start,
    // Pause, Stop, Close) is two rate evaluations on the sinks, each
    // GetFastestRate(FORWARD, TRUE) + (REVERSE, TRUE); their place among
    // the sinks' clock notifications is thread-timed (x64 and x86 differ).
    evaluate_sink_rates(m);
    evaluate_sink_rates(m);
    const u32 now = compute_caps(m);
    u32 old = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        old = m_caps;
        if (now == old) return;
        m_caps = now;
    }
    event(m, kMESessionCapabilitiesChanged, S_OK_HR, {},
          {u32_attr(MF_EVENT_SESSIONCAPS, now), u32_attr(MF_EVENT_SESSIONCAPS_DELTA, now ^ old)});
}

u32 MfMediaSessionObject::capabilities(u32& out) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_shutdown) return kMF_E_SHUTDOWN;
    out = m_caps;
    return S_OK_HR;
}

// ---------------------------------------------------------------------------
// Public operations
// ---------------------------------------------------------------------------

u32 MfMediaSessionObject::set_topology(Marshaler& m, u32 flags, GuestAddr topology) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_SHUTDOWN;
        // Recorded "twice SetTopology after Close -> 00000000", no event.
        if (m_closed) return S_OK_HR;
    }
    auto e = std::make_shared<Entry>();
    e->flags = flags;
    if (topology) {
        // Recorded M0 "SetTopology(empty) -> 80070057".
        MfTopologyView v;
        if (const u32 hr = mf_read_topology(m_rt, m, topology, v); failed(hr)) return hr;
        const bool empty = v.nodes.empty();
        e->id = v.id;
        std::optional<u64> pstart, pstop;
        for (const auto& it : v.attributes) {
            if (it.key == MF_TOPOLOGY_PROJECTSTART && it.vt == kVtUi8) pstart = it.u64v;
            if (it.key == MF_TOPOLOGY_PROJECTSTOP && it.vt == kVtUi8) pstop = it.u64v;
        }
        v.release(m_rt, m);
        if (empty) return E_INVALIDARG_HR;
        // MF_SESSION_GLOBAL_TIME: the topology carries its project times
        // (recorded "global time project times SetTopology -> 00000000");
        // without them, or project times without global time, SetTopology
        // refuses at once and posts nothing (recorded "global time grabbers
        // SetTopology -> c00d5215", "project times SetTopology -> c00d5215").
        if (m_global_time ? !(pstart && pstop) : (pstart || pstop)) return kMF_E_TOPO_INVALID_TIME_ATTRIBUTES;
        if (m_global_time && *pstart != 0) {
            // A topology that does not start the project (a later piece of
            // a sequence) is unrecorded; refused rather than played at the
            // wrong time.
            unimplemented("MF_SESSION_GLOBAL_TIME with MF_TOPOLOGY_PROJECTSTART != 0");
            return kMF_E_TOPO_INVALID_TIME_ATTRIBUTES;
        }
        e->project_stop = m_global_time ? pstop : std::nullopt;
        m_rt.add_ref(m, topology);
        e->partial = topology;
    }
    return enqueue(m, [this, e](Marshaler& wm) { op_set_topology(wm, e); });
}

u32 MfMediaSessionObject::clear_topologies(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_SHUTDOWN;
        if (m_closed) return S_OK_HR;
    }
    return enqueue(m, [this](Marshaler& wm) {
        // Learn IMFMediaSession::ClearTopologies: the queued topologies
        // (not the current one) are dropped; recorded "clear":
        // MESessionTopologiesCleared S_OK and GetFullTopology(CURRENT) still t1.
        std::deque<std::shared_ptr<Entry>> q;
        q.swap(m_queued);
        for (auto& e : q) m_retired.push_back(e);
        event(wm, kMESessionTopologiesCleared, S_OK_HR);
        op_done(wm);
    });
}

u32 MfMediaSessionObject::start(Marshaler& m, const MfGuid& format, const Item& position) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_SHUTDOWN;
        if (m_closed) return S_OK_HR;  // recorded "twice Start after Close -> 00000000"
    }
    return enqueue(m, [this, format, position](Marshaler& wm) { op_start(wm, format, position); });
}

u32 MfMediaSessionObject::pause(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_SHUTDOWN;
        if (m_closed) return S_OK_HR;
    }
    return enqueue(m, [this](Marshaler& wm) { op_pause(wm); });
}

u32 MfMediaSessionObject::stop(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_SHUTDOWN;
        if (m_closed) return S_OK_HR;
    }
    return enqueue(m, [this](Marshaler& wm) { op_stop(wm); });
}

u32 MfMediaSessionObject::close(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_SHUTDOWN;
        if (m_closed) return S_OK_HR;  // recorded "Close twice -> 00000000", one MESessionClosed
    }
    return enqueue(m, [this](Marshaler& wm) { op_close(wm); });
}

u32 MfMediaSessionObject::set_rate(Marshaler& m, bool thin, float rate) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_SHUTDOWN;
    }
    return enqueue(m, [this, thin, rate](Marshaler& wm) { op_rate(wm, thin, rate); });
}

u32 MfMediaSessionObject::get_rate(bool& thin, float& rate) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_shutdown) return kMF_E_SHUTDOWN;
    thin = m_thin;  // recorded "no topology GetRate -> 00000000 thin=0 rate=1.000"
    rate = m_rate;
    return S_OK_HR;
}

u32 MfMediaSessionObject::full_topology(Marshaler& m, u32 flags, u64 id, GuestAddr& out) {
    out = 0;
    std::lock_guard<std::recursive_mutex> exec(m_exec);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_SHUTDOWN;
    }
    // Recorded "GetFullTopology(CURRENT) before Start -> c00d36b2" until
    // the current topology is resolved, "GetFullTopology(0, t1 id) -> t1",
    // "(0, 12345) -> c00d36b2", "(0, 0) -> c00d36b2", and the topology that
    // ended is no longer found by id after the switch.
    GuestAddr t = 0;
    if (flags & kMFSESSION_GETFULLTOPOLOGY_CURRENT) {
        if (m_current && m_current->resolved) t = m_current->full;
    } else {
        if (m_current && m_current->resolved && m_current->id == id) t = m_current->full;
        for (const auto& e : m_queued)
            if (!t && e->resolved && e->id == id) t = e->full;
    }
    if (!t) return kMF_E_INVALIDREQUEST;
    m_rt.add_ref(m, t);
    out = t;
    return S_OK_HR;
}

// ---------------------------------------------------------------------------
// Topologies
// ---------------------------------------------------------------------------

u32 MfMediaSessionObject::bind(Marshaler& m, Entry& e, GuestAddr& bound) {
    bound = 0;
    // Bind the activates on a copy of the caller's topology (the caller's
    // nodes keep their objects).
    GuestAddr clone = 0;
    auto vt = m_rt.table.find_as<MfTopologyObject>(e.partial);
    if (vt) {
        Tmp t(m_rt, 8);
        if (!t.at || failed(mf_create_topology(m_mgr, m, t.at))) return E_OUTOFMEMORY_HR;
        clone = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
        auto c = m_rt.table.find_as<MfTopologyObject>(clone);
        if (!c || failed(c->host_clone_from(m, *vt))) {
            (void)m_rt.release(m, clone);
            return E_OUTOFMEMORY_HR;
        }
        for (const auto& node : c->nodes()) {
            if (node->type() != static_cast<u32>(MfNodeType::Output)) continue;
            const GuestAddr act = qi(m_rt, m, node->object(), IID_IMFActivate);
            if (!act) continue;
            Tmp a(m_rt, 24);
            u32 hr = E_OUTOFMEMORY_HR;
            GuestAddr ms = 0, ss = 0;
            if (a.at && MfAttributeStore::write_guid(m, a.at, IID_IMFMediaSink)) {
                (void)m.write_ptr(a.at + 16, 0);
                hr = vcall(m_rt, m, act, kActivateObject, {a.at, a.at + 16});
                ms = failed(hr) ? 0 : static_cast<GuestAddr>(m.read_ptr(a.at + 16).value_or(0));
            }
            if (ms) {
                // The output node's MF_TOPONODE_TRANSFORM_OBJECTID is the
                // activate's class id (recorded == Renderer activate ids:
                // "ids full output node 1 TRANSFORM_OBJECTID -> 00000000
                // {d23e6476-...} SAR activate class", the IPersist::GetClassID
                // of MFCreateAudioRendererActivate's object; the EVR's likewise;
                // a grabber activate answers no IPersist and its node gets none).
                if (const GuestAddr per = qi(m_rt, m, act, kIidIPersist)) {
                    Tmp g(m_rt, 16);
                    MfGuid clsid{};
                    if (g.at && !failed(vcall(m_rt, m, per, kPersistGetClassID, {g.at})) &&
                        MfAttributeStore::read_guid(m, g.at, clsid))
                        node->attrs.set_guid(m, MF_TOPONODE_TRANSFORM_OBJECTID, clsid);
                    (void)m_rt.release(m, per);
                }
            }
            (void)m_rt.release(m, act);
            if (!ms) {
                (void)m_rt.release(m, clone);
                // Recorded "config sar event MESessionTopologySet -> c00d36fa"
                // for a SAR activate without an endpoint (its own failure is
                // MF_E_NO_AUDIO_PLAYBACK_DEVICE): MF_E_CANNOT_CREATE_SINK.
                return kMF_E_CANNOT_CREATE_SINK;
            }
            e.activated.push_back(ms);  // the reference ActivateObject gave
            const u32 sid = node->attrs.get_u32(MF_TOPONODE_STREAMID).value_or(0);
            (void)m.write_ptr(a.at + 16, 0);
            hr = vcall(m_rt, m, ms, kSinkById, {sid, a.at + 16});
            ss = failed(hr) ? 0 : static_cast<GuestAddr>(m.read_ptr(a.at + 16).value_or(0));
            if (!ss) {
                (void)m_rt.release(m, clone);
                return failed(hr) ? hr : E_POINTER_HR;
            }
            node->host_set_object(m, ss);
            (void)m_rt.release(m, ss);
        }
        bound = clone;
        return S_OK_HR;
    }
    m_rt.add_ref(m, e.partial);
    bound = e.partial;
    return S_OK_HR;
}

u32 MfMediaSessionObject::resolve(Marshaler& m, Entry& e) {
    GuestAddr partial = 0;
    if (const u32 bh = bind(m, e, partial); failed(bh)) return bh;
    GuestAddr full = 0;
    // Recorded "loader fails event MESessionTopologySet -> 80004005": the
    // loader's failure is the event's status.
    u32 hr = load(m, partial, full);
    (void)m_rt.release(m, partial);
    if (failed(hr)) return hr;
    e.full = full;
    apply_low_latency(m, full);
    // Recorded "[SetTopology], NotifyTopology(t1 nodes=6) -> 00000000,
    // [ready]": the full topology, once resolved (not for a topology that
    // failed: "qm sar calls" has none).
    if (m_qm) (void)vcall(m_rt, m, m_qm, kQmTopology, {full});
    std::shared_ptr<MfSessionPresentation> pres;
    auto weak_pres = std::make_shared<std::weak_ptr<MfSessionPresentation>>();
    hr = MfSessionPresentation::build(m_mgr, m, full, hooks(weak_pres), pres);
    if (failed(hr)) return hr;
    *weak_pres = pres;
    for (GuestAddr ms : e.activated) pres->add_activated_sink(m, ms);
    if (e.project_stop) {
        // Learn MF_TOPOLOGY_PROJECTSTOP: the presentation stops there. With
        // MF_TOPOLOGY_PROJECTSTART 0 (the only start accepted) project time
        // is presentation time, so each source stream stops at the earlier
        // of its own MF_TOPONODE_MEDIASTOP and the project stop.
        MfTopologyView v;
        if (!failed(mf_read_topology(m_rt, m, full, v))) {
            for (const auto& n : v.nodes) {
                if (n.type != static_cast<u32>(MfNodeType::SourceStream)) continue;
                u64 stop = *e.project_stop;
                for (const auto& it : n.attributes)
                    if (it.key == MF_TOPONODE_MEDIASTOP && it.vt == kVtUi8) stop = std::min(stop, it.u64v);
                (void)pres->update_node_attribute(n.id, u64_attr(MF_TOPONODE_MEDIASTOP, stop));
            }
            v.release(m_rt, m);
        }
    }
    e.pres = pres;
    e.resolved = true;
    return S_OK_HR;
}

void MfMediaSessionObject::op_set_topology(Marshaler& m, std::shared_ptr<Entry> e) {
    if (e->partial == 0) {
        // Recorded "no topology SetTopology(0, NULL) -> 0": MESessionTopologySet S_OK, VT_EMPTY.
        if (e->flags & kMFSESSION_SETTOPOLOGY_CLEAR_CURRENT)
            unimplemented("SetTopology(CLEAR_CURRENT, NULL): clearing the current topology");
        event(m, kMESessionTopologySet, S_OK_HR);
        op_done(m);
        return;
    }
    if ((e->flags & kMFSESSION_SETTOPOLOGY_CLEAR_CURRENT) && m_current) {
        // Recorded "clear current event MESessionTopologySet -> 00000001 VT_EMPTY".
        event(m, kMESessionTopologySet, S_FALSE_HR);
        drop_entry(m, *e, false);
        op_done(m);
        return;
    }
    if (m_cancel_seq && !m_waiting_next && m_current && m_current->pres && !(e->flags & kMFSESSION_SETTOPOLOGY_IMMEDIATE)) {
        // A cancelling Start is under way and a presentation still plays:
        // this topology is taken once that one ended (the operation stays
        // in progress until then).
        m_deferred = e;
        return;
    }
    if (e->flags & kMFSESSION_SETTOPOLOGY_NORESOLUTION) {
        // Everything waits for Start (recorded "noresolution full").
        if (!m_current) m_current = e;
        else m_queued.push_back(e);
        op_done(m);
        return;
    }
    const u32 hr = resolve(m, *e);
    // Recorded "loader fails event MESessionTopologySet -> 80004005 t1",
    // "sar event MESessionTopologySet -> c00d36fa t1": a failed resolution
    // still names the caller's topology.
    event(m, kMESessionTopologySet, hr, failed(hr) ? unknown_value(e->partial) : unknown_value(e->full));
    if (failed(hr)) {
        drop_entry(m, *e, true);
        op_done(m);
        return;
    }
    if ((e->flags & kMFSESSION_SETTOPOLOGY_IMMEDIATE) && m_current && m_current->pres &&
        (m_state == State::Started || m_state == State::Paused)) {
        // Learn MFSESSION_SETTOPOLOGY_IMMEDIATE: the current presentation
        // ends now and the queue is cleared (recorded "immediate":
        // MEEndOfPresentationSegment, MF_TOPOSTATUS_ENDED t1, then the
        // switch rows of a queued topology).
        for (auto& q : m_queued) m_retired.push_back(q);
        m_queued.clear();
        (void)m_current->pres->stop(m);
        event(m, kMEEndOfPresentationSegment, S_OK_HR);
        topology_status(m, *m_current, kMF_TOPOSTATUS_ENDED);
        i64 at = 0;
        if (failed(m_clock->host_time(m, at))) at = 0;
        m_queued.push_front(e);
        advance(m, at);
        op_done(m);
        return;
    }
    if (!m_current) {
        make_current(m, e, false);
    } else if (m_ended && m_state == State::Stopped) {
        // Recorded "after ended set": TopologySet t2, NotifyPresentationTime
        // start=8666665, SINK_SWITCHED t2, READY t2 (Start plays it).
        if (m_current->pres) m_current->pres->set_clock(m, 0);
        m_retired.push_back(m_current);
        const i64 offset = m_current->pres ? m_current->pres->end_time() : 0;
        e->pres->set_time_offset(offset);
        make_current(m, e, true);
        // Recorded "after ended t2 video grabber order: OnSetPresentationClock(clock),OnClockStop,...".
        e->clocked = true;
        e->pres->set_clock(m, m_clock_cell);
    } else {
        m_queued.push_back(e);
        if (m_waiting_next) {
            // The skip's target (the session waited for it, started).
            m_waiting_next = false;
            m_next_start = m_skip_pos;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_ops.empty()) m_cancel_seq = false;  // nothing else is part of the cancellation
            }
            advance(m);
        }
    }
    op_done(m);
}

void MfMediaSessionObject::make_current(Marshaler& m, std::shared_ptr<Entry> e, bool switched, std::optional<i64> at) {
    m_current = e;
    // The current presentation takes the events of the sources and sinks it
    // shares with the ones before it (the sequencer source; a sink in two
    // topologies), and the sinks' open requests with them.
    if (e->pres) {
        for (auto& r : m_retired)
            if (r->pres && r != e) e->pres->take_demand_from(*r->pres);
        e->pres->connect_sources(m);
    }
    m_ended = false;
    m_started_once = false;
    const i64 off = e->pres ? e->pres->time_offset() : 0;
    // A queued topology starts at the output where the last one ended
    // (recorded "two ... at_output=8666665"); IMMEDIATE cuts in at the
    // clock's current time (recorded "immediate ... at_output=4666666").
    const i64 at_output = at.value_or(off);
    // MF_EVENT_START_PRESENTATION_TIME / _OFFSET / _AT_OUTPUT (recorded
    // "start=0 offset=0 at_output=0" for the first, "start=8666665
    // offset=8666665 at_output=8666665" after the switch).
    event(m, kMESessionNotifyPresentationTime, S_OK_HR, {},
          {u64_attr(MF_EVENT_START_PRESENTATION_TIME, static_cast<u64>(off)),
           u64_attr(MF_EVENT_PRESENTATION_TIME_OFFSET, static_cast<u64>(off)),
           u64_attr(MF_EVENT_START_PRESENTATION_TIME_AT_OUTPUT, static_cast<u64>(at_output))});
    if (switched) topology_status(m, *e, kMF_TOPOSTATUS_SINK_SWITCHED);
    compute_rate_caps(m);
    if (e->pres) e->pres->query_quality(m);
    update_caps(m);
    topology_status(m, *e, kMF_TOPOSTATUS_READY);
}

void MfMediaSessionObject::compute_rate_caps(Marshaler& m) {
    // The sources' and transforms' share; the sinks' is each evaluation's
    // (evaluate_sink_rates, at every capability update).
    m_base_rate_caps = 0;
    m_rate_caps = 0;
    if (!m_current || !m_current->pres || !m_current->pres->sinks_support_rates()) return;
    float v = 0.0f;
    if (!failed(m_current->pres->rate_limit(m, 0, false, true, v, false))) m_base_rate_caps |= kMFSESSIONCAP_RATE_FORWARD;
    if (!failed(m_current->pres->rate_limit(m, 1, true, true, v, false))) m_base_rate_caps |= kMFSESSIONCAP_RATE_REVERSE;
    m_rate_caps = m_base_rate_caps;
}

void MfMediaSessionObject::drop_entry(Marshaler& m, Entry& e, bool shutdown_sinks) {
    if (e.pres) {
        if (shutdown_sinks) e.pres->shutdown_activated_sinks(m);
        e.pres->release(m);
        e.pres.reset();
    } else if (shutdown_sinks) {
        for (GuestAddr ms : e.activated) (void)vcall(m_rt, m, ms, 11, {});
    }
    for (GuestAddr ms : e.activated) (void)m_rt.release(m, ms);
    e.activated.clear();
    if (e.full) (void)m_rt.release(m, e.full);
    if (e.partial) (void)m_rt.release(m, e.partial);
    e.full = e.partial = 0;
}

// ---------------------------------------------------------------------------
// Start / Pause / Stop
// ---------------------------------------------------------------------------

void MfMediaSessionObject::op_start(Marshaler& m, MfGuid format, Item position) {
    m_failed = false;  // a Start after the failure (no recording) starts afresh
    if (m_closed || !m_current) {
        // Recorded "no topology start event MESessionStarted -> c00d36b2".
        if (!m_closed) event(m, kMESessionStarted, kMF_E_INVALIDREQUEST);
        op_done(m);
        return;
    }
    Entry& e = *m_current;
    if (!e.resolved && (e.flags & kMFSESSION_SETTOPOLOGY_NORESOLUTION)) {
        // The caller's topology is the full one (recorded "noresolution").
        event(m, kMESessionTopologySet, S_OK_HR, unknown_value(e.partial));
        auto weak_pres = std::make_shared<std::weak_ptr<MfSessionPresentation>>();
        std::shared_ptr<MfSessionPresentation> pres;
        // The output nodes' activates are bound even here (recorded
        // "noresolution partial video grabber order: OnShutdown": the sink
        // was made, and shut down at Close).
        GuestAddr bound = 0;
        u32 hr = bind(m, e, bound);
        if (!failed(hr) && m_qm) (void)vcall(m_rt, m, m_qm, kQmTopology, {bound});
        if (!failed(hr)) hr = MfSessionPresentation::build(m_mgr, m, bound, hooks(weak_pres), pres);
        if (!failed(hr)) hr = pres->validate_types(m);
        if (bound) (void)m_rt.release(m, bound);
        if (failed(hr)) {
            // Recorded "MESessionTopologyStatus -> 80004005 MF_TOPOSTATUS_READY",
            // "MESessionStarted -> c00d36b2".
            if (pres) pres->release(m);
            topology_status(m, e, kMF_TOPOSTATUS_READY, E_FAIL_HR);
            event(m, kMESessionStarted, kMF_E_INVALIDREQUEST);
            op_done(m);
            return;
        }
        *weak_pres = pres;
        for (GuestAddr ms : e.activated) pres->add_activated_sink(m, ms);
        m_rt.add_ref(m, e.partial);
        e.full = e.partial;
        e.pres = pres;
        e.resolved = true;
        make_current(m, m_current, false);
    }
    if (!e.pres) {
        event(m, kMESessionStarted, kMF_E_INVALIDREQUEST);
        op_done(m);
        return;
    }
    if (format == MF_TIME_FORMAT_SEGMENT_OFFSET) {
        // Learn "Skipping to a Segment": the source (the sequencer) takes the
        // segment offset; a plain source refuses the format (recorded "start
        // SEGMENT_OFFSET ... MESessionStarted -> c00d36c5"). The clock starts
        // at the segment's start plus the offset (recorded "sequencer t2
        // audio grabber order: ...,OnClockStart(17799999)" = 12799999 +
        // 5000000).
        i64 seg_pos = 0;
        std::optional<u32> target;
        if (position.vt == kVtUnknown)
            if (auto off = m_rt.table.find_as<MfSegmentOffsetObject>(position.punk)) {
                seg_pos = off->offset();
                target = off->id();
            }
        const u32 shr = e.pres->start_format(m, format, position, seg_pos);
        if (failed(shr)) {
            event(m, kMESessionStarted, shr);
            op_done(m);
            return;
        }
        // Another segment than the one this presentation plays: the source
        // ends it (Learn "Using the Sequencer Source", Skipping to a
        // Segment) and the next presentations start where it started.
        const bool skip = start_cancels(e);
        (void)target;
        if (skip) {
            m_skipped = e.pres;
            m_skip_base = e.pres->time_offset();
            m_skip_hold = static_cast<u32>(1 + m_queued.size());
            m_skip_pos = seg_pos;
            m_cancel_seq = true;
        }
        const i64 offset = e.pres->time_offset();
        m_on_sources = [this, seg_pos, offset, skip](Marshaler& wm, u32 status) {
            if (failed(status)) {
                m_skip_hold = 0;
                m_skipped.reset();
                event(wm, kMESessionStarted, status);
                op_done(wm);
                return;
            }
            // MF_TOPOSTATUS_STARTED_SOURCE before the sinks get the clock
            // (recorded == SAR session: "STARTED_SOURCE", then the SAR's
            // SetPresentationClock event "MEExtendedType").
            if (!m_started_once) {
                m_started_once = true;
                topology_status(wm, *m_current, kMF_TOPOSTATUS_STARTED_SOURCE);
            }
            if (!m_current->clocked) {
                m_current->clocked = true;
                m_current->pres->set_clock(wm, m_clock_cell);
            }
            if (!m_time_source_set) {
                // As a plain first Start (Learn "Presentation Clock").
                m_time_source_set = true;
                if (const GuestAddr sink_ts = m_current->pres->sink_time_source(wm); sink_ts != 0) {
                    if (m_time_source) (void)m_rt.release(wm, m_time_source);
                    m_time_source = sink_ts;
                }
                (void)m_clock->host_set_time_source(wm, m_time_source);
            }
            (void)m_clock->host_start(wm, seg_pos + offset);
            m_state = State::Started;
            m_ever_started = true;
            m_ended = false;
            update_caps(wm);
            event(wm, kMESessionStarted, S_OK_HR);
            if (!skip) op_done(wm);  // a skip's operation ends with the cancelled presentations
        };
        return;
    }
    // Recorded "start VT_R8 / VT_I4 ... -> 80070057".
    if (!(format == MfGuid{})) {
        event(m, kMESessionStarted, kMF_E_UNSUPPORTED_TIME_FORMAT);
        op_done(m);
        return;
    }
    if (position.vt != kVtEmpty && position.vt != kVtI8) {
        event(m, kMESessionStarted, E_INVALIDARG_HR);
        op_done(m);
        return;
    }
    i64 pos = 0;
    if (position.vt == kVtI8) std::memcpy(&pos, position.raw.data(), 8);
    const State from = m_state;
    Item src_pos = position;
    if (from == State::Stopped && position.vt == kVtEmpty) {
        // From stopped the presentation starts at its beginning (recorded
        // "after ended third": the whole topology again).
        src_pos.vt = kVtI8;
        std::memset(src_pos.raw.data(), 0, src_pos.raw.size());
    }
    const u32 shr = e.pres->start(m, src_pos);
    if (failed(shr)) {
        event(m, kMESessionStarted, shr);
        op_done(m);
        return;
    }
    const i64 offset = e.pres->time_offset();
    m_scrub_ended = false;
    m_eop_forwarded = false;
    // Start(VT_EMPTY) from paused resumes; while started it starts the clock
    // at its current position too (recorded == EVR scrub session
    // "Start(current) at rate 0": "OnClockStart(current)").
    const bool resume = (from == State::Paused || from == State::Started) && position.vt == kVtEmpty;
    const bool seek = position.vt == kVtI8;
    const bool cancelled = start_cancels(e);
    if (cancelled) {
        // The source plays nothing of what this Start began (an update of
        // the segment pending): as a skip to it at its start.
        m_skipped = e.pres;
        m_skip_base = offset;
        m_skip_hold = static_cast<u32>(1 + m_queued.size());
        m_skip_pos = 0;
        m_cancel_seq = true;
    }
    m_on_sources = [this, resume, pos, offset, seek, cancelled, from](Marshaler& wm, u32 status) {
        if (failed(status)) {
            if (cancelled) {
                m_skip_hold = 0;
                m_skipped.reset();
                m_cancel_seq = false;
            }
            event(wm, kMESessionStarted, status);
            op_done(wm);
            return;
        }
        // The sinks get the clock once the sources started (recorded "start
        // beyond end video grabber order: OnShutdown": no clock for a start
        // the source refused).
        if (!m_started_once) {
            m_started_once = true;
            topology_status(wm, *m_current, kMF_TOPOSTATUS_STARTED_SOURCE);
        }
        if (!m_current->clocked) {
            m_current->clocked = true;
            m_current->pres->set_clock(wm, m_clock_cell);
        }
        if (!m_time_source_set) {
            m_time_source_set = true;
            // Learn "Presentation Clock": a media sink with an accurate clock
            // (the audio renderer) exposes IMFPresentationTimeSource and is
            // the time source, "so that video is synchronized to the audio
            // playback rate"; the system time source "can be used when no
            // media sinks provide a time source".
            if (const GuestAddr sink_ts = m_current->pres->sink_time_source(wm); sink_ts != 0) {
                if (m_time_source) (void)m_rt.release(wm, m_time_source);
                m_time_source = sink_ts;
            }
            (void)m_clock->host_set_time_source(wm, m_time_source);
        }
        // A sequencer source's start from the beginning starts the clock at
        // its current position (recorded "sequencer t1 audio grabber order:
        // OnSetPresentationClock(clock),OnClockStart(CURRENT)" and "aggregate
        // audio grabber order: ...OnClockStart(CURRENT)" against "two t1
        // video grabber order: ...OnClockStart(0)" for a plain source).
        const bool current = resume || (m_current->pres->sequenced() && !seek);
        auto run = [this, current, pos, offset, cancelled](Marshaler& rm) {
            (void)m_clock->host_start(rm, current ? static_cast<i64>(kPRESENTATION_CURRENT_POSITION) : pos + offset);
            m_state = State::Started;
            m_ever_started = true;
            m_ended = false;
            update_caps(rm);
            event(rm, kMESessionStarted, S_OK_HR);
            if (!cancelled) op_done(rm);  // a cancelling Start's operation ends with what it cancelled
        };
        // A start at a position prerolls the sinks that can (Learn
        // IMFMediaSinkPreroll) before the clock starts: from stopped, and a
        // seek from paused or while running; a resume from paused does not
        // (recorded == Session custom sink streaming "ps preroll controls":
        // NotifyPreroll(0) at the first Start and after Stop,
        // NotifyPreroll(2000000) / (4000000) for Start(VT_I8) while running
        // and from paused, OnClockRestart alone for Start(VT_EMPTY) from
        // paused).
        // Scrubbing (rate 0) prerolls nothing: the frame is the Start's
        // (recorded == EVR scrub session "scrub 0.2 s call:
        // ProcessMessage(MFVP_MESSAGE_BEGINSTREAMING), OnClockStart(offset),
        // ProcessMessage(MFVP_MESSAGE_STEP,1)" before the mixer's first
        // input).
        if ((from == State::Stopped || seek) && m_rate != 0.0f) m_current->pres->preroll(wm, pos + offset, std::move(run));
        else run(wm);
    };
}

void MfMediaSessionObject::op_pause(Marshaler& m) {
    if (!m_current || !m_current->pres) {
        event(m, kMESessionPaused, kMF_E_INVALIDREQUEST);  // recorded "no topology pause"
    } else if (m_state == State::Stopped) {
        m_current->pres->query_transform_rate_support(m);
        event(m, kMESessionPaused, kMF_E_SESSION_PAUSEWHILESTOPPED);  // M0 "Pause while stopped"
    } else if (m_state == State::Paused) {
        event(m, kMESessionPaused, kMF_E_INVALIDREQUEST);  // recorded "twice ... Paused -> c00d36b2"
    } else {
        (void)m_clock->host_pause(m);
        (void)m_current->pres->pause(m);
        m_state = State::Paused;
        update_caps(m);
        event(m, kMESessionPaused, S_OK_HR);
    }
    op_done(m);
}

void MfMediaSessionObject::op_stop(Marshaler& m) {
    m_waiting_next = false;
    m_cancel_seq = false;
    m_next_start.reset();
    if (m_failed && m_current && m_current->pres) {
        // Recorded mf_m7_probe "player grabbers v.mp4 RGB32" (and the av /
        // sized / sar variants): after the presentation's MEError, Stop is
        // MESessionStopped MF_E_ATTRIBUTENOTFOUND with no capability change;
        // the session stays started (a later Close stops it).
        event(m, kMESessionStopped, kMF_E_ATTRIBUTENOTFOUND);
        op_done(m);
        return;
    }
    if (!m_current || !m_current->pres) {
        event(m, kMESessionStopped, kMF_E_INVALIDREQUEST);  // recorded "no topology stop"
    } else {
        if (m_state == State::Started || m_state == State::Paused) {
            (void)m_clock->host_stop(m);
            (void)m_current->pres->stop(m);
            m_state = State::Stopped;
            update_caps(m);
        } else {
            // Recorded "swq session stopped call: ... IID_IMFRateSupport" (a
            // Stop after the end, the session already stopped).
            m_current->pres->query_transform_rate_support(m);
        }
        event(m, kMESessionStopped, S_OK_HR);  // recorded "Stop again -> MESessionStopped 00000000"
    }
    op_done(m);
}

void MfMediaSessionObject::op_rate(Marshaler& m, bool thin, float rate) {
    if (!m_current || !m_current->pres) {
        event(m, kMESessionRateChanged, kMF_E_INVALIDREQUEST, r4_value(rate));
        op_done(m);
        return;
    }
    const bool running = m_state == State::Started || m_state == State::Paused;
    const bool flip = (rate < 0.0f) != (m_rate < 0.0f) || rate == 0.0f || m_rate == 0.0f;
    // Learn "Scrubbing" (pause, SetRate(0), Start): from pause a forward
    // rate goes to 0 like any change (recorded == EVRF frame step "paused
    // SetRate(0.0) -> 00000000", MESessionRateChanged VT_R4 0.000, and the
    // Start(current) after it scrubs).
    const bool scrub_from_pause = m_state == State::Paused && rate == 0.0f && m_rate > 0.0f;
    if (running && flip && !scrub_from_pause) {
        // Recorded "av.mp4 SetRate(FALSE, -1) / (TRUE, -1) / (FALSE, 0)
        // running" and "(TRUE, -1) paused": S_OK and no event; leaving rate
        // 0 while scrubbing likewise (recorded == EVR scrub session
        // "scrubbing SetRate(1.0) -> 00000000", no MESessionRateChanged, the
        // next Start still scrubs).
        op_done(m);
        return;
    }
    // Recorded == EVR rate phases: SetRate(2) from 1 asks the sink
    // "IsRateSupported(thin=0,2,NULL)" and the clock "OnClockSetRate(2)";
    // SetRate(2) again, SetRate(1) and SetRate(0) ask the sink nothing, and
    // an unchanged rate reaches no clock notification; SetRate(1) still asks
    // the transforms (recorded "swq session rate 1 call: GS
    // GetService(MF_RATE_CONTROL_SERVICE,IID_IMFRateSupport) c00d36ba").
    const bool same = rate == m_rate && thin == m_thin;
    u32 hr = S_OK_HR;
    if (!same && rate != 0.0f) hr = m_current->pres->is_rate_supported(m, thin, rate, false);
    if (!failed(hr)) hr = m_current->pres->set_rate(m, thin, rate);
    if (!failed(hr) && !m_current->clocked) {
        // A rate change before the first Start gives the sinks the clock
        // first, so they see the rate (recorded == EVR scrub session
        // "stopped SetRate(0.0)", then "rate 0 call: ReleaseServicePointers,
        // ... InitServicePointers, LookupService(...IID_IMFClock) 00000000,
        // OnClockSetRate(0)", and no clock hand-over at the Start after it).
        m_current->clocked = true;
        m_current->pres->set_clock(m, m_clock_cell);
    }
    if (!failed(hr)) {
        // The clock takes the rate unthinned (it refuses thinning; recorded
        // sinks "OnClockSetRate(4)" after SetRate(TRUE, 4)).
        {
            std::lock_guard<std::mutex> lock(m_forward_mutex);
            m_defer_forward = true;
        }
        if (!same) hr = m_clock->host_set_rate(m, false, rate);
    }
    // One rate evaluation per SetRate (recorded "stopped SetRate(2) again":
    // the pair alone).
    if (!failed(hr)) evaluate_sink_rates(m);
    if (!failed(hr)) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_thin = thin;
        m_rate = rate;
    }
    event(m, kMESessionRateChanged, hr, r4_value(rate));
    std::vector<GuestAddr> later;
    {
        std::lock_guard<std::mutex> lock(m_forward_mutex);
        m_defer_forward = false;
        later.swap(m_deferred_forward);
    }
    for (GuestAddr ev : later) {
        if (m_queue && !m_closed) (void)m_queue->queue_event(m, ev);
        (void)m_rt.release(m, ev);
    }
    op_done(m);
}

u32 MfMediaSessionObject::rate_limit(Marshaler& m, u32 direction, bool thin, bool fastest, float& out) {
    std::lock_guard<std::recursive_mutex> exec(m_exec);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_SHUTDOWN;
    }
    // Recorded "no topology rate forward thin=0: slowest -> 80004003".
    if (!m_current || !m_current->pres) return E_POINTER_HR;
    return m_current->pres->rate_limit(m, direction, thin, fastest, out);
}

u32 MfMediaSessionObject::is_rate_supported(Marshaler& m, bool thin, float rate, float* nearest) {
    std::lock_guard<std::recursive_mutex> exec(m_exec);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_SHUTDOWN;
    }
    // Recorded: rate 0 (scrubbing) and 1 are supported with no topology,
    // everything else MF_E_INVALIDREQUEST; the nearest rate written is 1.0
    // for rate 0 and with no topology, else the rate itself.
    if (nearest) *nearest = 1.0f;
    if (!m_current || !m_current->pres) return (rate == 0.0f || rate == 1.0f) ? S_OK_HR : kMF_E_INVALIDREQUEST;
    if (rate == 0.0f) return S_OK_HR;
    if (nearest) *nearest = rate;
    return m_current->pres->is_rate_supported(m, thin, rate);
}

// ---------------------------------------------------------------------------
// Notes from the presentation
// ---------------------------------------------------------------------------

void MfMediaSessionObject::on_note(Marshaler& m, const std::weak_ptr<MfSessionPresentation>& from,
                                   MfSessionPresentation::Note note, u32 status, GuestAddr node) {
    auto pres = from.lock();
    if (!pres) return;
    using N = MfSessionPresentation::Note;
    const bool current = m_current && m_current->pres == pres;
    switch (note) {
        case N::SourcesStarted: {
            if (!current) return;
            auto f = std::move(m_on_sources);
            m_on_sources = nullptr;
            if (f) f(m, status);
            return;
        }
        case N::SinksAtEnd:
            // The session forwards the source's MEEndOfPresentation once
            // everything upstream reached the sinks (their end-of-segment
            // markers placed), before the sinks have played out (recorded ==
            // EVR end timing "end paused": MESessionStarted,
            // MEEndOfPresentation, then the Pause's events, and once more
            // after Start(current): the source re-reports its end on every
            // start). Not while a sink still holds back output of a drained
            // decoder (recorded == EVR software decoder session: the
            // decoder's COMMAND_DRAIN inside the playing phase, no
            // MEEndOfPresentation before or after the Pause). MF_TOPOSTATUS_ENDED
            // and MESessionEnded wait for the markers to come back. A
            // segment's end (sequencer) keeps its place with the ENDED.
            if (current && !pres->ended_by_segment() && !m_eop_forwarded) {
                event(m, kMEEndOfPresentation, S_OK_HR);
                m_eop_forwarded = true;
            }
            return;
        case N::SourcesEnded:
            // The next topology's sinks get the clock while this one
            // finishes rendering (recorded "two t2 video grabber order:
            // OnSetPresentationClock(clock),OnClockStart(8345904),...").
            // A queued presentation reusing a sink of an earlier one gets the
            // clock at the switch instead (the sink still serves this one).
            if (current && !m_queued.empty() && m_queued.front()->pres && !m_queued.front()->clocked &&
                !reuses_sinks(*m_queued.front())) {
                m_queued.front()->clocked = true;
                m_queued.front()->pres->set_clock(m, m_clock_cell);
            }
            return;
        case N::Ended: {
            if (!current) return;
            if (m_rate == 0.0f && m_queued.empty() && m_skip_hold == 0 && !m_deferred) {
                // Scrubbing: the presentation reached its end at rate 0; the
                // session forwards MEEndOfPresentation and keeps running
                // (recorded == EVR scrub session "scrub probe presenter":
                // "MESessionStarted, MEEndOfPresentation" per Start at rate
                // 0, never MESessionEnded nor OnClockStop; the topology's
                // MF_TOPOSTATUS_ENDED comes with Close).
                if (!m_eop_forwarded) event(m, kMEEndOfPresentation, S_OK_HR);
                m_eop_forwarded = false;
                m_scrub_ended = true;
                return;
            }
            // Learn "Sequencer Source Events": the session forwards the
            // source's MEEndOfPresentationSegment for a segment followed by
            // another one (recorded "sequencer event MEEndOfPresentationSegment",
            // MF_TOPOSTATUS_ENDED t1, then the switch).
            if (pres->ended_by_segment()) event(m, kMEEndOfPresentationSegment, S_OK_HR);
            else if (!m_eop_forwarded) event(m, kMEEndOfPresentation, S_OK_HR);
            m_eop_forwarded = false;
            topology_status(m, *m_current, kMF_TOPOSTATUS_ENDED);
            if (m_skip_hold > 0) {
                // A skip: the skipped presentation and the prerolled ones
                // end; the target's topology follows (recorded "skip far
                // skip1": ENDED t1, the t2 preroll's SINK_SWITCHED ... ENDED,
                // then "MESessionTopologySet t3").
                --m_skip_hold;
                if (!m_queued.empty()) {
                    advance(m);
                    if (m_skip_hold == 0) op_done(m);
                    return;
                }
                m_skip_hold = 0;
                m_waiting_next = true;
                op_done(m);
                return;
            }
            if (m_deferred) {
                // The topology set while this presentation still played.
                auto d = std::move(m_deferred);
                m_deferred.reset();
                m_waiting_next = true;
                op_set_topology(m, d);
                return;
            }
            if (!m_queued.empty()) {
                advance(m);
                return;
            }
            // Recorded == EVR rate phases "after end": one rate evaluation
            // at the end of the presentation, then the stop's two.
            evaluate_sink_rates(m);
            (void)m_clock->host_stop(m);
            m_state = State::Stopped;
            m_ended = true;
            update_caps(m);
            event(m, kMESessionEnded, S_OK_HR);
            return;
        }
        case N::Error:
            event(m, kMEError, status);
            return;
        case N::Failed:
            event(m, kMEError, status);
            if (m_state == State::Started || m_state == State::Paused) m_failed = true;
            return;
        case N::ScrubSampleComplete:
            event(m, kMESessionScrubSampleComplete, status);
            return;
        case N::FormatChanged: {
            u64 id = 0;
            if (auto n = m_rt.table.find_as<MfTopologyNodeObject>(node)) id = n->id();
            event(m, kMESessionStreamSinkFormatChanged, S_OK_HR, {}, {u64_attr(MF_EVENT_OUTPUT_NODE, id)});
            return;
        }
        default: return;
    }
}

std::vector<std::shared_ptr<MfMediaSessionObject::Entry>> MfMediaSessionObject::presentations() const {
    // Current, queued, then retired (their drivers live until the session
    // tears down): the drivers a new presentation may share.
    std::vector<std::shared_ptr<Entry>> out;
    if (m_current && m_current->pres) out.push_back(m_current);
    for (auto& e : m_queued)
        if (e->pres) out.push_back(e);
    for (auto& e : m_retired)
        if (e->pres) out.push_back(e);
    return out;
}

bool MfMediaSessionObject::reuses_sinks(const Entry& e) const {
    if (!e.pres) return false;
    if (m_current && m_current.get() != &e && m_current->pres && e.pres->shares_sink_with(*m_current->pres)) return true;
    for (const auto& r : m_retired)
        if (r.get() != &e && r->pres && e.pres->shares_sink_with(*r->pres)) return true;
    return false;
}

u32 MfMediaSessionObject::segment_of(Marshaler& m, const Entry& e) const {
    // The sequencer stamps MF_TOPONODE_SEQUENCE_ELEMENTID on the source nodes
    // of a segment's topology (Learn "Using the Sequencer Source").
    (void)m;
    auto t = m_rt.table.find_as<MfTopologyObject>(e.full ? e.full : e.partial);
    if (!t) return 0;
    for (const auto& n : t->nodes())
        if (n->type() == static_cast<u32>(MfNodeType::SourceStream))
            if (auto id = n->attrs.get_u32(MF_TOPONODE_SEQUENCE_ELEMENTID)) return *id;
    return 0;
}

bool MfMediaSessionObject::start_cancels(const Entry& e) const {
    if (!e.pres) return false;
    for (GuestAddr c : e.pres->source_cells())
        if (auto agg = m_rt.table.find_as<MfAggregateSourceObject>(c))
            if (agg->take_start_cancelled()) return true;
    return false;
}

void MfMediaSessionObject::advance(Marshaler& m, std::optional<i64> at) {
    // The next queued topology continues the presentation time line
    // (recorded "two": NotifyPresentationTime start=8666665, SINK_SWITCHED,
    // READY, STARTED_SOURCE, then the clock restarted at 8666665).
    auto next = m_queued.front();
    m_queued.pop_front();
    // The presentation time line continues at the end of what played; one
    // that rendered nothing (a cancelled preroll) hands on its own start.
    i64 offset = 0;
    if (m_current && m_current->pres) {
        offset = std::max(m_current->pres->end_time(), m_current->pres->time_offset());
        if (m_skipped && m_skipped == m_current->pres) offset = m_skip_base;
    }
    m_skipped.reset();
    if (m_current) {
        if (m_current->pres) m_current->pres->set_clock(m, 0);
        m_retired.push_back(m_current);
    }
    if (!next->pres) {
        event(m, kMEError, kMF_E_INVALIDREQUEST);
        return;
    }
    next->pres->set_time_offset(offset);
    const State keep = m_state;
    // The sequencer's next segment plays the same source: the presentation
    // clock runs on (recorded "sequencer t2 audio grabber order:
    // OnSetPresentationClock(clock),OnClockStart(<now>),OnProcessSample": no
    // restart at the offset, unlike "two t2 ... OnClockStart(8666665)").
    const bool continuous = m_current && m_current->pres && next->pres->shares_source_with(*m_current->pres);
    const bool reused_sinks = reuses_sinks(*next);
    make_current(m, next, true, at);
    if (!next->clocked || reused_sinks) {
        // A sink the retired presentation shared lost the clock with it
        // (recorded "OnSetPresentationClock(NULL),OnSetPresentationClock(clock)").
        next->clocked = true;
        next->pres->set_clock(m, m_clock_cell);
    }
    Item zero;
    zero.vt = kVtI8;
    if (m_next_start) {
        const i64 at0 = *m_next_start;
        std::memcpy(zero.raw.data(), &at0, 8);
        m_next_start.reset();
    }
    if (failed(next->pres->start(m, zero))) return;
    m_on_sources = [this, offset, keep, continuous](Marshaler& wm, u32 status) {
        if (failed(status)) {
            event(wm, kMEError, status);
            return;
        }
        m_started_once = true;
        topology_status(wm, *m_current, kMF_TOPOSTATUS_STARTED_SOURCE);
        if (keep == State::Started && !continuous) (void)m_clock->host_start(wm, offset);
    };
}

// ---------------------------------------------------------------------------
// Close / Shutdown
// ---------------------------------------------------------------------------

void MfMediaSessionObject::op_close(Marshaler& m) {
    if (m_scrub_ended && m_current) topology_status(m, *m_current, kMF_TOPOSTATUS_ENDED);
    m_scrub_ended = false;
    if (m_failed && m_current && m_current->pres) {
        // Recorded (same rows): Close after the failure stops the session,
        // MESessionStopped S_OK with no capability change. Windows then never
        // raises MESessionClosed ("events to MESessionClosed -> 80070102");
        // decision 2 keeps Vitreo's close (a guest waiting for
        // MESessionClosed must not hang).
        m_failed = false;
        (void)m_clock->host_stop(m);
        (void)m_current->pres->stop(m);
        m_state = State::Stopped;
        event(m, kMESessionStopped, S_OK_HR);
        m_clock->host_after_notifications(m, [this](Marshaler& wm) { close_rest(wm); });
        return;
    }
    if (m_current && m_current->pres && (m_state == State::Started || m_state == State::Paused)) {
        (void)m_clock->host_stop(m);
        (void)m_current->pres->stop(m);
        // The stop's capabilities first (recorded == EVR scrub session
        // "Close" while started: "delta=PAUSE", then "delta=START|SEEK").
        m_state = State::Stopped;
        update_caps(m);
        // The sinks see the clock's Stop before their Shutdown (recorded
        // == EVR scrub session "closed call: OnClockStop, FLUSH,
        // ENDSTREAMING", then the Shutdown's FLUSH).
        m_clock->host_after_notifications(m, [this](Marshaler& wm) { close_rest(wm); });
        return;
    }
    close_rest(m);
}

void MfMediaSessionObject::close_rest(Marshaler& m) {
    m_state = State::Stopped;
    m_closed = true;
    update_caps(m);
    shutdown_sinks(m);
    event(m, kMESessionClosed, S_OK_HR);
    op_done(m);
}

void MfMediaSessionObject::shutdown_sinks(Marshaler& m) {
    std::vector<std::shared_ptr<Entry>> all;
    if (m_current) all.push_back(m_current);
    for (auto& e : m_queued) all.push_back(e);
    for (auto& e : m_retired) all.push_back(e);
    for (auto& e : all) {
        if (e->pres) {
            e->pres->shutdown_sinks(m);
        } else if (!e->sinks_shut) {
            // Sinks activated for a topology that never became a presentation.
            for (GuestAddr ms : e->activated) (void)vcall(m_rt, m, ms, 11, {});  // IMFMediaSink::Shutdown
        }
        e->sinks_shut = true;
    }
}

void MfMediaSessionObject::teardown(Marshaler& m) {
    std::vector<std::shared_ptr<Entry>> all;
    if (m_current) all.push_back(m_current);
    for (auto& e : m_queued) all.push_back(e);
    for (auto& e : m_retired) all.push_back(e);
    m_current.reset();
    m_queued.clear();
    m_retired.clear();
    for (auto& e : all) drop_entry(m, *e, false);
}

u32 MfMediaSessionObject::shutdown(Marshaler& m) {
    std::lock_guard<std::recursive_mutex> exec(m_exec);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_SHUTDOWN;  // M0 "Shutdown twice -> c00d3e85"
        m_shutdown = true;
        m_ops.clear();
        m_busy = false;
    }
    m_on_sources = nullptr;
    if (!m_closed) {
        // Recorded "shutdown pending ... grabber order: OnShutdown".
        if (m_clock && (m_state == State::Started || m_state == State::Paused)) (void)m_clock->host_stop(m);
        // The sinks see the clock's Stop before their Shutdown, and nothing
        // queued calls them after it (as in op_close's "OnClockStop, ...,
        // then the Shutdown's FLUSH"): Shutdown returns with every sink shut.
        if (m_clock) m_clock->host_wait_notifications();
        shutdown_sinks(m);
    }
    teardown(m);
    // Recorded "[Shutdown], Shutdown -> 00000000, qm final Release" and
    // "[Shutdown], loader final Release".
    if (m_qm) {
        (void)vcall(m_rt, m, m_qm, kQmShutdown, {});
        (void)m_rt.release(m, m_qm);
        m_qm = 0;
    }
    if (m_loader) (void)m_rt.release(m, m_loader);
    if (m_last_full) (void)m_rt.release(m, m_last_full);
    m_loader = m_last_full = 0;
    if (m_clock) m_clock->host_shutdown(m);
    if (m_queue) (void)m_queue->shutdown(m);
    if (m_clock_cell) (void)m_rt.release(m, m_clock_cell);
    if (m_time_source) (void)m_rt.release(m, m_time_source);
    if (m_queue_cell) (void)m_rt.release(m, m_queue_cell);
    m_clock_cell = m_time_source = m_queue_cell = 0;
    m_clock.reset();
    if (m_work_queue) (void)m_mgr.queues().unlock(m_work_queue);
    m_work_queue = 0;
    return S_OK_HR;
}

// ---------------------------------------------------------------------------
// IMFGetService
// ---------------------------------------------------------------------------

u32 MfMediaSessionObject::get_service(Marshaler& m, const MfGuid& svc, const MfGuid& iid, GuestAddr out) {
    std::lock_guard<std::recursive_mutex> exec(m_exec);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        // Recorded "svc shutdown <every service> -> c00d3e85 unchanged".
        if (m_shutdown) return kMF_E_SHUTDOWN;
    }
    (void)m.write_ptr(out, 0);
    if (svc == MF_RATE_CONTROL_SERVICE) {
        // Recorded "MFGetService before a topology: MF_RATE_CONTROL_SERVICE
        // -> IUnknown / IMFRateSupport / IMFRateControl" ("same": the session);
        // "IMFAttributes -> 80004002".
        if (!(iid == kIID_IUnknown) && !(iid == IID_IMFRateSupport) && !(iid == IID_IMFRateControl)) return E_NOINTERFACE_HR;
        auto self = shared_from_this();
        const MfIface f = iid == IID_IMFRateControl ? MfIface::RateControl
                          : iid == IID_IMFRateSupport ? MfIface::RateSupport
                                                      : MfIface::MediaSession;
        const GuestAddr cell = m_rt.table.cell_for(m, self, f);
        if (cell == 0) return E_OUTOFMEMORY_HR;
        m_rt.add_ref(m, cell);
        return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
    }
    // The session's own services, one object each ("... -> 00000000 other"),
    // in every state before Shutdown (recorded none / ready / running / closed).
    std::shared_ptr<MfObject>* slot = nullptr;
    MfIface face = MfIface::TopologyNodeAttributeEditor;
    if (svc == MF_TOPONODE_ATTRIBUTE_EDITOR_SERVICE) {
        if (!(iid == kIID_IUnknown) && !(iid == IID_IMFTopologyNodeAttributeEditor)) return E_NOINTERFACE_HR;
        slot = &m_editor;
    } else if (svc == MF_WORKQUEUE_SERVICES) {
        if (!(iid == kIID_IUnknown) && !(iid == IID_IMFWorkQueueServices) && !(iid == IID_IMFWorkQueueServicesEx))
            return E_NOINTERFACE_HR;
        slot = &m_wq_services;
        face = MfIface::WorkQueueServicesEx;
    } else if (svc == MF_LOCAL_MFT_REGISTRATION_SERVICE) {
        // Recorded == Sink identity "session MFGetService(
        // MF_LOCAL_MFT_REGISTRATION_SERVICE): 80004002=[IUnknown,...]
        // 00000000=[IMFLocalMFTRegistration]" (no IUnknown, unlike the
        // editor and work-queue services).
        if (!(iid == IID_IMFLocalMFTRegistration)) return E_NOINTERFACE_HR;
        slot = &m_local_mft;
        face = MfIface::LocalMFTRegistration;
    }
    if (slot) {
        auto self = std::static_pointer_cast<MfMediaSessionObject>(shared_from_this());
        if (!*slot) {
            if (svc == MF_TOPONODE_ATTRIBUTE_EDITOR_SERVICE) *slot = std::make_shared<MfAttributeEditorObject>(m_mgr, self);
            else if (svc == MF_WORKQUEUE_SERVICES) *slot = std::make_shared<MfWorkQueueServicesObject>(m_mgr, self);
            else *slot = std::make_shared<MfLocalMftRegistrationObject>(m_mgr);
        }
        const bool fresh = m_rt.table.primary_cell(**slot) == 0;
        const GuestAddr cell = fresh ? m_rt.table.create(m, *slot, face) : m_rt.table.cell_for(m, *slot, face);
        if (cell == 0) return E_OUTOFMEMORY_HR;
        if (!fresh) m_rt.add_ref(m, cell);
        return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
    }
    // Anything else is the topology's components' (sinks, then sources:
    // "svc ready MF_SCRUBBING_SERVICE IMFSeekInfo -> 00000000 other"); a
    // service nobody answers is E_NOINTERFACE ("svc none / ready
    // MR_VIDEO_RENDER_SERVICE IMFVideoDisplayControl -> 80004002 null").
    if (m_current && m_current->pres) {
        const u32 hr = m_current->pres->get_service(m, svc, iid, out);
        if (!failed(hr)) return hr;
    }
    (void)m.write_ptr(out, 0);
    return E_NOINTERFACE_HR;
}

u32 MfMediaSessionObject::update_node_attributes(Marshaler& m, u64 topo_id, u32 count, GuestAddr updates) {
    std::lock_guard<std::recursive_mutex> exec(m_exec);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_SHUTDOWN;
    }
    // "UpdateNodeAttributes(unknown topology) -> 80070057".
    if (!m_current || m_current->id != topo_id) return E_INVALIDARG_HR;
    if (count == 0) return S_OK_HR;  // "UpdateNodeAttributes(0 updates) -> 00000000"
    if (updates == 0) return E_POINTER_HR;  // Windows faults (header deviation)
    // MFTOPONODE_ATTRIBUTE_UPDATE (mfidl.h): TOPOID NodeId; GUID guidAttributeKey;
    // MF_ATTRIBUTE_TYPE attrType; union { UINT32; UINT64; double } at 32 (40 bytes,
    // both ABIs: the union holds 8-byte members).
    for (u32 i = 0; i < count; ++i) {
        const GuestAddr at = updates + static_cast<GuestAddr>(i) * 40;
        const auto node = m.read_u64(at);
        MfAttributeStore::Item it;
        if (node.is_err() || !MfAttributeStore::read_guid(m, at + 8, it.key)) return E_POINTER_HR;
        it.vt = static_cast<u16>(m.read_u32(at + 24).value_or(0));
        const u64 raw = m.read_u64(at + 32).value_or(0);
        it.u32v = static_cast<u32>(raw);
        it.u64v = raw;
        std::memcpy(&it.dbl, &raw, sizeof raw);
        // An unknown node and any attribute type are accepted ("unknown node",
        // "string type", "double" -> 00000000); nothing is written into the
        // topologies' node attributes ("partial / full source 0 MEDIASTOP -> c00d36e6").
        if (m_current->pres) (void)m_current->pres->update_node_attribute(node.value(), it);
    }
    return S_OK_HR;
}

u32 MfMediaSessionObject::topology_state(u32 id, bool& has_topology, bool& names_queue) {
    std::lock_guard<std::recursive_mutex> exec(m_exec);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_SHUTDOWN;
    }
    has_topology = m_current != nullptr;
    names_queue = m_current && m_current->pres && m_current->pres->names_work_queue(id);
    return S_OK_HR;
}

}  // namespace vitreo::winapi::mf
