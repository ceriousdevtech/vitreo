// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mf/mf_clock.hpp"

#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mfplat/mf_async.hpp"
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_export_args.hpp"
#include "winapi/media/mfplat/mft_driver.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace vitreo::winapi::inline mf {

namespace {

using namespace mfsession;

constexpr u32 S_OK_HR = 0;
constexpr u32 E_NOTIMPL_HR = 0x80004001u;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr i64 kCurrent = static_cast<i64>(kPRESENTATION_CURRENT_POSITION);

[[nodiscard]] bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

[[nodiscard]] u32 float_bits(float f) {
    u32 b = 0;
    std::memcpy(&b, &f, 4);
    return b;
}

/// Arguments after `this` of a guest call: a 64-bit value takes two x86
/// slots (low, high), one x64 slot.
void push64(std::vector<u64>& a, bool is64, i64 v) {
    if (is64) {
        a.push_back(static_cast<u64>(v));
        return;
    }
    a.push_back(static_cast<u64>(v) & 0xFFFFFFFFull);
    a.push_back(static_cast<u64>(v) >> 32);
}

/// QueryInterface @p punk for @p iid (any object); 0 when refused.
GuestAddr query_iface(MfRuntime& rt, Marshaler& m, GuestAddr punk, const MfGuid& iid) {
    if (punk == 0) return 0;
    const GuestAddr stage = rt.task_alloc(24);
    if (stage == 0) return 0;
    (void)MfAttributeStore::write_guid(m, stage, iid);
    (void)m.write_u64(stage + 16, 0);
    const u32 hr = rt.query(m, punk, stage, stage + 16);
    const GuestAddr got = static_cast<GuestAddr>(m.read_ptr(stage + 16).value_or(0));
    rt.task_free(stage);
    return failed(hr) ? 0 : got;
}

} // namespace

bool MfClockProperties::write(Marshaler& m, GuestAddr at) const {
    // mfidl.h, default packing: u64 @0, GUID @8, DWORD @24, u64 @32,
    // DWORD @40, DWORD @44 (48 bytes on both ABIs).
    bool ok = m.write_u64(at, correlation_rate).is_ok();
    ok = ok && MfAttributeStore::write_guid(m, at + 8, clock_id);
    ok = ok && m.write_u32(at + 24, flags).is_ok();
    ok = ok && m.write_u32(at + 28, 0).is_ok();
    ok = ok && m.write_u64(at + 32, frequency).is_ok();
    ok = ok && m.write_u32(at + 40, tolerance).is_ok();
    ok = ok && m.write_u32(at + 44, jitter).is_ok();
    return ok;
}

// ---------------------------------------------------------------------------
// System time source
// ---------------------------------------------------------------------------

std::optional<MfIface> MfSystemTimeSourceObject::query(const MfGuid& iid) const {
    // Recorded (== System time source "time source QI ..."):
    // IMFPresentationTimeSource, IMFClock and IMFClockStateSink; the
    // underlying clock answers IMFClock only.
    if (iid == IID_IMFClock) return MfIface::PresentationTimeSource;
    if (m_underlying) return std::nullopt;
    if (iid == IID_IMFPresentationTimeSource) return MfIface::PresentationTimeSource;
    if (iid == IID_IMFClockStateSink) return MfIface::ClockStateSink;
    return std::nullopt;
}

i64 MfSystemTimeSourceObject::now() const {
    return m_rt.services.now_100ns ? static_cast<i64>(m_rt.services.now_100ns()) : 0;
}

i64 MfSystemTimeSourceObject::time_at_locked(i64 system) const {
    switch (m_state) {
        case MfClockState::Running:
            return m_offset + static_cast<i64>(std::llround(static_cast<double>(system - m_start_sys) * m_rate));
        case MfClockState::Paused:
            return m_paused;
        default:
            return 0;  // recorded "stopped correlated time -> 0"
    }
}

void MfSystemTimeSourceObject::correlated(i64& clock, i64& system) const {
    system = now();
    if (m_underlying) {
        // Recorded "underlying GetCorrelatedTime: clock==system".
        clock = system;
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    clock = time_at_locked(system);
}

MfClockState MfSystemTimeSourceObject::state() const {
    if (m_underlying) return MfClockState::Running;  // recorded "underlying GetState -> RUNNING"
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_state;
}

void MfSystemTimeSourceObject::on_final_release(Marshaler& m) {
    GuestAddr under = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        under = m_under;
        m_under = 0;
    }
    (void)m_rt.release(m, under);
}

u64 MfSystemTimeSourceObject::call(MfIface iface, u32 slot, Marshaler& m) {
    if (iface == MfIface::ClockStateSink) return on_state(slot, m);
    return call_clock(slot, m);
}

