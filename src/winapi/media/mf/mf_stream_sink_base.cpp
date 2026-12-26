// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mf/mf_stream_sink_base.hpp"

#include <algorithm>

#include "winapi/media/mf/mf_clock.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_events.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_export_args.hpp"
#include "winapi/media/mfplat/mf_media_type_convert.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"
#include "winapi/media/mfplat/mf_work_queues.hpp"
#include "winapi/media/mfplat/mft_driver.hpp"

#include <cstring>

namespace vitreo::winapi::inline mf {

namespace {

using namespace mfsession;

constexpr u32 S_OK_HR = 0;
constexpr u32 E_NOTIMPL_HR = 0x80004001u;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_ABORT_HR = 0x80004004u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr u32 kQueueStandard = 1;  // MFASYNC_CALLBACK_QUEUE_STANDARD
// IMFSample GetSampleTime 35; IMFPresentationClock GetTime 10; IMFTimer
// SetTimer 3, CancelTimer 4 (mfobjects.h, mfidl.h).
constexpr u32 kGetSampleTime = 35, kGetSampleDuration = 37, kClockGetTime = 10, kSetTimer = 3, kCancelTimer = 4;

[[nodiscard]] bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

struct Tmp {
    MfRuntime& rt;
    GuestAddr at;
    Tmp(MfRuntime& r, u32 n) : rt(r), at(r.task_alloc(n)) {}
    ~Tmp() { rt.task_free(at); }
};

GuestAddr query_iface(MfRuntime& rt, Marshaler& m, GuestAddr punk, const MfGuid& iid) {
    if (punk == 0) return 0;
    Tmp t(rt, 24);
    if (!t.at || !MfAttributeStore::write_guid(m, t.at, iid)) return 0;
    (void)m.write_ptr(t.at + 16, 0);
    if (failed(rt.query(m, punk, t.at, t.at + 16))) return 0;
    return static_cast<GuestAddr>(m.read_ptr(t.at + 16).value_or(0));
}

/// IMFSample::GetSampleTime of any sample (Vitreo's directly).
u32 sample_time(MfRuntime& rt, Marshaler& m, GuestAddr sample, i64& out) {
    if (auto s = rt.table.find_as<MfSampleObject>(sample)) {
        auto t = s->sample_time();
        if (!t) return kMF_E_NO_SAMPLE_TIMESTAMP;
        out = *t;
        return S_OK_HR;
    }
    Tmp t(rt, 8);
    if (!t.at) return E_OUTOFMEMORY_HR;
    const u64 a[2] = {sample, t.at};
    const u32 hr = rt.call(m, sample, kGetSampleTime, a, 2);
    if (failed(hr)) return hr;
    out = static_cast<i64>(m.read_u64(t.at).value_or(0));
    return S_OK_HR;
}

/// IMFSample::GetSampleDuration of any sample; 0 when it has none.
i64 sample_duration(MfRuntime& rt, Marshaler& m, GuestAddr sample) {
    if (auto s = rt.table.find_as<MfSampleObject>(sample)) return s->sample_duration().value_or(0);
    Tmp t(rt, 8);
    if (!t.at) return 0;
    const u64 a[2] = {sample, t.at};
    if (failed(rt.call(m, sample, kGetSampleDuration, a, 2))) return 0;
    return static_cast<i64>(m.read_u64(t.at).value_or(0));
}

} // namespace

MfStreamSinkBase::MfStreamSinkBase(MfPlatManager& mgr, u32 id, Policy policy)
    : MfAttributeObject(mgr.runtime()), m_mgr(mgr), m_policy(policy), m_id(id) {}

MfStreamSinkBase::~MfStreamSinkBase() = default;

std::optional<MfIface> MfStreamSinkBase::query(const MfGuid& iid) const {
    if (iid == IID_IMFStreamSink || iid == IID_IMFMediaEventGenerator) return MfIface::StreamSink;
    if (iid == IID_IMFMediaTypeHandler) return MfIface::MediaTypeHandler;
    if (iid == IID_IMFClockStateSink) return MfIface::ClockStateSink;
    if (iid == IID_IMFGetService) return MfIface::GetService;
    return MfAttributeObject::query(iid);
}

u32 MfStreamSinkBase::init(Marshaler& m, GuestAddr owner, GuestAddr current, std::vector<GuestAddr> types) {
    Tmp t(m_rt, 8);
    if (!t.at) return E_OUTOFMEMORY_HR;
    if (const u32 hr = m_mgr.queues().allocate_serial(m, kQueueStandard, t.at); failed(hr)) return hr;
    m_work_queue = m.read_u32(t.at).value_or(0);
    if (const u32 hr = m_mgr.events().create_queue(m, t.at); failed(hr)) return hr;
    m_queue_cell = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    m_queue = m_rt.table.find_as<MfEventQueueObject>(m_queue_cell);
    if (!m_queue) return E_OUTOFMEMORY_HR;
    std::weak_ptr<MfStreamSinkBase> weak = weak_from_this();
    m_timer_cb = m_rt.table.create(m,
                                   std::make_shared<MfHostCallbackObject>([weak](Marshaler& wm, GuestAddr result) {
                                       auto self = weak.lock();
                                       if (!self) return;
                                       GuestAddr key = 0;
                                       {
                                           std::lock_guard<std::mutex> lock(self->m_mutex);
                                           if (self->m_timer_key == result) {
                                               key = self->m_timer_key;
                                               self->m_timer_key = 0;
                                           } else if (self->m_timer_arming) {
                                               // Fired before SetTimer returned its key
                                               // (arm_timer drops the key then).
                                               self->m_timer_fired_early = true;
                                           }
                                       }
                                       if (key) (void)self->m_rt.release(wm, key);
                                       self->schedule_pump(wm);
                                   }),
                                   MfIface::AsyncCallback);
    if (m_timer_cb == 0) return E_OUTOFMEMORY_HR;
    m_owner = owner;
    if (current) {
        m_rt.add_ref(m, current);
        m_rt.add_ref(m, current);
    }
    m_current = current;
    m_template = current;
    for (GuestAddr ty : types) m_rt.add_ref(m, ty);
    m_types = std::move(types);
    return S_OK_HR;
}

bool MfStreamSinkBase::is_shut_down() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_shutdown;
}

