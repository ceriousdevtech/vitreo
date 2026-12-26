// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mft_driver.hpp"

#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"

#include <chrono>

namespace vitreo::winapi::inline mfplat {

using namespace mft;

namespace {

constexpr u32 S_OK_HR = 0;
constexpr u32 E_NOTIMPL_HR = 0x80004001u;
constexpr u32 E_NOINTERFACE_HR = 0x80004002u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr u32 MF_E_NOTACCEPTING_HR = 0xC00D36B5u;
constexpr u32 MF_E_SHUTDOWN_HR = 0xC00D3E85u;
constexpr u32 MF_E_TRANSFORM_NEED_MORE_INPUT_HR = 0xC00D6D72u;
/// HRESULT_FROM_WIN32(ERROR_TIMEOUT).
constexpr u32 HR_TIMEOUT = 0x800705B4u;

// IMFTransform (mftransform.h), IMFMediaEventGenerator / IMFMediaEvent /
// IMFShutdown / IMFAttributes (mfobjects.h, mfidl.h) slots.
constexpr u32 kGetAttributes = 8, kProcessMessage = 23, kProcessInput = 24, kProcessOutput = 25;
constexpr u32 kBeginGetEvent = 4, kEndGetEvent = 5;
constexpr u32 kEventGetType = 33, kEventGetStatus = 35;
constexpr u32 kShutdown = 3;
constexpr u32 kSetUINT32 = 21;

bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

/// Guest task memory for a call's IID / key and out-parameters.
class Scratch {
public:
    Scratch(MfRuntime& rt, u32 bytes) : m_rt(rt), m_at(rt.task_alloc(bytes)) {}
    ~Scratch() { m_rt.task_free(m_at); }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
    [[nodiscard]] GuestAddr at(u32 off = 0) const { return m_at == 0 ? 0 : m_at + off; }
    [[nodiscard]] bool ok() const { return m_at != 0; }

private:
    MfRuntime& m_rt;
    GuestAddr m_at;
};

GuestAddr query_iface(MfRuntime& rt, Marshaler& m, GuestAddr obj, const MfGuid& iid) {
    Scratch s(rt, 24);
    if (!s.ok() || !MfAttributeStore::write_guid(m, s.at(), iid) || m.write_ptr(s.at(16), 0).is_err()) return 0;
    if (failed(rt.query(m, obj, s.at(), s.at(16)))) return 0;
    auto p = m.read_ptr(s.at(16));
    return p.is_ok() ? static_cast<GuestAddr>(p.value()) : 0;
}

} // namespace

// ---------------------------------------------------------------------------
// The host callback
// ---------------------------------------------------------------------------

std::optional<MfIface> MfHostCallbackObject::query(const MfGuid& iid) const {
    if (iid == IID_IMFAsyncCallback) return MfIface::AsyncCallback;
    return std::nullopt;
}

u64 MfHostCallbackObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    switch (slot) {
        case 3: return E_NOTIMPL_HR;  // GetParameters: default queue and flags (Learn)
        case 4:                       // Invoke(IMFAsyncResult*)
            if (m_on_invoke) m_on_invoke(m, m.arg_ptr(1));
            return S_OK_HR;
        default: return E_NOTIMPL_HR;
    }
}

// ---------------------------------------------------------------------------
// MftDriver
// ---------------------------------------------------------------------------