u64 MfSystemTimeSourceObject::call_clock(u32 slot, Marshaler& m) {
    switch (slot) {
        case 3: { // GetClockCharacteristics(DWORD*)
            // Recorded 10 (FREQUENCY_10MHZ | IS_SYSTEM_CLOCK); the underlying
            // clock 14 (| ALWAYS_RUNNING).
            const u32 chars = kMFCLOCK_CHARACTERISTICS_FLAG_FREQUENCY_10MHZ | kMFCLOCK_CHARACTERISTICS_FLAG_IS_SYSTEM_CLOCK |
                              (m_underlying ? kMFCLOCK_CHARACTERISTICS_FLAG_ALWAYS_RUNNING : 0u);
            return m.write_u32(m.arg_ptr(1), chars).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 4: { // GetCorrelatedTime(DWORD, LONGLONG*, MFTIME*)
            const GuestAddr pc = m.arg_ptr(2), ps = m.arg_ptr(3);
            if (pc == 0 || ps == 0) return E_POINTER_HR;  // recorded "GetCorrelatedTime(NULL) -> 80004003"
            i64 c = 0, s = 0;
            correlated(c, s);
            if (m.write_u64(pc, static_cast<u64>(c)).is_err()) return E_POINTER_HR;
            return m.write_u64(ps, static_cast<u64>(s)).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 5: // GetContinuityKey(DWORD*): recorded 0
            return m.write_u32(m.arg_ptr(1), 0).is_ok() ? S_OK_HR : E_POINTER_HR;
        case 6: // GetState(DWORD, MFCLOCK_STATE*)
            return m.write_u32(m.arg_ptr(2), static_cast<u32>(state())).is_ok() ? S_OK_HR : E_POINTER_HR;
        case 7: { // GetProperties(MFCLOCK_PROPERTIES*)
            // Recorded "corr 0 id GUID_NULL flags 0 freq 10000000 tol 50000 jitter 1".
            MfClockProperties p;
            p.frequency = kMFCLOCK_FREQUENCY_HNS;
            p.tolerance = kMFCLOCK_TOLERANCE_UNKNOWN;
            p.jitter = 1;
            return p.write(m, m.arg_ptr(1)) ? S_OK_HR : E_POINTER_HR;
        }
        case 8: { // GetUnderlyingClock(IMFClock**)
            if (m_underlying) return E_NOTIMPL_HR;  // not reachable through IMFClock
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_HR;
            GuestAddr cell = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_under == 0) {
                    auto u = std::make_shared<MfSystemTimeSourceObject>(m_rt, true);
                    m_under = m_rt.table.create(m, u, MfIface::PresentationTimeSource);
                    if (m_under == 0) return E_OUTOFMEMORY_HR;
                }
                cell = m_under;
                (void)m_rt.table.add_ref(cell);
            }
            if (m.write_ptr(out, cell).is_err()) {
                (void)m_rt.release(m, cell);
                return E_POINTER_HR;
            }
            return S_OK_HR;
        }
        default:
            return E_NOTIMPL_HR;
    }
}

u32 MfSystemTimeSourceObject::on_state(u32 slot, Marshaler& m) {
    const bool is64 = m.cpu_is_64bit();
    const mfx::Args a(m, slot == 3 ? "pqq" : slot == 7 ? "pqd" : "pq");
    const i64 sys = static_cast<i64>(a.q(1));
    std::lock_guard<std::mutex> lock(m_mutex);
    switch (slot) {
        case 3: { // OnClockStart(MFTIME, LONGLONG)
            // The time runs from hnsSystemTime (recorded "correlated after
            // OnClockStart(0 systime) -> large"); CURRENT continues the
            // current time (recorded "after Start(CURRENT) running: continues").
            const i64 off = static_cast<i64>(a.q(2));
            m_offset = off == kCurrent ? time_at_locked(sys) : off;
            m_start_sys = sys;
            m_state = MfClockState::Running;
            return S_OK_HR;
        }
        case 4: // OnClockStop(MFTIME): recorded S_OK also when stopped
            m_state = MfClockState::Stopped;
            m_offset = 0;
            return S_OK_HR;
        case 5: // OnClockPause(MFTIME): recorded MF_E_INVALIDREQUEST unless running
            if (m_state != MfClockState::Running) return kMF_E_INVALIDREQUEST;
            m_paused = time_at_locked(sys);
            m_state = MfClockState::Paused;
            return S_OK_HR;
        case 6: // OnClockRestart(MFTIME): recorded MF_E_INVALIDREQUEST unless paused
            if (m_state != MfClockState::Paused) return kMF_E_INVALIDREQUEST;
            m_offset = m_paused;
            m_start_sys = sys;
            m_state = MfClockState::Running;
            return S_OK_HR;
        case 7: { // OnClockSetRate(MFTIME, float)
            const float rate = m.arg_f32(is64 ? 2 : 3);
            // Recorded "OnClockSetRate(0) -> c00d36d0"; negative rates run
            // the time backwards (the clock rows "GetTime direction at -1").
            if (rate == 0.0f) return kMF_E_UNSUPPORTED_RATE;
            if (m_state == MfClockState::Running) {
                m_offset = time_at_locked(sys);
                m_start_sys = sys;
            }
            m_rate = rate;
            return S_OK_HR;
        }
        default:
            return E_NOTIMPL_HR;
    }
}