MfStreamSinkBase::State MfStreamSinkBase::state() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_state;
}

bool MfStreamSinkBase::idle() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return !m_pump_queued && !m_rendering;
}

void MfStreamSinkBase::post(Marshaler& m, u32 type, u32 status, const MfAttributeStore::Item& value) {
    post_ext(m, type, MfGuid{}, status, value);
}

void MfStreamSinkBase::post_ext(Marshaler& m, u32 type, const MfGuid& ext, u32 status,
                                const MfAttributeStore::Item& value) {
    GuestAddr q = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        q = m_queue_cell;
    }
    if (q) (void)m_mgr.events().queue_event_param(m, q, type, ext, status, value);
}

// ---- type handler ----------------------------------------------------------

u32 MfStreamSinkBase::supports(Marshaler& m, GuestAddr type) {
    u32 hr = S_OK_HR;
    auto cand = m_mgr.types().read_type(m, type, hr);
    if (!cand) return failed(hr) ? hr : kMF_E_INVALIDMEDIATYPE;
    std::vector<GuestAddr> refs;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        refs = m_types;
        if (refs.empty() && m_template) refs.push_back(m_template);
        for (GuestAddr r : refs) m_rt.add_ref(m, r);
    }
    u32 out = kMF_E_INVALIDMEDIATYPE;
    for (GuestAddr r : refs) {
        u32 h2 = S_OK_HR;
        auto listed = m_mgr.types().read_type(m, r, h2);
        if (out != S_OK_HR && listed && mfconv::compare_full_to_partial(*cand, *listed)) out = S_OK_HR;
    }
    for (GuestAddr r : refs) (void)m_rt.release(m, r);
    return out;
}

u32 MfStreamSinkBase::is_type_supported(Marshaler& m, GuestAddr type, GuestAddr closest_out) {
    if (is_shut_down()) return kMF_E_STREAMSINK_REMOVED;
    // Recorded "handler IsMediaTypeSupported(NULL) -> 80004003"; the closest
    // type is never offered ("... -> c00d36b4 closest NULL").
    if (closest_out != 0 && m_policy.write_closest_null) (void)m.write_ptr(closest_out, 0);
    if (type == 0) return E_POINTER_HR;
    return supports(m, type);
}

u32 MfStreamSinkBase::type_count(u32& n) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_shutdown) return kMF_E_STREAMSINK_REMOVED;
    n = static_cast<u32>(m_types.size());
    return S_OK_HR;
}

u32 MfStreamSinkBase::type_at(Marshaler& m, u32 i, GuestAddr& out) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_shutdown) return kMF_E_STREAMSINK_REMOVED;
    // Recorded "handler GetMediaTypeByIndex(0) -> c00d36b9" with none listed.
    if (i >= m_types.size()) return kMF_E_NO_MORE_TYPES;
    out = m_types[i];
    m_rt.add_ref(m, out);
    return S_OK_HR;
}

