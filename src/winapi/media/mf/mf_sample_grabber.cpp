// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mf/mf_sample_grabber.hpp"

#include "winapi/media/mf/mf_clock.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_events.hpp"
#include "winapi/media/mfplat/mf_export_args.hpp"

#include <cfloat>
#include <cstring>
#include <vector>

namespace vitreo::winapi::inline mf {

namespace {

using namespace mfsession;

constexpr u32 S_OK_HR = 0;
constexpr u32 E_NOTIMPL_HR = 0x80004001u;
constexpr u32 E_NOINTERFACE_HR = 0x80004002u;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr u32 kFixedStreams = 0x1;  // MEDIASINK_FIXED_STREAMS (mfidl.h)

// IMFSampleGrabberSinkCallback (mfidl.h): IMFClockStateSink 3-7,
// OnSetPresentationClock 8, OnProcessSample 9, OnShutdown 10;
// ...Callback2 OnProcessSampleEx 11. IMFSample GetSampleFlags 33,
// GetSampleDuration 37, ConvertToContiguousBuffer 41; IMFMediaBuffer Lock 3,
// Unlock 4; IMFPresentationClock AddClockStateSink 11, RemoveClockStateSink 12.
constexpr u32 kOnSetClock = 8, kOnProcessSample = 9, kOnShutdown = 10, kOnProcessSampleEx = 11;
constexpr u32 kGetSampleFlags = 33, kGetSampleDuration = 37, kToContiguous = 41, kLock = 3, kUnlock = 4;
constexpr u32 kAddClockStateSink = 11, kRemoveClockStateSink = 12;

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
    if (is64) {
        a.push_back(static_cast<u64>(v));
        return;
    }
    a.push_back(static_cast<u64>(v) & 0xFFFFFFFFull);
    a.push_back(static_cast<u64>(v) >> 32);
}

u32 float_bits(float f) {
    u32 b = 0;
    std::memcpy(&b, &f, 4);
    return b;
}

GuestAddr query_iface(MfRuntime& rt, Marshaler& m, GuestAddr punk, const MfGuid& iid) {
    if (punk == 0) return 0;
    Tmp t(rt, 24);
    if (!t.at || !MfAttributeStore::write_guid(m, t.at, iid)) return 0;
    (void)m.write_ptr(t.at + 16, 0);
    if (failed(rt.query(m, punk, t.at, t.at + 16))) return 0;
    return static_cast<GuestAddr>(m.read_ptr(t.at + 16).value_or(0));
}

/// The activate MFCreateSampleGrabberSinkActivate returns.
class MfSampleGrabberActivateObject final : public MfAttributeObject {
public:
    static constexpr MfKind kKind = MfKind::Activate;
    MfSampleGrabberActivateObject(MfPlatManager& mgr, GuestAddr type, GuestAddr callback)
        : MfAttributeObject(mgr.runtime()), m_mgr(mgr), m_type(type), m_callback(callback) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfAttributeObject::is_kind(k); }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override {
        // Recorded "grabber activate QI yes: IMFAttributes,IPersistStream,
        // IMFActivate" (IPersistStream: plan open rows).
        if (iid == MfObjectTable::iid(MfIface::Activate)) return MfIface::Activate;
        return MfAttributeObject::query(iid);
    }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override {
        if (slot < 33) return MfAttributeObject::call(iface, slot, m);
        switch (slot) {
            case 33: return activate(m, m.arg_ptr(1), m.arg_ptr(2));
            case 34: return shutdown_object(m);
            case 35: return E_NOTIMPL_HR;  // recorded "DetachObject -> 80004001"
            default: return E_NOTIMPL_HR;
        }
    }
    void on_final_release(Marshaler& m) override {
        GuestAddr sink = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            sink = m_sink;
            m_sink = 0;
        }
        (void)m_rt.release(m, sink);
        (void)m_rt.release(m, m_type);
        (void)m_rt.release(m, m_callback);
        m_type = m_callback = 0;
        MfAttributeObject::on_final_release(m);
    }

protected:
    [[nodiscard]] MfIface attribute_cell() const override { return MfIface::Activate; }