// ---------------------------------------------------------------------------
// Presentation clock
// ---------------------------------------------------------------------------

MfPresentationClockObject::MfPresentationClockObject(MfPlatManager& mgr) : m_mgr(mgr), m_rt(mgr.runtime()) {}

std::optional<MfIface> MfPresentationClockObject::query(const MfGuid& iid) const {
    // Recorded (== Clock "clock QI ..."): IMFPresentationClock, IMFClock,
    // IMFRateControl, IMFTimer, IMFShutdown (IMarshal: answers_marshal).
    if (iid == IID_IMFPresentationClock || iid == IID_IMFClock) return MfIface::PresentationClock;
    if (iid == IID_IMFRateControl) return MfIface::RateControl;
    if (iid == IID_IMFTimer) return MfIface::Timer;
    if (iid == IID_IMFShutdown) return MfIface::Shutdown;
    return std::nullopt;
}

u64 MfPresentationClockObject::call(MfIface iface, u32 slot, Marshaler& m) {
    switch (iface) {
        case MfIface::RateControl: return call_rate(slot, m);
        case MfIface::Timer: return call_timer(slot, m);
        case MfIface::Shutdown: return call_shutdown(slot, m);
        default: return call_clock(slot, m);
    }
}

u32 MfPresentationClockObject::state() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return static_cast<u32>(m_state);
}


u32 MfPresentationClockObject::forward(Marshaler& m, u32 slot, const std::vector<u64>& args) {
    GuestAddr ts = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ts = m_ts;
        // Recorded "no source GetTime / GetCorrelatedTime /
        // GetClockCharacteristics / GetProperties -> c00d9c41".
        if (ts == 0) return kMF_E_CLOCK_NO_TIME_SOURCE;
        m_rt.add_ref(m, ts);
    }
    std::vector<u64> all{ts};
    all.insert(all.end(), args.begin(), args.end());
    const u32 hr = m_rt.call(m, ts, slot, all.data(), all.size());
    (void)m_rt.release(m, ts);
    return hr;
}

u32 MfPresentationClockObject::host_time(Marshaler& m, i64& out) {
    const GuestAddr stage = m_rt.task_alloc(16);
    if (stage == 0) return E_OUTOFMEMORY_HR;
    const u32 hr = forward(m, 4, {0, stage, stage + 8});  // GetCorrelatedTime(0, &clock, &system)
    out = static_cast<i64>(m.read_u64(stage).value_or(0));
    m_rt.task_free(stage);
    return hr;
}

u32 MfPresentationClockObject::host_set_time_source(Marshaler& m, GuestAddr ts) {
    // Recorded "SetTimeSource(NULL) -> 00000000" (the time source is kept).
    if (ts == 0) return S_OK_HR;
    m_rt.add_ref(m, ts);
    // Recorded "SetTimeSource(guest) order: ts.GetClockCharacteristics()":
    // read once when set.
    const GuestAddr stage = m_rt.task_alloc(8);
    if (stage != 0) {
        const u64 args[2] = {ts, stage};
        (void)m_rt.call(m, ts, 3, args, 2);
        m_rt.task_free(stage);
    }
    // A time source set while the clock runs or is paused is brought to the
    // clock's state, continuing from the clock's current time: recorded
    // "after SetTimeSource while running GetTime -> >0" with a fresh system
    // time source and no state-sink call ("SetTimeSource while running
    // order: none"). The offset handed over is not observable in the
    // recording; the current time keeps the presentation continuous.
    MfClockState st = MfClockState::Invalid;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        st = m_state;
    }
    i64 current = 0;
    const bool sync = st == MfClockState::Running || st == MfClockState::Paused;
    if (sync && failed(host_time(m, current))) current = 0;
    GuestAddr old = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        old = m_ts;
        m_ts = ts;
    }
    (void)m_rt.release(m, old);
    if (sync) {
        const i64 sys = m_rt.services.now_100ns ? static_cast<i64>(m_rt.services.now_100ns()) : 0;
        notify(m, Note::Start, sys, current, 1.0f, true, {});
        if (st == MfClockState::Paused) notify(m, Note::Pause, sys, 0, 1.0f, true, {});
        float rate = 1.0f;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            rate = m_rate;
        }
        if (rate != 1.0f) notify(m, Note::Rate, sys, 0, rate, true, {});
    }
    return S_OK_HR;
}