std::shared_ptr<MftDriver> MftDriver::attach(MfRuntime& rt, Marshaler& m, GuestAddr transform, u32& hr) {
    hr = S_OK_HR;
    if (transform == 0) {
        hr = 0x80004003u;  // E_POINTER
        return nullptr;
    }
    std::shared_ptr<MftDriver> d(new MftDriver(rt));
    rt.add_ref(m, transform);
    d->m_transform = transform;

    // Learn "Asynchronous MFTs": GetAttributes holds MF_TRANSFORM_ASYNC = TRUE;
    // the client unlocks with MF_TRANSFORM_ASYNC_UNLOCK = TRUE on that store.
    {
        Scratch s(rt, 24);
        if (!s.ok()) {
            hr = E_OUTOFMEMORY_HR;
            (void)rt.release(m, transform);
            return nullptr;
        }
        (void)m.write_ptr(s.at(), 0);
        const u64 args[2] = {transform, s.at()};
        const u32 ga = rt.call(m, transform, kGetAttributes, args, 2);
        const GuestAddr store = static_cast<GuestAddr>(m.read_ptr(s.at()).value_or(0));
        if (!failed(ga) && store != 0) {
            u32 rhr = S_OK_HR;
            auto items = MfAttributeStore::read_any(rt, m, store, rhr);
            if (items) {
                for (const auto& it : *items) {
                    if (it.key == MF_TRANSFORM_ASYNC && it.vt == kVtUi4 && it.u32v != 0) d->m_async = true;
                }
            }
            if (d->m_async) {
                if (auto own = rt.table.find_as<MfAttributeObject>(store)) {
                    own->attrs.set_u32(m, MF_TRANSFORM_ASYNC_UNLOCK, 1);
                } else if (MfAttributeStore::write_guid(m, s.at(8), MF_TRANSFORM_ASYNC_UNLOCK)) {
                    const u64 set[3] = {store, s.at(8), 1};
                    (void)rt.call(m, store, kSetUINT32, set, 3);
                }
            }
            (void)rt.release(m, store);
        }
    }
    if (d->m_async) {
        d->m_generator = query_iface(rt, m, transform, IID_IMFMediaEventGenerator);
        d->m_shutdown_iface = query_iface(rt, m, transform, IID_IMFShutdown);
        if (d->m_generator == 0 || d->m_shutdown_iface == 0) {
            if (d->m_generator) (void)rt.release(m, d->m_generator);
            if (d->m_shutdown_iface) (void)rt.release(m, d->m_shutdown_iface);
            (void)rt.release(m, transform);
            d->m_generator = d->m_shutdown_iface = d->m_transform = 0;
            d->m_shut = true;
            hr = E_NOINTERFACE_HR;
            return nullptr;
        }
        std::weak_ptr<MftDriver> weak = d;
        auto cb = std::make_shared<MfHostCallbackObject>([weak](Marshaler& mm, GuestAddr result) {
            // A callback that outlives its driver does nothing (and never re-arms).
            if (auto self = weak.lock()) self->on_invoke(mm, result);
        });
        d->m_callback = rt.table.create(m, cb, MfIface::AsyncCallback);
        if (d->m_callback == 0) {
            d->shutdown(m);
            hr = E_OUTOFMEMORY_HR;
            return nullptr;
        }
    }
    return d;
}

MftDriver::~MftDriver() = default;

void MftDriver::set_listener(std::function<void(const MftDriverEvent&)> f) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_listener = std::move(f);
}

void MftDriver::set_listener(std::function<void(Marshaler&, const MftDriverEvent&)> f) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_listener_m = std::move(f);
}

/// Ends one in-flight guest call (begun by ++m_in_flight under m_mutex) on
/// every return path, or earlier with end().
class MftDriver::CallScope {
public:
    CallScope(MftDriver& d, Marshaler& m) : m_d(d), m_m(m) {}
    ~CallScope() { end(); }
    CallScope(const CallScope&) = delete;
    CallScope& operator=(const CallScope&) = delete;
    void end() {
        if (!m_active) return;
        m_active = false;
        m_d.leave(m_m);
    }

private:
    MftDriver& m_d;
    Marshaler& m_m;
    bool m_active{true};
};

void MftDriver::release_held(Marshaler& m, const Held& h) {
    if (h.generator != 0) (void)m_rt.release(m, h.generator);
    if (h.shutdown_iface != 0) (void)m_rt.release(m, h.shutdown_iface);
    if (h.transform != 0) (void)m_rt.release(m, h.transform);
    if (h.callback != 0) (void)m_rt.table.release(m, h.callback);
}

void MftDriver::leave(Marshaler& m) {
    Held h;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (--m_in_flight != 0 || !m_retire_pending) return;
        m_retire_pending = false;
        h = m_retired;
        m_retired = Held{};
    }
    release_held(m, h);
}

u32 MftDriver::process_message(Marshaler& m, u32 type, u64 param) {
    GuestAddr t;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shut) return MF_E_SHUTDOWN_HR;
        t = m_transform;
        ++m_in_flight;
    }
    CallScope scope(*this, m);
    // ULONG_PTR: 32 bits for an x86 MFT.
    const u64 args[3] = {t, type, m.cpu_is_64bit() ? param : (param & 0xFFFFFFFFu)};
    return m_rt.call(m, t, kProcessMessage, args, 3);
}

u32 MftDriver::set_d3d_manager(Marshaler& m, GuestAddr manager) {
    return process_message(m, kMftMessageSetD3DManager, manager);
}

u32 MftDriver::notify_end_streaming(Marshaler& m) { return process_message(m, kMftMessageNotifyEndStreaming, 0); }

u32 MftDriver::arm(Marshaler& m) {
    GuestAddr gen, cb;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shut || m_error) return MF_E_SHUTDOWN_HR;
        gen = m_generator;
        cb = m_callback;
        ++m_in_flight;
    }
    CallScope scope(*this, m);
    const u64 args[3] = {gen, cb, 0};
    return m_rt.call(m, gen, kBeginGetEvent, args, 3);
}