private:
    u32 activate(Marshaler& m, GuestAddr riid, GuestAddr out) {
        if (out == 0 || riid == 0) return E_POINTER_HR;
        (void)m.write_ptr(out, 0);
        GuestAddr sink = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            // Recorded "ActivateObject after ShutdownObject -> c00d3e85".
            if (m_shut) return kMF_E_SHUTDOWN;
            sink = m_sink;
        }
        if (sink == 0) {
            const bool ignore = attrs.get_u32(MF_SAMPLEGRABBERSINK_IGNORE_CLOCK).value_or(0) != 0;
            const i64 offset = static_cast<i64>(attrs.get_u64(MF_SAMPLEGRABBERSINK_SAMPLE_TIME_OFFSET).value_or(0));
            auto obj = std::make_shared<MfSampleGrabberSinkObject>(m_mgr);
            const GuestAddr cell = m_rt.table.create(m, obj, MfIface::MediaSink);
            if (cell == 0) return E_OUTOFMEMORY_HR;
            if (const u32 hr = obj->init(m, cell, m_type, m_callback, ignore, offset); failed(hr)) {
                (void)m_rt.table.release(m, cell);
                return hr;
            }
            GuestAddr extra = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_shut || m_sink != 0) extra = cell;  // shut down or another activation won meanwhile
                else m_sink = cell;
                sink = m_shut ? 0 : m_sink;
                if (sink) m_rt.add_ref(m, sink);
            }
            if (extra) (void)m_rt.table.release(m, extra);
            if (!sink) return kMF_E_SHUTDOWN;
        } else {
            m_rt.add_ref(m, sink);
        }
        const u32 hr = m_rt.query(m, sink, riid, out);
        (void)m_rt.release(m, sink);
        return hr;
    }
    u32 shutdown_object(Marshaler& m) {
        GuestAddr sink = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_shut = true;
            sink = m_sink;
            m_sink = 0;
        }
        // Recorded "activate ShutdownObject order: none" and "sink
        // GetCharacteristics after activate ShutdownObject -> 00000000": the
        // sink is released, not shut down.
        (void)m_rt.release(m, sink);
        return S_OK_HR;
    }

    MfPlatManager& m_mgr;
    GuestAddr m_type;      ///< one reference
    GuestAddr m_callback;  ///< one reference
    std::mutex m_mutex;
    GuestAddr m_sink{0};   ///< one reference
    bool m_shut{false};
};

} // namespace

// ---------------------------------------------------------------------------
// Stream sink
// ---------------------------------------------------------------------------

void MfSampleGrabberStreamSink::wait_inline_idle() {
    std::unique_lock<std::mutex> lock(m_cb_mutex);
    m_cb_cv.wait(lock, [this] { return m_inline == 0; });
}

void MfSampleGrabberStreamSink::on_clock(Marshaler& m, ClockNote note, i64 system, i64 offset, float rate) {
    if (m_callback == 0) return;
    const bool is64 = m.cpu_is_64bit();
    // Recorded "Restart order: g.OnClockStart(>0,CURRENT)" (the clock's
    // OnClockRestart reaches the callback as OnClockStart(CURRENT); M0
    // "restarts=0").
    if (note == ClockNote::Restart) {
        note = ClockNote::Start;
        offset = static_cast<i64>(kPRESENTATION_CURRENT_POSITION);
    }
    std::vector<u64> a;
    push64(a, is64, system);
    if (note == ClockNote::Start) push64(a, is64, offset);
    if (note == ClockNote::Rate) a.push_back(float_bits(rate));
    // Recorded "Start order: g.OnClockStart(>0,0)" and the other OnClock*
    // rows; the callback's result is ignored.
    (void)vcall(m_rt, m, m_callback, static_cast<u32>(note), a);
}