u32 MfStreamSinkBase::set_type(Marshaler& m, GuestAddr type) {
    if (is_shut_down()) return kMF_E_STREAMSINK_REMOVED;
    if (type == 0) return E_POINTER_HR;
    if (const u32 hr = accepts_current(m, type); failed(hr)) return hr;
    // Recorded "partial current after set is the set object: same".
    m_rt.add_ref(m, type);
    GuestAddr old = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        old = m_current;
        m_current = type;
    }
    (void)m_rt.release(m, old);
    return S_OK_HR;
}

u32 MfStreamSinkBase::current_type(Marshaler& m, GuestAddr& out) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_shutdown) return kMF_E_STREAMSINK_REMOVED;
    if (m_current == 0) return kMF_E_NOT_INITIALIZED;  // Learn GetCurrentMediaType
    out = m_current;
    m_rt.add_ref(m, out);
    return S_OK_HR;
}

u32 MfStreamSinkBase::major_type(Marshaler& m, MfGuid& out) {
    GuestAddr t = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_STREAMSINK_REMOVED;
        t = m_current ? m_current : (m_types.empty() ? 0 : m_types.front());
        if (t == 0) return kMF_E_NOT_INITIALIZED;
        m_rt.add_ref(m, t);
    }
    u32 hr = S_OK_HR;
    auto items = m_mgr.types().read_type(m, t, hr);
    (void)m_rt.release(m, t);
    if (!items) return hr;
    for (const auto& it : *items)
        if (it.key == mfguid::MF_MT_MAJOR_TYPE && it.vt == kVtClsid) {
            out = it.guid;
            return S_OK_HR;
        }
    return kMF_E_ATTRIBUTENOTFOUND;
}

// ---- samples and markers -----------------------------------------------------

u32 MfStreamSinkBase::process_sample(Marshaler& m, GuestAddr sample) {
    // Recorded "stream sink ProcessSample after Shutdown -> 80004003" (with
    // NULL): the pointer is checked first.
    if (sample == 0) return E_POINTER_HR;
    if (is_shut_down()) return kMF_E_STREAMSINK_REMOVED;
    i64 time = 0;
    // Recorded "no time ProcessSample -> c00d36c8".
    if (const u32 hr = sample_time(m_rt, m, sample, time); failed(hr)) return hr;
    bool inline_render = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_STREAMSINK_REMOVED;
        if (m_credits > 0) --m_credits;
        const bool running = m_state == State::Running && m_clock != 0;
        // Recorded (the grabber): a sample given with no clock, while the
        // clock is stopped or paused is accepted and dropped.
        if (!running && m_policy.drop_unless_running) return S_OK_HR;
        if (running && m_policy.render_inline && m_entries.empty()) {
            inline_render = true;
        } else {
            m_rt.add_ref(m, sample);
            m_entries.push_back(Entry{false, 0, sample, time, {}});
        }
    }
    if (inline_render) {
        // Recorded "IGNORE_CLOCK callback thread: the ProcessSample caller".
        render(m, sample, time);
        return S_OK_HR;
    }
    schedule_pump(m);
    return S_OK_HR;
}

u32 MfStreamSinkBase::deliver_now(Marshaler& m, GuestAddr sample, const std::function<u32(i64)>& deliver) {
    if (sample == 0) return E_POINTER_HR;
    if (is_shut_down()) return kMF_E_STREAMSINK_REMOVED;
    i64 time = 0;
    if (const u32 hr = sample_time(m_rt, m, sample, time); failed(hr)) return hr;
    const i64 duration = sample_duration(m_rt, m, sample);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_STREAMSINK_REMOVED;
        if (m_credits > 0) --m_credits;
    }
    const u32 hr = deliver(time);
    if (!failed(hr)) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_handed = true;
            m_handed_start = time;
            m_handed_end = time + duration;
        }
        // S_FALSE: the renderer keeps the sample for later (its mixer did
        // not accept it yet); the next request waits for that hand-off.
        if (hr == kDeliverKept) return S_OK_HR;
        (void)post_requests(m, 1);
    }
    return hr;
}

u32 MfStreamSinkBase::place_marker(Marshaler& m, u32 kind, const MfAttributeStore::Item& value,
                                   const MfAttributeStore::Item& context) {
    // Recorded "PlaceMarker(99) -> 00000000": every type is queued alike
    // (on_marker sees the kind).
    (void)value;  // the marker value (TICK time, EVENT data) belongs to the sink kind
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_STREAMSINK_REMOVED;
        Entry e;
        e.marker = true;
        e.kind = kind;
        e.context = context;
        if (e.context.vt == kVtUnknown && e.context.punk) m_rt.add_ref(m, e.context.punk);
        m_entries.push_back(std::move(e));
    }
    schedule_pump(m);
    return S_OK_HR;
}