u32 MftDriver::start(Marshaler& m) {
    const u32 hr = begin_streaming(m);
    if (failed(hr)) return hr;
    return start_of_stream(m);
}

u32 MftDriver::begin_streaming(Marshaler& m) { return process_message(m, kMftMessageNotifyBeginStreaming, 0); }

u32 MftDriver::start_of_stream(Marshaler& m) {
    const u32 hr = process_message(m, kMftMessageNotifyStartOfStream, 0);
    if (failed(hr) || !m_async) return hr;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_armed) return hr;
        m_armed = true;
    }
    return arm(m);
}

u32 MftDriver::flush_only(Marshaler& m) {
    const u32 hr = process_message(m, kMftMessageCommandFlush, 0);
    if (failed(hr)) return hr;
    std::lock_guard<std::mutex> lock(m_mutex);
    m_input_credits.clear();
    m_output_credits = 0;
    return hr;
}

void MftDriver::on_invoke(Marshaler& m, GuestAddr result) {
    GuestAddr gen;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shut) return;
        gen = m_generator;
        ++m_in_flight;
    }
    // EndGetEvent, the event's reads and its Release are one in-flight call:
    // a concurrent shutdown() leaves the generator for leave() to release.
    CallScope scope(*this, m);
    Scratch s(m_rt, 16);
    if (!s.ok()) return;
    (void)m.write_ptr(s.at(), 0);
    const u64 end[3] = {gen, result, s.at()};
    const u32 ehr = m_rt.call(m, gen, kEndGetEvent, end, 3);
    MftDriverEvent ev;
    bool deliver = true;
    if (failed(ehr)) {
        if (ehr == MF_E_SHUTDOWN_HR) return;  // the queue is gone: nothing to re-arm
        ev.kind = MftDriverEvent::Error;
        ev.status = ehr;
    } else {
        const GuestAddr event = static_cast<GuestAddr>(m.read_ptr(s.at()).value_or(0));
        u32 type = 0, status = S_OK_HR;
        if (event != 0) {
            (void)m.write_u32(s.at(8), 0);
            const u64 gt[2] = {event, s.at(8)};
            if (!failed(m_rt.call(m, event, kEventGetType, gt, 2))) type = m.read_u32(s.at(8)).value_or(0);
            const u64 gs[2] = {event, s.at(8)};
            if (!failed(m_rt.call(m, event, kEventGetStatus, gs, 2))) status = m.read_u32(s.at(8)).value_or(0);
            u32 rhr = S_OK_HR;
            if (auto items = MfAttributeStore::read_any(m_rt, m, event, rhr)) {
                for (const auto& it : *items) {
                    if (it.key == MF_EVENT_MFT_INPUT_STREAM_ID && it.vt == kVtUi4) ev.stream_id = it.u32v;
                    if (it.key == MF_EVENT_MFT_CONTEXT && it.vt == kVtUi8) ev.context = it.u64v;
                }
            }
        }
        ev.status = status;
        if (failed(status)) ev.kind = MftDriverEvent::Error;
        else if (type == kMETransformNeedInput) ev.kind = MftDriverEvent::NeedInput;
        else if (type == kMETransformHaveOutput) ev.kind = MftDriverEvent::HaveOutput;
        else if (type == kMETransformDrainComplete) ev.kind = MftDriverEvent::DrainComplete;
        else if (type == kMETransformMarker) ev.kind = MftDriverEvent::Marker;
        else if (type == kMETransformInputStreamStateChanged) ev.kind = MftDriverEvent::InputStreamStateChanged;
        else deliver = false;  // another event of the generator: not a transform event
        if (event != 0) (void)m_rt.release(m, event);
    }
    std::function<void(const MftDriverEvent&)> listener;
    std::function<void(Marshaler&, const MftDriverEvent&)> listener_m;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (deliver) {
            switch (ev.kind) {
                case MftDriverEvent::NeedInput: ++m_input_credits[ev.stream_id]; break;
                case MftDriverEvent::HaveOutput: ++m_output_credits; break;
                case MftDriverEvent::DrainComplete: m_drain_complete = true; break;
                case MftDriverEvent::Error: m_error = true; break;
                default: break;
            }
            ++m_events;
        }
        listener = m_listener;
        listener_m = m_listener_m;
        m_cv.notify_all();
    }
    scope.end();
    // A failed event stops the stream (no re-arm); anything else re-arms
    // unless the driver or the queue has shut down.
    if (ev.kind != MftDriverEvent::Error) (void)arm(m);
    if (deliver && listener) listener(ev);
    if (deliver && listener_m) listener_m(m, ev);
}