void MfPresentationClockObject::call_sink(Marshaler& m, GuestAddr sink, Note note, i64 system, i64 offset,
                                          float rate) {
    const bool is64 = m.cpu_is_64bit();
    std::vector<u64> a{sink};
    push64(a, is64, system);
    if (note == Note::Start) push64(a, is64, offset);
    if (note == Note::Rate) a.push_back(float_bits(rate));
    (void)m_rt.call(m, sink, static_cast<u32>(note), a.data(), a.size());
}

void MfPresentationClockObject::notify(Marshaler& m, Note note, i64 system, i64 offset, float rate,
                                       bool to_time_source, std::vector<GuestAddr> sinks) {
    if (to_time_source) {
        // Recorded "guest ts Start(0) order: ts.QI(IMFClockStateSink),
        // ts.OnClockStart(>0,0),s.OnClockStart(>0,0)": the time source is
        // asked for its state sink at each transition and called first,
        // before the transition returns (GetTime right after Start reads the
        // new time: "running GetTime >= start offset: yes").
        GuestAddr ts = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            ts = m_ts;
            if (ts != 0) m_rt.add_ref(m, ts);
        }
        if (ts != 0) {
            const GuestAddr ss = query_iface(m_rt, m, ts, IID_IMFClockStateSink);
            if (ss != 0) {
                call_sink(m, ss, note, system, offset, rate);
                (void)m_rt.release(m, ss);
            }
            (void)m_rt.release(m, ts);
        }
    }
    if (sinks.empty()) return;
    // Recorded: the state sinks run after the transition returned
    // ("state sink calls still pending when a transition returned: yes"),
    // in the order added, one transition after another.
    m_pending.fetch_add(1);
    const auto work = [this, note, system, offset, rate, sinks](Marshaler& wm) {
        for (GuestAddr s : sinks) call_sink(wm, s, note, system, offset, rate);
        for (GuestAddr s : sinks) (void)m_rt.release(wm, s);
        m_pending.fetch_sub(1);
    };
    u32 queue = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        queue = m_queue;
    }
    if (queue == 0 || failed(m_mgr.queues().put_host(m, queue, work))) {
        // No queue (platform shutting down): notify on this thread.
        work(m);
    }
}

void MfPresentationClockObject::host_wait_notifications() const {
    for (int i = 0; i < 2000 && m_pending.load() != 0 && !MfWorkQueues::on_worker_thread(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void MfPresentationClockObject::host_after_notifications(Marshaler& m, std::function<void(Marshaler&)> work) {
    u32 queue = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        queue = m_queue;
    }
    if (queue != 0 && !failed(m_mgr.queues().put_host(m, queue, work))) return;
    work(m);
}

u32 MfPresentationClockObject::transition(Marshaler& m, MfClockState to, i64 offset) {
    Note note = Note::Start;
    std::vector<GuestAddr> sinks;
    bool orphan = false;
    const i64 sys = m_rt.services.now_100ns ? static_cast<i64>(m_rt.services.now_100ns()) : 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_ts == 0) return kMF_E_CLOCK_NO_TIME_SOURCE;  // recorded "no source Start / Stop / Pause"
        const MfClockState from = m_state;
        switch (to) {
            case MfClockState::Running:
                // Recorded: Start(CURRENT) from paused is a restart; every
                // other Start is OnClockStart with the offset as given.
                note = (from == MfClockState::Paused && offset == kCurrent) ? Note::Restart : Note::Start;
                // Recorded: timers set while stopped complete orphaned when
                // the clock starts ("stopped absolute fires after Start").
                orphan = from == MfClockState::Stopped || from == MfClockState::Invalid;
                if (note == Note::Start) m_last_offset = offset;
                break;
            case MfClockState::Stopped:
                if (from == MfClockState::Stopped) return kMF_E_CLOCK_STATE_ALREADY_SET;  // "Stop twice"
                note = Note::Stop;
                orphan = true;  // "pending at Stop fires within 600ms: yes" (orphaned)
                break;
            case MfClockState::Paused:
                if (from == MfClockState::Paused) return kMF_E_CLOCK_STATE_ALREADY_SET;  // "Pause while paused"
                if (from != MfClockState::Running) return kMF_E_INVALIDREQUEST;  // "Pause from stopped"
                note = Note::Pause;
                break;
            default:
                return E_INVALIDARG_HR;
        }
        m_state = to;
    }
    sinks = snapshot_sinks(m);
    if (orphan) orphan_timers(m);
    notify(m, note, sys, offset, 1.0f, true, std::move(sinks));
    reschedule(m);
    return S_OK_HR;
}