void MfSampleGrabberStreamSink::on_sample(Marshaler& m, GuestAddr sample, i64 time) {
    if (m_callback == 0) return;
    const bool inline_cb = m_policy.render_inline;
    if (inline_cb) {
        std::lock_guard<std::mutex> lock(m_cb_mutex);
        ++m_inline;
    }
    Tmp t(m_rt, 64);
    if (t.at) {
        const bool is64 = m.cpu_is_64bit();
        MfGuid major{};
        (void)major_type(m, major);
        (void)MfAttributeStore::write_guid(m, t.at, major);
        (void)m.write_u32(t.at + 16, 0);
        (void)vcall(m_rt, m, sample, kGetSampleFlags, {t.at + 16});
        const u32 flags = m.read_u32(t.at + 16).value_or(0);
        (void)m.write_u64(t.at + 24, 0);
        const i64 duration =
            failed(vcall(m_rt, m, sample, kGetSampleDuration, {t.at + 24})) ? 0 : static_cast<i64>(m.read_u64(t.at + 24).value_or(0));
        // The contiguous bytes, valid for the call (recorded "two buffers
        // order: ...,3528": one call with the total size).
        (void)m.write_ptr(t.at + 32, 0);
        GuestAddr buf = 0, bytes = 0;
        u32 size = 0;
        if (!failed(vcall(m_rt, m, sample, kToContiguous, {t.at + 32}))) {
            buf = static_cast<GuestAddr>(m.read_ptr(t.at + 32).value_or(0));
            (void)m.write_ptr(t.at + 40, 0);
            (void)m.write_u32(t.at + 48, 0);
            if (buf && !failed(vcall(m_rt, m, buf, kLock, {t.at + 40, 0, t.at + 48}))) {
                bytes = static_cast<GuestAddr>(m.read_ptr(t.at + 40).value_or(0));
                size = m.read_u32(t.at + 48).value_or(0);
            } else if (buf) {
                (void)m_rt.release(m, buf);
                buf = 0;
            }
        }
        GuestAddr attrs = 0;
        if (m_v2) {
            // Recorded "Callback2 attributes: other", "probe attribute copied:
            // yes", "attribute count 1": a copy of the sample's attributes.
            auto copy = std::make_shared<MfAttributeObject>(m_rt);
            attrs = m_rt.table.create(m, copy, MfIface::Attributes);
            u32 hr = S_OK_HR;
            if (attrs) {
                if (auto items = MfAttributeStore::read_any(m_rt, m, sample, hr)) copy->attrs.assign(m, *items);
            }
        }
        std::vector<u64> a{t.at, flags};
        push64(a, is64, time);
        push64(a, is64, duration);
        a.push_back(bytes);
        a.push_back(size);
        if (m_v2) a.push_back(attrs);
        (void)vcall(m_rt, m, m_callback, m_v2 ? kOnProcessSampleEx : kOnProcessSample, a);
        if (attrs) (void)m_rt.table.release(m, attrs);
        if (buf) {
            if (bytes) (void)vcall(m_rt, m, buf, kUnlock, {});
            (void)m_rt.release(m, buf);
        }
    }
    if (inline_cb) {
        std::lock_guard<std::mutex> lock(m_cb_mutex);
        --m_inline;
        m_cb_cv.notify_all();
    }
}

// ---------------------------------------------------------------------------
// Media sink
// ---------------------------------------------------------------------------

MfSampleGrabberSinkObject::MfSampleGrabberSinkObject(MfPlatManager& mgr) : m_mgr(mgr), m_rt(mgr.runtime()) {}

std::optional<MfIface> MfSampleGrabberSinkObject::query(const MfGuid& iid) const {
    // Recorded "grabber sink QI yes: IMFMediaSink,IMFMediaEventGenerator,
    // IMFClockStateSink,IMFGetService,IMFRateSupport,IMarshal" (IMarshal:
    // answers_marshal).
    if (iid == IID_IMFMediaSink) return MfIface::MediaSink;
    if (iid == IID_IMFMediaEventGenerator) return MfIface::MediaEventGenerator;
    if (iid == IID_IMFClockStateSink) return MfIface::ClockStateSink;
    if (iid == IID_IMFGetService) return MfIface::GetService;
    if (iid == IID_IMFRateSupport) return MfIface::RateSupport;
    return std::nullopt;
}