u32 MfStreamSinkBase::flush(Marshaler& m) {
    std::deque<Entry> dropped;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_STREAMSINK_REMOVED;
        dropped.swap(m_entries);
        m_handed = false;
        m_first_rendered = false;
        m_shown_unreported = false;
        m_scrub_owed = false;
        m_step_left = 0;
        m_step_hold = false;
    }
    cancel_timer(m);
    drop_entries(m, std::move(dropped), m_policy.abort_markers_on_flush);
    return S_OK_HR;
}

void MfStreamSinkBase::frame_step(Marshaler& m, u32 frames) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown || m_state != State::Running) return;
        // A new request adds to one still owed (EvrPresentEngine::step);
        // STEP(0) steps one frame.
        m_step_left += frames ? frames : 1;
        m_step_hold = false;
    }
    schedule_pump(m);
}

void MfStreamSinkBase::cancel_frame_step() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_step_left = 0;
}

void MfStreamSinkBase::drop_entries(Marshaler& m, std::deque<Entry> entries, bool abort_markers) {
    for (auto& e : entries) {
        if (e.marker) {
            // Learn PlaceMarker: a flushed marker is reported with E_ABORT.
            if (abort_markers) post(m, kMEStreamSinkMarker, E_ABORT_HR, e.context);
            if (e.context.vt == kVtUnknown) (void)m_rt.release(m, e.context.punk);
        } else {
            (void)m_rt.release(m, e.sample);
        }
    }
}

u32 MfStreamSinkBase::get_service(Marshaler& m, const MfGuid& svc, const MfGuid& iid, GuestAddr out) {
    (void)svc; (void)iid;
    // Recorded "grabber stream sink MFGetService(...) -> c00d36ba all".
    if (out != 0) (void)m.write_ptr(out, 0);
    return kMF_E_UNSUPPORTED_SERVICE;
}

// ---- clock -----------------------------------------------------------------

void MfStreamSinkBase::set_clock(Marshaler& m, GuestAddr clock) {
    if (clock) m_rt.add_ref(m, clock);
    GuestAddr old = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        old = m_clock;
        m_clock = m_shutdown ? 0 : clock;
        // Learn IMFMediaSink::SetPresentationClock: the sink follows the
        // clock it is given; with none it is not running, so the next
        // clock's start is a start from stopped (its full request depth:
        // recorded "skip next ... OnSetPresentationClock(NULL),
        // OnSetPresentationClock(clock),OnClockStart(14799999),
        // OnProcessSample" for a sink whose queued samples a skip flushed).
        if (clock == 0 && old != 0) {
            m_state = State::Stopped;
            m_credits = 0;
        }
    }
    if (is_shut_down() && clock) (void)m_rt.release(m, clock);
    (void)m_rt.release(m, old);
}

bool MfStreamSinkBase::clock_time(Marshaler& m, i64& out) {
    GuestAddr c = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        c = m_clock;
        if (c) m_rt.add_ref(m, c);
    }
    if (!c) return false;
    bool ok = false;
    if (auto own = m_rt.table.find_as<MfPresentationClockObject>(c)) {
        ok = !failed(own->host_time(m, out));
    } else {
        Tmp t(m_rt, 8);
        const u64 a[2] = {c, t.at};
        ok = t.at && !failed(m_rt.call(m, c, kClockGetTime, a, 2));
        if (ok) out = static_cast<i64>(m.read_u64(t.at).value_or(0));
    }
    (void)m_rt.release(m, c);
    return ok;
}

bool MfStreamSinkBase::clock_rate(Marshaler& m, float& out) {
    GuestAddr c = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        c = m_clock;
        if (c) m_rt.add_ref(m, c);
    }
    if (!c) return false;
    bool ok = false;
    if (auto own = m_rt.table.find_as<MfPresentationClockObject>(c)) {
        out = own->host_rate();
        ok = true;
    } else if (const GuestAddr rc = query_iface(m_rt, m, c, IID_IMFRateControl)) {
        // IMFRateControl::GetRate(BOOL*, float*), slot 4.
        Tmp t(m_rt, 8);
        const u64 a[3] = {rc, t.at, t.at + 4};
        ok = t.at && !failed(m_rt.call(m, rc, 4, a, 3));
        if (ok) {
            const u32 bits = m.read_u32(t.at + 4).value_or(0x3f800000u);
            std::memcpy(&out, &bits, 4);
        }
        (void)m_rt.release(m, rc);
    }
    (void)m_rt.release(m, c);
    return ok;
}