u32 MfPresentationClockObject::host_start(Marshaler& m, i64 offset) { return transition(m, MfClockState::Running, offset); }
u32 MfPresentationClockObject::host_pause(Marshaler& m) { return transition(m, MfClockState::Paused, 0); }
u32 MfPresentationClockObject::host_stop(Marshaler& m) { return transition(m, MfClockState::Stopped, 0); }

u32 MfPresentationClockObject::host_set_rate(Marshaler& m, bool thin, float rate) {
    // Recorded "SetRate(thin, 2.0) -> c00d36d1" (rate kept); any other rate
    // is accepted in every state (0, -1, 1e6), the time source's refusal
    // ignored ("guest ts SetRate(3) refused by the time source -> 0").
    if (thin) return kMF_E_THINNING_UNSUPPORTED;
    std::vector<GuestAddr> sinks;
    const i64 sys = m_rt.services.now_100ns ? static_cast<i64>(m_rt.services.now_100ns()) : 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_rate = rate;
    }
    sinks = snapshot_sinks(m);
    notify(m, Note::Rate, sys, 0, rate, true, std::move(sinks));
    reschedule(m);
    return S_OK_HR;
}

u32 MfPresentationClockObject::host_add_sink(Marshaler& m, GuestAddr sink) {
    if (sink == 0) return E_INVALIDARG_HR;  // recorded "AddClockStateSink(NULL) -> 80070057"
    Note note = Note::Start;
    i64 offset = 0;
    bool tell = false;
    std::lock_guard<std::recursive_mutex> sinks_lock(m_sink_mutex);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        // Recorded "AddClockStateSink s1 again -> 80070057".
        if (std::find(m_sinks.begin(), m_sinks.end(), sink) != m_sinks.end()) return E_INVALIDARG_HR;
        m_sinks.push_back(sink);
        // Recorded: the new sink is told the current state ("... while
        // running order: a.OnClockStart(>0,30000000)", "... while paused:
        // b.OnClockPause", "... while stopped: e.OnClockStop"), not the rate.
        switch (m_state) {
            case MfClockState::Running: note = Note::Start; offset = m_last_offset; tell = true; break;
            case MfClockState::Paused: note = Note::Pause; tell = true; break;
            case MfClockState::Stopped: note = Note::Stop; tell = true; break;
            default: break;
        }
    }
    m_rt.add_ref(m, sink);  // the clock's reference
    if (tell) {
        m_rt.add_ref(m, sink);  // the queued notification's
        const i64 sys = m_rt.services.now_100ns ? static_cast<i64>(m_rt.services.now_100ns()) : 0;
        notify(m, note, sys, offset, 1.0f, false, {sink});
    }
    return S_OK_HR;
}

u32 MfPresentationClockObject::host_remove_sink(Marshaler& m, GuestAddr sink) {
    if (sink == 0) return E_INVALIDARG_HR;
    // m_sink_mutex: a transition's snapshot never AddRefs a sink this call
    // has already released.
    std::lock_guard<std::recursive_mutex> sinks_lock(m_sink_mutex);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = std::find(m_sinks.begin(), m_sinks.end(), sink);
        // Recorded "RemoveClockStateSink(absent) -> 00000000".
        if (it == m_sinks.end()) return S_OK_HR;
        m_sinks.erase(it);
    }
    (void)m_rt.release(m, sink);
    return S_OK_HR;
}

std::vector<GuestAddr> MfPresentationClockObject::snapshot_sinks(Marshaler& m) {
    std::lock_guard<std::recursive_mutex> sinks_lock(m_sink_mutex);
    std::vector<GuestAddr> out;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        out = m_sinks;
    }
    for (GuestAddr s : out) m_rt.add_ref(m, s);
    return out;
}

void MfPresentationClockObject::deliver(Marshaler& m, GuestAddr result, u32 status) {
    (void)m_mgr.async().set_status(m, result, status);
    auto r = m_mgr.async().find(result);
    if (r && r->callback() == 0) {
        // Recorded "SetTimer(NULL callback) -> 00000000": nothing to invoke.
        (void)m_rt.release(m, result);
        return;
    }
    // Recorded "callback thread: different", "callback apartment: APTTYPE_MTA".
    (void)m_mgr.queues().put_owned(m, MfWorkQueues::kStandard, 0, result);
}

void MfPresentationClockObject::orphan_timers(Marshaler& m) {
    std::vector<Timer> gone;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        gone.swap(m_timers);
    }
    // Recorded "timer callback status c00d36db" for each.
    for (const Timer& t : gone) deliver(m, t.result, kMF_E_TIMER_ORPHANED);
}