u32 MfSampleGrabberSinkObject::init(Marshaler& m, GuestAddr self_cell, GuestAddr type, GuestAddr callback,
                                    bool ignore_clock, i64 offset) {
    m_self = self_cell;
    m_inline = ignore_clock;
    m_rt.add_ref(m, callback);
    m_callback = callback;
    const bool v2 = [&] {
        const GuestAddr c2 = query_iface(m_rt, m, callback, IID_IMFSampleGrabberSinkCallback2);
        if (!c2) return false;
        (void)m_rt.release(m, c2);
        return true;
    }();
    MfStreamSinkBase::Policy p;
    p.abort_markers_on_flush = false;  // recorded "after Flush events: none"
    p.drop_unless_running = true;      // recorded "clock stopped order: none"
    p.render_inline = ignore_clock;    // recorded "IGNORE_CLOCK callback thread: the ProcessSample caller"
    p.render_lead = offset;            // recorded "offset 0.9 s sample delivered within 400 ms: yes"
    m_stream = std::make_shared<MfSampleGrabberStreamSink>(m_mgr, p, callback, v2);
    m_stream_cell = m_rt.table.create(m, m_stream, MfIface::StreamSink);
    if (m_stream_cell == 0) return E_OUTOFMEMORY_HR;
    if (const u32 hr = m_stream->init(m, self_cell, type, {}); failed(hr)) return hr;
    Tmp t(m_rt, 8);
    if (!t.at) return E_OUTOFMEMORY_HR;
    if (const u32 hr = m_mgr.events().create_queue(m, t.at); failed(hr)) return hr;
    m_queue_cell = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    m_queue = m_rt.table.find_as<MfEventQueueObject>(m_queue_cell);
    return m_queue ? S_OK_HR : E_OUTOFMEMORY_HR;
}

bool MfSampleGrabberSinkObject::is_shut_down() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_shutdown;
}

void MfSampleGrabberSinkObject::notify_clock_set(Marshaler& m, GuestAddr clock) {
    if (m_callback) (void)vcall(m_rt, m, m_callback, kOnSetClock, {clock});
}

void MfSampleGrabberSinkObject::clock_sink_add(Marshaler& m, GuestAddr clock, bool add) {
    if (!clock) return;
    GuestAddr ss = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_state_sink == 0 && add) {
            auto self = m_rt.table.find(m_self);
            if (self) m_state_sink = m_rt.table.cell_for(m, self->object, MfIface::ClockStateSink);
        }
        ss = m_state_sink;
        if (!add) m_state_sink = 0;
    }
    if (!ss) return;
    if (auto own = m_rt.table.find_as<MfPresentationClockObject>(clock)) {
        (void)(add ? own->host_add_sink(m, ss) : own->host_remove_sink(m, ss));
    } else {
        (void)vcall(m_rt, m, clock, add ? kAddClockStateSink : kRemoveClockStateSink, {ss});
    }
    // m_state_sink is this object's own cell (cell_for adds no reference);
    // the clock took and drops its own.
}

u32 MfSampleGrabberSinkObject::set_clock(Marshaler& m, GuestAddr clock) {
    GuestAddr old = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_SHUTDOWN;
        old = m_clock;
        m_clock = clock;
        if (clock) m_rt.add_ref(m, clock);
    }
    clock_sink_add(m, old, false);
    (void)m_rt.release(m, old);
    m_stream->set_clock(m, clock);
    // Recorded "SetPresentationClock order: g.OnSetPresentationClock(clock)",
    // "SetPresentationClock(NULL) order: g.OnSetPresentationClock(NULL)";
    // the callback hears of the clock before its state (mf_m6_session_probe
    // "two t2 video grabber order: OnSetPresentationClock(clock),
    // OnClockStart(8345904),..." for a running clock).
    notify_clock_set(m, clock);
    clock_sink_add(m, clock, true);
    return S_OK_HR;
}