void MfStreamSinkBase::clock_event(Marshaler& m, ClockNote note, i64 system, i64 offset, float rate) {
    if (is_shut_down()) return;
    // scrub_at_rate_zero while this sink renders its frames itself (an EVR
    // hosting a guest presenter leaves the step to it: MFVP_MESSAGE_STEP).
    const bool scrubs = m_policy.scrub_at_rate_zero && scrubs_itself();
    if (scrubs && (note == ClockNote::Start || note == ClockNote::Restart)) {
        // The rate the clock runs at (a rate set before this sink was a
        // clock state sink never reached OnClockSetRate).
        float now = 1.0f;
        if (clock_rate(m, now)) {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_rate = now;
        }
    }
    on_clock(m, note, system, offset, rate);
    u32 requests = 0;
    u32 event = 0;
    bool scrubbed = false;
    i64 scrubbed_time = 0;
    std::deque<Entry> dropped;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return;
        const i64 depth = request_depth();
        const bool silent = m_policy.untyped_silent && m_current == 0;
        switch (note) {
            case ClockNote::Start:
            case ClockNote::Restart:
                // Recorded "<case> requests at Start / restart / Start after
                // Stop / Start while running".
                if (m_state == State::Stopped) {
                    if (!m_policy.start_keeps_credits) m_credits = 0;
                    requests = static_cast<u32>(std::max<i64>(0, depth - m_credits));
                } else if (m_state == State::Paused ||
                           (m_state == State::Running && m_policy.start_while_running_tops_up)) {
                    requests = static_cast<u32>(std::max<i64>(0, depth - m_credits));
                }
                if (scrubs && m_rate == 0.0f) {
                    // Scrubbing: one frame per Start. A frame already shown
                    // since the last flush (the preroll's) is this Start's.
                    if (m_shown_unreported) {
                        requests = 0;
                        scrubbed = true;
                        scrubbed_time = m_shown_time;
                    } else {
                        requests = m_credits > 0 ? 0u : 1u;
                        m_scrub_owed = true;
                    }
                }
                m_shown_unreported = false;
                if (silent) requests = 0;
                m_credits += requests;
                m_state = State::Running;
                event = silent ? 0 : kMEStreamSinkStarted;
                break;
            case ClockNote::Stop:
                m_state = State::Stopped;
                m_credits = 0;
                m_step_left = 0;
                m_step_hold = false;
                dropped.swap(m_entries);
                m_first_rendered = false;
                m_shown_unreported = false;
        m_shown_unreported = false;
                event = kMEStreamSinkStopped;
                break;
            case ClockNote::Pause:
                m_state = State::Paused;
                event = kMEStreamSinkPaused;
                break;
            case ClockNote::Rate:
                m_rate = rate;
                if (rate != 0.0f) m_scrub_owed = false;
                event = kMEStreamSinkRateChanged;
                break;
        }
    }
    if (note == ClockNote::Stop || note == ClockNote::Pause) cancel_timer(m);
    drop_entries(m, std::move(dropped), false);
    // Recorded "after Start events: MEStreamSinkRequestSample x4,
    // MEStreamSinkStarted".
    const bool own_event = event == 0 || (!m_policy.post_started_paused &&
                                          (event == kMEStreamSinkStarted || event == kMEStreamSinkPaused));
    if (m_policy.started_before_requests && !own_event) post(m, event, S_OK_HR);
    for (u32 i = 0; i < requests; ++i) post(m, kMEStreamSinkRequestSample, S_OK_HR);
    if (!m_policy.started_before_requests && !own_event) post(m, event, S_OK_HR);
    if (scrubbed) on_scrubbed(m, scrubbed_time);
    if (note == ClockNote::Start || note == ClockNote::Restart) schedule_pump(m);
}

// ---- rendering -----------------------------------------------------------------

void MfStreamSinkBase::schedule_pump(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown || m_pump_queued) return;
        m_pump_queued = true;
    }
    std::weak_ptr<MfStreamSinkBase> weak = weak_from_this();
    const u32 hr = m_mgr.queues().put_host(m, m_work_queue, [weak](Marshaler& wm) {
        if (auto self = weak.lock()) self->pump(wm);
    });
    if (failed(hr)) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pump_queued = false;
    }
}

u32 MfStreamSinkBase::post_requests(Marshaler& m, u32 n) {
    u32 posted = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return 0;
        while (posted < n && m_credits < static_cast<i64>(request_depth())) {
            ++m_credits;
            ++posted;
        }
    }
    for (u32 i = 0; i < posted; ++i) post(m, kMEStreamSinkRequestSample, S_OK_HR);
    return posted;
}

void MfStreamSinkBase::request_after_render(Marshaler& m) {
    bool post_one = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return;
        if (m_policy.untyped_silent && m_current == 0) return;
        if (m_credits < static_cast<i64>(request_depth())) {
            ++m_credits;
            post_one = true;
        }
    }
    if (post_one) post(m, kMEStreamSinkRequestSample, S_OK_HR);
}