u32 MftDriver::process_input(Marshaler& m, u32 stream_id, GuestAddr sample) {
    GuestAddr t;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shut) return MF_E_SHUTDOWN_HR;
        t = m_transform;
        if (m_async) {
            // Learn: one ProcessInput per METransformNeedInput.
            auto it = m_input_credits.find(stream_id);
            if (it == m_input_credits.end() || it->second == 0) return MF_E_NOTACCEPTING_HR;
            --it->second;
        }
        ++m_in_flight;
    }
    CallScope scope(*this, m);
    const u64 args[4] = {t, stream_id, sample, 0};
    const u32 hr = m_rt.call(m, t, kProcessInput, args, 4);
    if (m_async && failed(hr)) {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_input_credits[stream_id];  // the request was not consumed
    }
    return hr;
}

u32 MftDriver::process_output(Marshaler& m, u32 flags, u32 count, GuestAddr buffers, GuestAddr status) {
    GuestAddr t;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shut) return MF_E_SHUTDOWN_HR;
        t = m_transform;
        if (m_async) {
            // Learn: one ProcessOutput per METransformHaveOutput.
            if (m_output_credits == 0) return MF_E_TRANSFORM_NEED_MORE_INPUT_HR;
            --m_output_credits;
        }
        ++m_in_flight;
    }
    CallScope scope(*this, m);
    const u64 args[5] = {t, flags, count, buffers, status};
    return m_rt.call(m, t, kProcessOutput, args, 5);
}

u32 MftDriver::drain(Marshaler& m, u32 timeout_ms) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_drain_complete = false;
    }
    const u32 hr = process_message(m, kMftMessageCommandDrain, 0);
    if (failed(hr) || !m_async) return hr;
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        const bool done = m_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                                        [&] { return m_drain_complete || m_shut || m_error; });
        if (m_shut) return MF_E_SHUTDOWN_HR;
        if (!done || !m_drain_complete) return HR_TIMEOUT;
        m_drain_complete = false;
        // Learn: no METransformNeedInput after a drain until the next
        // MFT_MESSAGE_NOTIFY_START_OF_STREAM.
        m_input_credits.clear();
    }
    return process_message(m, kMftMessageNotifyStartOfStream, 0);
}

u32 MftDriver::flush(Marshaler& m) {
    const u32 hr = process_message(m, kMftMessageCommandFlush, 0);
    if (failed(hr)) return hr;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_input_credits.clear();
        m_output_credits = 0;
    }
    return process_message(m, kMftMessageNotifyStartOfStream, 0);
}

u32 MftDriver::marker(Marshaler& m, u64 context) { return process_message(m, kMftMessageCommandMarker, context); }

u32 MftDriver::end_of_stream(Marshaler& m, u32 stream_id) {
    const u32 hr = process_message(m, kMftMessageNotifyEndOfStream, stream_id);
    std::lock_guard<std::mutex> lock(m_mutex);
    m_input_credits.erase(stream_id);  // Learn: the pending NeedInput count is reset
    return hr;
}

bool MftDriver::wait_for_work(u32 timeout_ms) {
    std::unique_lock<std::mutex> lock(m_mutex);
    const auto pending = [&] {
        if (m_output_credits != 0 || m_events != m_events_consumed || m_shut) return true;
        for (const auto& [s, c] : m_input_credits) if (c != 0) return true;
        return false;
    };
    const bool any = m_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), pending);
    m_events_consumed = m_events;
    return any && !m_shut;
}

u32 MftDriver::input_credits(u32 stream_id) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_input_credits.find(stream_id);
    return it == m_input_credits.end() ? 0 : it->second;
}

u32 MftDriver::output_credits() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_output_credits;
}

u64 MftDriver::events_seen() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_events;
}

void MftDriver::shutdown(Marshaler& m) {
    Held h;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shut && m_transform == 0) return;
        m_shut = true;
        h = Held{m_transform, m_generator, m_shutdown_iface, m_callback};
        m_transform = m_generator = m_shutdown_iface = m_callback = 0;
        m_cv.notify_all();
    }
    // Learn: IMFShutdown::Shutdown shuts the MFT's event queue; a pending
    // BeginGetEvent is then dropped by the queue. Nothing here waits on the
    // guest: the driver still holds every interface while it calls.
    if (h.shutdown_iface != 0) {
        const u64 args[1] = {h.shutdown_iface};
        (void)m_rt.call(m, h.shutdown_iface, kShutdown, args, 1);
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_in_flight != 0) {
            // A guest call on another thread (or below this one) still uses
            // them: the last one out releases them (leave()).
            m_retired = h;
            m_retire_pending = true;
            return;
        }
    }
    release_held(m, h);
}

} // namespace vitreo::winapi::mfplat