void MfPresentationClockObject::fire_due(Marshaler& m) {
    i64 now = 0;
    float rate = 1.0f;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_state != MfClockState::Running || m_timers.empty()) return;
        rate = m_rate;
    }
    if (failed(host_time(m, now))) return;
    std::vector<Timer> due;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_state != MfClockState::Running) return;
        for (auto it = m_timers.begin(); it != m_timers.end();) {
            const bool ready = rate < 0.0f ? now <= it->due : now >= it->due;
            if (ready) {
                due.push_back(*it);
                it = m_timers.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (const Timer& t : due) deliver(m, t.result, S_OK_HR);
}

void MfPresentationClockObject::reschedule(Marshaler& m) {
    fire_due(m);
    MfWorkKey old = 0;
    i64 next = 0;
    float rate = 1.0f;
    bool any = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        old = m_wake;
        m_wake = 0;
        rate = m_rate;
        if (m_state == MfClockState::Running && !m_timers.empty() && !m_shutdown) {
            any = true;
            next = m_timers.front().due;
            for (const Timer& t : m_timers) next = rate < 0.0f ? std::max(next, t.due) : std::min(next, t.due);
        }
    }
    if (old != 0) (void)m_mgr.queues().cancel(m, old);
    if (!any) return;
    i64 now = 0;
    if (failed(host_time(m, now))) return;
    const double speed = std::fabs(static_cast<double>(rate)) > 1e-6 ? std::fabs(static_cast<double>(rate)) : 1.0;
    const double wall_100ns = std::fabs(static_cast<double>(next - now)) / speed;
    const i64 ms = static_cast<i64>(std::ceil(wall_100ns / 10000.0));
    GuestAddr cb = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_wake_cb == 0) {
            // The wake may run after the clock's final release (the work
            // item holds the callback, not the clock): it only reaches a
            // live clock.
            std::weak_ptr<MfPresentationClockObject> weak = weak_from_this();
            auto host = std::make_shared<MfHostCallbackObject>([weak](Marshaler& wm, GuestAddr) {
                auto self = weak.lock();
                if (!self) return;
                {
                    std::lock_guard<std::mutex> l(self->m_mutex);
                    self->m_wake = 0;
                }
                self->reschedule(wm);
            });
            m_wake_cb = m_rt.table.create(m, host, MfIface::AsyncCallback);
        }
        cb = m_wake_cb;
    }
    if (cb == 0) return;
    const GuestAddr result = m_mgr.async().new_result(m, 0, cb, 0);
    if (result == 0) return;
    const GuestAddr key_out = m_rt.task_alloc(8);
    if (key_out == 0) {
        (void)m_rt.release(m, result);
        return;
    }
    (void)m.write_u64(key_out, 0);
    const u32 hr = m_mgr.queues().schedule(m, result, -std::max<i64>(ms, 1), key_out);
    const MfWorkKey key = m.read_u64(key_out).value_or(0);
    m_rt.task_free(key_out);
    (void)m_rt.release(m, result);  // schedule keeps its own reference
    if (failed(hr)) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    m_wake = key;
}

void MfPresentationClockObject::host_retime(Marshaler& m) { reschedule(m); }

void MfPresentationClockObject::host_shutdown(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_shutdown = true;
        // Recorded "after Shutdown GetState -> MFCLOCK_STATE_INVALID".
        m_state = MfClockState::Invalid;
    }
    // Recorded "pending at Shutdown fires within 600ms: yes" (orphaned).
    orphan_timers(m);
    reschedule(m);
}

void MfPresentationClockObject::on_final_release(Marshaler& m) {
    std::vector<GuestAddr> drop;
    std::vector<Timer> timers;
    MfWorkKey wake = 0;
    GuestAddr wake_cb = 0;
    u32 queue = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        drop.swap(m_sinks);
        drop.push_back(m_ts);
        m_ts = 0;
        timers.swap(m_timers);
        wake = m_wake;
        m_wake = 0;
        wake_cb = m_wake_cb;
        m_wake_cb = 0;
        queue = m_queue;
        m_queue = 0;
    }
    if (wake != 0) (void)m_mgr.queues().cancel(m, wake);
    for (const Timer& t : timers) deliver(m, t.result, kMF_E_TIMER_ORPHANED);
    // Notifications still queued hold their own references; let them run
    // before the queue goes (bounded: each is a few guest calls).
    host_wait_notifications();
    if (queue != 0) (void)m_mgr.queues().unlock(queue);
    for (GuestAddr p : drop) (void)m_rt.release(m, p);
    (void)m_rt.release(m, wake_cb);
}