void MfStreamSinkBase::render(Marshaler& m, GuestAddr sample, i64 time) {
    on_sample(m, sample, time);
    request_after_render(m);
}

void MfStreamSinkBase::pump(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pump_queued = false;
        if (m_rendering) return;  // the running pump picks the new entries up
        m_rendering = true;
    }
    for (;;) {
        bool is_marker = false;
        bool early = false;  // the prerolled frame (render_first_while_stopped)
        bool scrub = false;   // a frame shown at rate 0 (scrub_at_rate_zero)
        bool report = false;  // ... the one a Start at rate 0 asked for
        i64 due = 0;
        bool wait_marker = false;  // a marker due at a clock time (deliver_now)
        bool step_drop = false;    // frame_step: a sample stepped over
        bool step_show = false;    // ... the one it shows
        bool step_scrub = false;   // ... at rate 0
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_shutdown || m_entries.empty() || m_step_hold) break;
            const Entry& head = m_entries.front();
            is_marker = head.marker;
            if (!is_marker && m_step_left > 0 && m_state == State::Running) {
                if (m_step_left > 1) {
                    step_drop = true;
                } else {
                    step_show = true;
                    step_scrub = m_rate == 0.0f;
                    m_step_hold = !step_scrub;
                }
                --m_step_left;
                m_first_rendered = true;
                m_scrub_owed = false;
            }
            const bool stepping = step_drop || step_show;
            if (!stepping && is_marker && m_policy.markers_wait_running && m_state != State::Running) break;
            if (!stepping && is_marker && m_handed && m_clock != 0) {
                // Behind samples handed on at once (deliver_now): reached
                // when the running clock passes the newest one's end (its
                // start at a reverse rate).
                if (m_state != State::Running) break;
                due = m_rate < 0.0f ? m_handed_start : m_handed_end;
                wait_marker = true;
            }
            if (stepping) {
                // frame_step took the head: no clock wait.
            } else if (!is_marker && m_policy.scrub_at_rate_zero && m_rate == 0.0f && m_state == State::Running) {
                // Scrubbing: the Start's one frame at once, the rest held; a
                // seek's preroll shows its first frame (reported at the Start).
                if (m_scrub_owed) {
                    m_scrub_owed = false;
                    scrub = report = true;
                } else if (!m_first_rendered) {
                    scrub = true;
                    m_shown_unreported = true;
                    m_shown_time = head.time;
                } else {
                    break;
                }
                m_first_rendered = true;
            } else if (!is_marker) {
                if (m_state != State::Running || m_clock == 0) {
                    if (!m_policy.render_first_while_stopped || m_first_rendered) break;
                    early = true;
                    m_shown_unreported = true;
                    m_shown_time = head.time;
                }
                due = head.time - m_policy.render_lead;
                m_first_rendered = true;
            }
        }
        if (wait_marker) {
            i64 now = 0;
            if (!clock_time(m, now)) break;
            float rate = 1.0f;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                rate = m_rate;
            }
            if (rate < 0.0f ? now > due : now < due) {
                arm_timer(m, due);
                break;
            }
        }
        if (!is_marker && !early && !scrub && !step_drop && !step_show && !m_policy.render_inline) {
            // A sample at the head renders when the clock reaches its time
            // ("future sample on time (within 10 ms): yes"); late ones at once.
            i64 now = 0;
            if (!clock_time(m, now)) break;
            if (now < due) {
                arm_timer(m, due);
                break;
            }
        }
        Entry e;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_shutdown || m_entries.empty()) break;
            e = std::move(m_entries.front());
            m_entries.pop_front();
        }
        if (e.marker) {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_handed = false;
            }
            // Recorded "MEStreamSinkMarker(00000000,VT_UI4=11)": the context
            // is the event value.
            on_marker(m, e.kind);
            post(m, kMEStreamSinkMarker, S_OK_HR, e.context);
            if (e.context.vt == kVtUnknown) (void)m_rt.release(m, e.context.punk);
            continue;
        }
        if (step_drop) {
            request_after_render(m);
        } else if (step_show) {
            on_sample(m, e.sample, e.time);
            if (step_scrub) on_scrubbed(m, e.time);
            request_after_render(m);
        } else if (scrub) {
            on_sample(m, e.sample, e.time);
            if (report) on_scrubbed(m, e.time);
        } else {
            render(m, e.sample, e.time);
        }
        (void)m_rt.release(m, e.sample);
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_rendering = false;
}