u32 MfSampleGrabberSinkObject::shutdown(Marshaler& m) {
    GuestAddr clock = 0, cb = 0, stream_cell = 0, queue_cell = 0;
    std::shared_ptr<MfEventQueueObject> queue;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_SHUTDOWN;  // recorded "sink Shutdown twice -> c00d3e85"
        m_shutdown = true;
        clock = m_clock;
        m_clock = 0;
        cb = m_callback;
        stream_cell = m_stream_cell;
        queue = m_queue;
        queue_cell = m_queue_cell;
        m_stream_cell = m_queue_cell = 0;
    }
    if (clock) {
        clock_sink_add(m, clock, false);
        m_stream->set_clock(m, 0);
        // Recorded "IGNORE_CLOCK blocking order: ...,Shutdown.call(),
        // g.OnSetPresentationClock(NULL),g.return(),g.OnShutdown()".
        notify_clock_set(m, 0);
        (void)m_rt.release(m, clock);
    }
    // IGNORE_CLOCK: OnShutdown after the running callback returns; with the
    // clock Windows does not wait ("clock blocking order: ...,g.OnShutdown(),
    // Shutdown.return(),g.return()").
    if (m_inline) m_stream->wait_inline_idle();
    if (cb) (void)vcall(m_rt, m, cb, kOnShutdown, {});
    m_stream->shutdown(m);
    if (queue) (void)queue->shutdown(m);
    (void)m_rt.release(m, queue_cell);
    (void)m_rt.table.release(m, stream_cell);
    return S_OK_HR;
}

void MfSampleGrabberSinkObject::on_final_release(Marshaler& m) {
    // The last reference without Shutdown does the same work (no guest call
    // after the cells are gone), then drops the callback.
    (void)shutdown(m);
    (void)m_rt.release(m, m_callback);
    m_callback = 0;
}

u64 MfSampleGrabberSinkObject::call(MfIface iface, u32 slot, Marshaler& m) {
    switch (iface) {
        case MfIface::MediaSink: return call_sink(slot, m);
        case MfIface::RateSupport: return call_rate(slot, m);
        case MfIface::MediaEventGenerator: {
            std::shared_ptr<MfEventQueueObject> q;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_shutdown) return kMF_E_SHUTDOWN;
                q = m_queue;
            }
            if (slot < 3 || slot > 6 || !q) return E_NOTIMPL_HR;
            return q->call(MfIface::MediaEventQueue, slot == 6 ? 7 : slot, m);
        }
        case MfIface::ClockStateSink: {
            if (is_shut_down()) return kMF_E_SHUTDOWN;
            // Forwarded to the stream sink, whose state the clock drives.
            return m_stream->call(MfIface::ClockStateSink, slot, m);
        }
        case MfIface::GetService: {
            if (slot != 3) return E_NOTIMPL_HR;
            const GuestAddr out = m.arg_ptr(3);
            MfGuid svc{}, iid{};
            if (!MfAttributeStore::read_guid(m, m.arg_ptr(1), svc) || !MfAttributeStore::read_guid(m, m.arg_ptr(2), iid))
                return E_POINTER_HR;
            if (out) (void)m.write_ptr(out, 0);
            // Recorded "grabber sink MFGetService(MF_RATE_CONTROL_SERVICE):
            // 80004002=[...] 00000000=[IMFRateSupport]", every other service
            // "c00d36ba all".
            if (svc != MF_RATE_CONTROL_SERVICE) return kMF_E_UNSUPPORTED_SERVICE;
            if (iid != IID_IMFRateSupport) return E_NOINTERFACE_HR;
            if (out == 0) return E_POINTER_HR;
            auto self = m_rt.table.find(m.arg_ptr(0));
            if (!self) return E_POINTER_HR;
            const GuestAddr cell = m_rt.table.cell_for(m, self->object, MfIface::RateSupport);
            if (cell == 0) return E_OUTOFMEMORY_HR;
            // IMFGetService::GetService hands out a reference (Learn).
            m_rt.add_ref(m, cell);
            return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        default: return E_NOTIMPL_HR;
    }
}