u64 MfPresentationClockObject::call_clock(u32 slot, Marshaler& m) {
    switch (slot) {
        case 3: // GetClockCharacteristics(DWORD*)
            return forward(m, 3, {m.arg(1)});
        case 4: { // GetCorrelatedTime(DWORD, LONGLONG*, MFTIME*)
            return forward(m, 4, {m.arg(1), m.arg(2), m.arg(3)});
        }
        case 5: // GetContinuityKey(DWORD*): recorded 0, also without a time source
            return m.write_u32(m.arg_ptr(1), 0).is_ok() ? S_OK_HR : E_POINTER_HR;
        case 6: { // GetState(DWORD, MFCLOCK_STATE*)
            const GuestAddr out = m.arg_ptr(2);
            if (out == 0) return E_POINTER_HR;  // recorded "GetState(NULL) -> 80004003"
            return m.write_u32(out, state()).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 7: // GetProperties(MFCLOCK_PROPERTIES*)
            return forward(m, 7, {m.arg(1)});
        case 8: // SetTimeSource(IMFPresentationTimeSource*)
            return host_set_time_source(m, m.arg_ptr(1));
        case 9: { // GetTimeSource(IMFPresentationTimeSource**)
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_HR;
            GuestAddr ts = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                ts = m_ts;
            }
            if (ts == 0) {
                (void)m.write_ptr(out, 0);
                return kMF_E_CLOCK_NO_TIME_SOURCE;  // recorded "no source GetTimeSource -> c00d9c41 null"
            }
            m_rt.add_ref(m, ts);
            if (m.write_ptr(out, ts).is_err()) {
                (void)m_rt.release(m, ts);
                return E_POINTER_HR;
            }
            return S_OK_HR;
        }
        case 10: { // GetTime(MFTIME*)
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_HR;
            i64 t = 0;
            const u32 hr = host_time(m, t);
            // Recorded "no source GetTime -> c00d9c41 unchanged".
            if (failed(hr)) return hr;
            return m.write_u64(out, static_cast<u64>(t)).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 11: return host_add_sink(m, m.arg_ptr(1));     // AddClockStateSink
        case 12: return host_remove_sink(m, m.arg_ptr(1));  // RemoveClockStateSink
        case 13: { // Start(LONGLONG)
            const mfx::Args a(m, "pq");
            return host_start(m, static_cast<i64>(a.q(1)));
        }
        case 14: return host_stop(m);   // Stop()
        case 15: return host_pause(m);  // Pause()
        default: return E_NOTIMPL_HR;
    }
}

u64 MfPresentationClockObject::call_rate(u32 slot, Marshaler& m) {
    switch (slot) {
        case 3: // SetRate(BOOL, float)
            return host_set_rate(m, m.arg(1) != 0, m.arg_f32(2));
        case 4: { // GetRate(BOOL*, float*)
            const GuestAddr pthin = m.arg_ptr(1), prate = m.arg_ptr(2);
            // Recorded "GetRate(NULL, NULL) -> 80070057", "GetRate(NULL
            // thin) -> 00000000 rate 1".
            if (prate == 0) return E_INVALIDARG_HR;
            float rate = 1.0f;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                rate = m_rate;
            }
            if (pthin != 0 && m.write_u32(pthin, 0).is_err()) return E_POINTER_HR;
            return m.write_u32(prate, float_bits(rate)).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        default:
            return E_NOTIMPL_HR;
    }
}

u64 MfPresentationClockObject::call_timer(u32 slot, Marshaler& m) {
    switch (slot) {
        case 3: { // SetTimer(DWORD, LONGLONG, IMFAsyncCallback*, IUnknown*, IUnknown**)
            const mfx::Args a(m, "pdqppp");
            const u32 flags = a.d(1);
            const i64 when = static_cast<i64>(a.q(2));
            const GuestAddr cb = a.p(3), st = a.p(4), key_out = a.p(5);
            MfClockState state = MfClockState::Invalid;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                // Recorded "after Shutdown SetTimer -> c00d3e85".
                if (m_shutdown) return kMF_E_SHUTDOWN;
                state = m_state;
            }
            i64 due = when;
            if ((flags & kMFTIMER_RELATIVE) != 0) {
                // Recorded: a relative timer counts in presentation time
                // ("relative across pause wall ms: pause excluded").
                i64 now = 0;
                if (!failed(host_time(m, now))) due = now + when;
            }
            const GuestAddr result = m_mgr.async().new_result(m, 0, cb, st);
            if (result == 0) return E_OUTOFMEMORY_HR;
            if (key_out != 0) {
                m_rt.add_ref(m, result);
                if (m.write_ptr(key_out, result).is_err()) {
                    (void)m_rt.release(m, result);
                    (void)m_rt.release(m, result);
                    return E_POINTER_HR;
                }
            }
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_timers.push_back({result, due});
            }
            reschedule(m);
            // Recorded "SetTimer relative 100ms stopped -> 000d9c44"; Learn:
            // MF_S_CLOCK_STOPPED while the clock is stopped.
            return state == MfClockState::Stopped ? kMF_S_CLOCK_STOPPED : S_OK_HR;
        }
        case 4: { // CancelTimer(IUnknown*)
            const GuestAddr key = m.arg_ptr(1);
            if (key == 0) {
                (void)m.raise_access_violation(false, 0);  // recorded "CancelTimer(NULL): exception c0000005"
                return E_POINTER_HR;
            }
            GuestAddr gone = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                const auto it = std::find_if(m_timers.begin(), m_timers.end(),
                                             [key](const Timer& t) { return t.result == key; });
                // Recorded: an unknown, fired or cancelled key is S_OK.
                if (it == m_timers.end()) return S_OK_HR;
                gone = it->result;
                m_timers.erase(it);
            }
            (void)m_rt.release(m, gone);
            reschedule(m);
            return S_OK_HR;
        }
        default:
            return E_NOTIMPL_HR;
    }
}