void MfStreamSinkBase::arm_timer(Marshaler& m, i64 due) {
    GuestAddr clock = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_timer_key != 0 || m_timer_arming || m_clock == 0 || m_shutdown) return;
        m_timer_arming = true;
        m_timer_fired_early = false;
        clock = m_clock;
        m_rt.add_ref(m, clock);
    }
    auto done_arming = [this] {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_timer_arming = false;
    };
    const GuestAddr timer = query_iface(m_rt, m, clock, IID_IMFTimer);
    (void)m_rt.release(m, clock);
    if (!timer) {
        done_arming();
        return;
    }
    Tmp t(m_rt, 8);
    if (t.at) {
        (void)m.write_ptr(t.at, 0);
        std::vector<u64> a{timer, 0};
        if (m.cpu_is_64bit()) {
            a.push_back(static_cast<u64>(due));
        } else {
            a.push_back(static_cast<u64>(due) & 0xFFFFFFFFull);
            a.push_back(static_cast<u64>(due) >> 32);
        }
        a.push_back(m_timer_cb);
        a.push_back(0);
        a.push_back(t.at);
        const u32 hr = m_rt.call(m, timer, kSetTimer, a.data(), a.size());
        const GuestAddr key = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
        if (!failed(hr) && key) {
            bool keep = false;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_timer_key == 0 && !m_shutdown && !m_timer_fired_early) {
                    m_timer_key = key;
                    keep = true;
                }
                m_timer_arming = false;
                m_timer_fired_early = false;
            }
            if (!keep) (void)m_rt.release(m, key);
        } else {
            done_arming();
        }
    } else {
        done_arming();
    }
    (void)m_rt.release(m, timer);
}

void MfStreamSinkBase::cancel_timer(Marshaler& m) {
    GuestAddr key = 0, clock = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        key = m_timer_key;
        m_timer_key = 0;
        clock = m_clock;
        if (clock) m_rt.add_ref(m, clock);
    }
    if (key && clock) {
        if (const GuestAddr timer = query_iface(m_rt, m, clock, IID_IMFTimer)) {
            const u64 a[2] = {timer, key};
            (void)m_rt.call(m, timer, kCancelTimer, a, 2);
            (void)m_rt.release(m, timer);
        }
    }
    (void)m_rt.release(m, key);
    (void)m_rt.release(m, clock);
}

// ---- shutdown ----------------------------------------------------------------

void MfStreamSinkBase::shutdown(Marshaler& m) {
    cancel_timer(m);
    std::deque<Entry> dropped;
    GuestAddr clock = 0, current = 0, templ = 0, queue_cell = 0, cb = 0;
    std::vector<GuestAddr> types;
    std::shared_ptr<MfEventQueueObject> queue;
    u32 work = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return;
        m_shutdown = true;
        dropped.swap(m_entries);
        clock = m_clock;
        current = m_current;
        templ = m_template;
        m_template = 0;
        types.swap(m_types);
        queue = m_queue;
        queue_cell = m_queue_cell;
        cb = m_timer_cb;
        work = m_work_queue;
        m_clock = m_current = m_queue_cell = m_timer_cb = m_owner = 0;
        m_work_queue = 0;
    }
    drop_entries(m, std::move(dropped), false);
    if (queue) (void)queue->shutdown(m);
    (void)m_rt.release(m, queue_cell);
    (void)m_rt.release(m, clock);
    (void)m_rt.release(m, current);
    (void)m_rt.release(m, templ);
    for (GuestAddr t : types) (void)m_rt.release(m, t);
    if (cb) (void)m_rt.table.release(m, cb);
    if (work) (void)m_mgr.queues().unlock(work);
}

void MfStreamSinkBase::on_final_release(Marshaler& m) {
    shutdown(m);
    MfAttributeObject::on_final_release(m);
}

// ---- vtable slots ----------------------------------------------------------------

u64 MfStreamSinkBase::call(MfIface iface, u32 slot, Marshaler& m) {
    switch (iface) {
        case MfIface::StreamSink: return call_stream(slot, m);
        case MfIface::MediaTypeHandler: return call_handler(slot, m);
        case MfIface::ClockStateSink: return call_clock_sink(slot, m);
        case MfIface::GetService: {
            if (slot != 3) return E_NOTIMPL_HR;
            MfGuid svc{}, iid{};
            if (!MfAttributeStore::read_guid(m, m.arg_ptr(1), svc) || !MfAttributeStore::read_guid(m, m.arg_ptr(2), iid))
                return E_POINTER_HR;
            return get_service(m, svc, iid, m.arg_ptr(3));
        }
        default: return MfAttributeObject::call(iface, slot, m);
    }
}