u64 MfSampleGrabberSinkObject::call_rate(u32 slot, Marshaler& m) {
    // Recorded: every rate in both directions, thinned or not; slowest 0,
    // fastest +-FLT_MAX, nearest the rate itself; NULL out faults.
    switch (slot) {
        case 3:
        case 4: {  // GetSlowestRate / GetFastestRate(MFRATE_DIRECTION, BOOL, float*)
            const GuestAddr out = m.arg_ptr(3);
            const bool reverse = static_cast<u32>(m.arg(1)) == 1;  // MFRATE_REVERSE
            const float v = slot == 3 ? 0.0f : (reverse ? -FLT_MAX : FLT_MAX);
            if (m.write_u32(out, float_bits(v)).is_err()) {
                (void)m.raise_access_violation(true, out);  // recorded "GetSlowestRate(NULL): exception c0000005"
                return E_POINTER_HR;
            }
            return S_OK_HR;
        }
        case 5: {  // IsRateSupported(BOOL, float, float*)
            const float rate = m.arg_f32(2);
            const GuestAddr out = m.arg_ptr(3);
            if (out) (void)m.write_u32(out, float_bits(rate));
            return S_OK_HR;
        }
        default: return E_NOTIMPL_HR;
    }
}

u64 MfSampleGrabberSinkObject::call_sink(u32 slot, Marshaler& m) {
    if (slot == 11) return shutdown(m);
    if (is_shut_down()) return kMF_E_SHUTDOWN;  // recorded "sink GetCharacteristics after Shutdown -> c00d3e85"
    switch (slot) {
        case 3:  // GetCharacteristics(DWORD*)
            return m.write_u32(m.arg_ptr(1), kFixedStreams).is_ok() ? S_OK_HR : E_POINTER_HR;
        case 4:  // AddStreamSink(DWORD, IMFMediaType*, IMFStreamSink**)
        case 5:  // RemoveStreamSink(DWORD)
            return kMF_E_STREAMSINKS_FIXED;
        case 6:  // GetStreamSinkCount(DWORD*)
            return m.write_u32(m.arg_ptr(1), 1).is_ok() ? S_OK_HR : E_POINTER_HR;
        case 7:    // GetStreamSinkByIndex(DWORD, IMFStreamSink**)
        case 8: {  // GetStreamSinkById(DWORD, IMFStreamSink**)
            const u32 i = static_cast<u32>(m.arg(1));
            const GuestAddr out = m.arg_ptr(2);
            if (out == 0) return E_POINTER_HR;
            // Recorded "GetStreamSinkByIndex(1) -> c00d36bf", "GetStreamSinkById(1) -> c00d36b3".
            if (i != 0) return slot == 7 ? kMF_E_INVALIDINDEX : kMF_E_INVALIDSTREAMNUMBER;
            GuestAddr cell = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                cell = m_stream_cell;
                if (cell) m_rt.add_ref(m, cell);
            }
            return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 9: return set_clock(m, m.arg_ptr(1));
        case 10: {  // GetPresentationClock(IMFPresentationClock**)
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_HR;  // recorded "GetPresentationClock before set -> 80004003"
            GuestAddr c = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                c = m_clock;
                if (c) m_rt.add_ref(m, c);
            }
            if (c == 0) return kMF_E_NO_CLOCK;  // recorded "GetPresentationClock(&) before set -> c00d36d7"
            return m.write_ptr(out, c).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        default: return E_NOTIMPL_HR;
    }
}

u32 mf_create_sample_grabber_sink_activate(MfPlatManager& mgr, Marshaler& m, GuestAddr type, GuestAddr callback,
                                           GuestAddr out) {
    // Recorded "MFCreateSampleGrabberSinkActivate(NULL type / callback / out) -> 80004003".
    if (type == 0 || callback == 0 || out == 0) return E_POINTER_HR;
    MfRuntime& rt = mgr.runtime();
    rt.add_ref(m, type);
    rt.add_ref(m, callback);
    auto a = std::make_shared<MfSampleGrabberActivateObject>(mgr, type, callback);
    const GuestAddr cell = rt.table.create(m, a, MfIface::Activate);
    if (cell == 0) {
        (void)rt.release(m, type);
        (void)rt.release(m, callback);
        return E_OUTOFMEMORY_HR;
    }
    if (m.write_ptr(out, cell).is_err()) {
        (void)rt.table.release(m, cell);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

} // namespace vitreo::winapi::mf