u64 MfPresentationClockObject::call_shutdown(u32 slot, Marshaler& m) {
    switch (slot) {
        case 3: // Shutdown(): recorded S_OK, twice too
            host_shutdown(m);
            return S_OK_HR;
        case 4: { // GetShutdownStatus(MFSHUTDOWN_STATUS*)
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_HR;
            bool down = false;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                down = m_shutdown;
            }
            // Recorded "GetShutdownStatus before -> c00d36b2 unchanged",
            // "after -> 1" (MFSHUTDOWN_COMPLETED).
            if (!down) return kMF_E_INVALIDREQUEST;
            return m.write_u32(out, kMFSHUTDOWN_COMPLETED).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        default:
            return E_NOTIMPL_HR;
    }
}

// ---------------------------------------------------------------------------
// Exports
// ---------------------------------------------------------------------------

u32 mf_create_presentation_clock(MfPlatManager& mgr, Marshaler& m, GuestAddr out) {
    if (out == 0) return E_POINTER_HR;  // recorded "MFCreatePresentationClock(NULL) -> 80004003"
    MfRuntime& rt = mgr.runtime();
    // The serial queue the state-sink notifications run on; the clock holds
    // its lock until its final release.
    const GuestAddr qout = rt.task_alloc(8);
    if (qout == 0) return E_OUTOFMEMORY_HR;
    (void)m.write_u32(qout, 0);
    u32 queue = 0;
    if (!failed(mgr.queues().allocate_serial(m, MfWorkQueues::kStandard, qout))) queue = m.read_u32(qout).value_or(0);
    rt.task_free(qout);
    if (queue == 0) return E_OUTOFMEMORY_HR;
    auto c = std::make_shared<MfPresentationClockObject>(mgr);
    c->adopt_queue(queue);
    const GuestAddr cell = rt.table.create(m, c, MfIface::PresentationClock);
    if (cell == 0) {
        (void)mgr.queues().unlock(queue);
        return E_OUTOFMEMORY_HR;
    }
    if (m.write_ptr(out, cell).is_err()) {
        (void)rt.release(m, cell);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u32 mf_create_system_time_source(MfPlatManager& mgr, Marshaler& m, GuestAddr out) {
    // Recorded "MFCreateSystemTimeSource(NULL) -> 80070057".
    if (out == 0) return E_INVALIDARG_HR;
    MfRuntime& rt = mgr.runtime();
    auto ts = std::make_shared<MfSystemTimeSourceObject>(rt, false);
    const GuestAddr cell = rt.table.create(m, ts, MfIface::PresentationTimeSource);
    if (cell == 0) return E_OUTOFMEMORY_HR;
    if (m.write_ptr(out, cell).is_err()) {
        (void)rt.release(m, cell);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u32 mf_shutdown_object(MfPlatManager& mgr, Marshaler& m, GuestAddr punk) {
    // Learn MFShutdownObject: IMFShutdown::Shutdown when the object has it;
    // recorded "MFShutdownObject(NULL) -> 00000000", "(object without
    // IMFShutdown) -> 00000000".
    MfRuntime& rt = mgr.runtime();
    const GuestAddr sd = query_iface(rt, m, punk, IID_IMFShutdown);
    if (sd == 0) return S_OK_HR;
    const u64 args[1] = {sd};
    const u32 hr = rt.call(m, sd, 3, args, 1);
    (void)rt.release(m, sd);
    return hr;
}

} // namespace vitreo::winapi::mf