u64 MfStreamSinkBase::call_stream(u32 slot, Marshaler& m) {
    if (slot >= 3 && slot <= 6) {
        // IMFMediaEventGenerator over the event queue (QueueEvent is the
        // queue's QueueEventParamVar). Recorded "stream sink GetEvent after
        // Shutdown -> c00d4a38".
        std::shared_ptr<MfEventQueueObject> q;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_shutdown) return kMF_E_STREAMSINK_REMOVED;
            q = m_queue;
        }
        return q->call(MfIface::MediaEventQueue, slot == 6 ? 7 : slot, m);
    }
    switch (slot) {
        case 7: {  // GetMediaSink(IMFMediaSink**)
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_HR;
            GuestAddr owner = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_shutdown) return kMF_E_STREAMSINK_REMOVED;
                owner = m_owner;
                if (owner) m_rt.add_ref(m, owner);
            }
            return m.write_ptr(out, owner).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 8: {  // GetIdentifier(DWORD*); recorded "... after sink shutdown -> c00d4a38"
            if (is_shut_down()) return kMF_E_STREAMSINK_REMOVED;
            return m.write_u32(m.arg_ptr(1), m_id).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 9: {  // GetMediaTypeHandler(IMFMediaTypeHandler**)
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_HR;
            if (is_shut_down()) return kMF_E_STREAMSINK_REMOVED;
            auto self = m_rt.table.find(m.arg_ptr(0));
            if (!self) return E_POINTER_HR;
            const GuestAddr cell = m_rt.table.cell_for(m, self->object, MfIface::MediaTypeHandler);
            if (cell == 0) return E_OUTOFMEMORY_HR;
            m_rt.add_ref(m, cell);  // an out interface carries a reference (COM)
            return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 10: return process_sample(m, m.arg_ptr(1));
        case 11: {  // PlaceMarker(MFSTREAMSINK_MARKER_TYPE, const PROPVARIANT*, const PROPVARIANT*)
            MfAttributeStore::Item value, context;
            if (const GuestAddr pv = m.arg_ptr(2); pv && !MfAttributeStore::read_propvariant(m, pv, value)) return E_POINTER_HR;
            if (const GuestAddr pc = m.arg_ptr(3); pc && !MfAttributeStore::read_propvariant(m, pc, context)) return E_POINTER_HR;
            return place_marker(m, static_cast<u32>(m.arg(1)), value, context);
        }
        case 12: return flush(m);
        default: return E_NOTIMPL_HR;
    }
}

u64 MfStreamSinkBase::call_handler(u32 slot, Marshaler& m) {
    switch (slot) {
        case 3: return is_type_supported(m, m.arg_ptr(1), m.arg_ptr(2));
        case 4: {
            u32 n = 0;
            if (const u32 hr = type_count(n); failed(hr)) return hr;
            return m.write_u32(m.arg_ptr(1), n).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 5: {
            const GuestAddr out = m.arg_ptr(2);
            if (out == 0) return E_POINTER_HR;
            GuestAddr t = 0;
            if (const u32 hr = type_at(m, static_cast<u32>(m.arg(1)), t); failed(hr)) return hr;
            if (m.write_ptr(out, t).is_err()) {
                (void)m_rt.release(m, t);
                return E_POINTER_HR;
            }
            return S_OK_HR;
        }
        case 6: return set_type(m, m.arg_ptr(1));
        case 7: {
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_HR;
            GuestAddr t = 0;
            if (const u32 hr = current_type(m, t); failed(hr)) return hr;
            if (m.write_ptr(out, t).is_err()) {
                (void)m_rt.release(m, t);
                return E_POINTER_HR;
            }
            return S_OK_HR;
        }
        case 8: {
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_HR;
            MfGuid g{};
            if (const u32 hr = major_type(m, g); failed(hr)) return hr;
            return MfAttributeStore::write_guid(m, out, g) ? S_OK_HR : E_POINTER_HR;
        }
        default: return E_NOTIMPL_HR;
    }
}

u64 MfStreamSinkBase::call_clock_sink(u32 slot, Marshaler& m) {
    if (slot < 3 || slot > 7) return E_NOTIMPL_HR;
    // OnClockStart(MFTIME, LONGLONG), OnClockStop / Pause / Restart(MFTIME),
    // OnClockSetRate(MFTIME, float).
    const bool is64 = m.cpu_is_64bit();
    const mfx::Args a(m, slot == 3 ? "pqq" : "pq");
    const i64 sys = static_cast<i64>(a.q(1));
    const i64 offset = slot == 3 ? static_cast<i64>(a.q(2)) : 0;
    const float rate = slot == 7 ? m.arg_f32(is64 ? 2 : 3) : 1.0f;
    clock_event(m, static_cast<ClockNote>(slot), sys, offset, rate);
    return S_OK_HR;
}

} // namespace vitreo::winapi::mf
