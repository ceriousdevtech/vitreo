// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_events.hpp"

#include <chrono>
#include <vector>

namespace vitreo::winapi::inline mfplat {

namespace {
constexpr u32 S_OK_HR = 0;
constexpr u32 E_NOTIMPL_HR = 0x80004001u;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_FAIL_HR = 0x80004005u;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr u32 MF_S_MULTIPLE_BEGIN_HR = 0x000D36D8u;
constexpr u32 MF_E_MULTIPLE_SUBSCRIBERS_HR = 0xC00D36DAu;
constexpr u32 MF_E_NO_EVENTS_AVAILABLE_HR = 0xC00D3E80u;
constexpr u32 MF_E_SHUTDOWN_HR = 0xC00D3E85u;
constexpr u32 MF_EVENT_FLAG_NO_WAIT = 0x00000001u;  // mfobjects.h
} // namespace

// ---------------------------------------------------------------------------
// IMFMediaEvent
// ---------------------------------------------------------------------------

std::optional<MfIface> MfMediaEventObject::query(const MfGuid& iid) const {
    if (iid == MfObjectTable::iid(MfIface::MediaEvent) || iid == MfObjectTable::iid(MfIface::Attributes)) {
        return MfIface::MediaEvent;  // recorded "event QI IID_IMFAttributes -> 0"
    }
    return std::nullopt;
}

u64 MfMediaEventObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    if (slot < 33) return attrs.dispatch(slot, m);
    const GuestAddr out = m.arg_ptr(1);
    switch (slot) {
        case 33: // GetType(MediaEventType*)
            return m.write_u32(out, m_type).is_ok() ? S_OK_HR : E_POINTER_HR;
        case 34: // GetExtendedType(GUID*)
            return MfAttributeStore::write_guid(m, out, m_ext) ? S_OK_HR : E_POINTER_HR;
        case 35: // GetStatus(HRESULT*)
            return m.write_u32(out, m_status).is_ok() ? S_OK_HR : E_POINTER_HR;
        case 36: // GetValue(PROPVARIANT*): a copy the caller clears
            if (out == 0) return E_INVALIDARG_HR;  // recorded "GetValue(NULL) -> 80070057"
            return MfAttributeStore::write_propvariant(m_rt, m, out, m_value);
        default:
            return E_NOTIMPL_HR;
    }
}

void MfMediaEventObject::on_final_release(Marshaler& m) {
    if (m_value.vt == kVtUnknown) (void)m_rt.release(m, m_value.punk);
    m_value = {};
    MfAttributeObject::on_final_release(m);
}

// ---------------------------------------------------------------------------
// IMFMediaEventQueue
// ---------------------------------------------------------------------------

void MfEventQueueObject::dispatch_locked(Marshaler& m, std::unique_lock<std::mutex>& lock) {
    if (m_sub_cb == 0 || m_queue.empty() || m_shutdown) return;
    const GuestAddr event = m_queue.front();
    m_queue.pop_front();
    const GuestAddr cb = m_sub_cb, state = m_sub_state;
    m_sub_cb = m_sub_state = 0;
    lock.unlock();
    const GuestAddr result = m_events.async().new_result(m, 0, cb, state);
    (void)m_rt.release(m, cb);   // the result holds its own references now
    (void)m_rt.release(m, state);
    lock.lock();
    if (result == 0) {
        m_queue.push_front(event);
        return;
    }
    m_issued[result] = event;
    lock.unlock();
    // Learn "Media Event Generators": the callback is invoked from a work
    // queue thread (recorded thread=different, apartment MTA).
    (void)m_rt.table.add_ref(result);  // ours until EndGetEvent or release
    const u32 hr = m_events.queues().put_owned(m, MfWorkQueues::kStandard, 0, result);
    lock.lock();
    (void)hr;
}

u32 MfEventQueueObject::queue_event(Marshaler& m, GuestAddr event) {
    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_shutdown) return MF_E_SHUTDOWN_HR;  // recorded "after Shutdown QueueEvent"
    if (m_listener) {
        auto f = m_listener;
        m_rt.add_ref(m, event);
        lock.unlock();
        std::lock_guard<std::mutex> order(m_deliver_mutex);
        (*f)(m, event);
        (void)m_rt.release(m, event);
        return S_OK_HR;
    }
    m_rt.add_ref(m, event);  // QueueEvent(NULL) is S_OK and later yields a NULL event (recorded)
    m_queue.push_back(event);
    m_cv.notify_all();
    dispatch_locked(m, lock);
    return S_OK_HR;
}

void MfEventQueueObject::set_host_listener(Marshaler& m, HostListener f) {
    std::deque<GuestAddr> waiting;
    std::shared_ptr<HostListener> l;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!f) {
            m_listener.reset();
            return;
        }
        l = std::make_shared<HostListener>(std::move(f));
        m_listener = l;
        waiting.swap(m_queue);
    }
    std::lock_guard<std::mutex> order(m_deliver_mutex);
    for (GuestAddr e : waiting) {
        (*l)(m, e);
        (void)m_rt.release(m, e);
    }
}

u32 MfEventQueueObject::get_event(Marshaler& m, u32 flags, GuestAddr out) {
    std::unique_lock<std::mutex> lock(m_mutex);
    for (;;) {
        if (m_shutdown) return MF_E_SHUTDOWN_HR;
        if (m_sub_cb != 0) return MF_E_MULTIPLE_SUBSCRIBERS_HR;  // recorded while BeginGetEvent pending
        if (!m_queue.empty()) break;
        if (flags & MF_EVENT_FLAG_NO_WAIT) return MF_E_NO_EVENTS_AVAILABLE_HR;  // recorded: out untouched
        // Blocks this guest thread until an event or Shutdown (Learn).
        m_cv.wait_for(lock, std::chrono::milliseconds(100));
    }
    const GuestAddr event = m_queue.front();
    m_queue.pop_front();
    lock.unlock();
    if (out == 0 || m.write_ptr(out, event).is_err()) {
        (void)m_rt.release(m, event);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u32 MfEventQueueObject::begin_get_event(Marshaler& m, GuestAddr cb, GuestAddr state) {
    if (cb == 0) return E_POINTER_HR;
    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_shutdown) return MF_E_SHUTDOWN_HR;
    if (m_sub_cb != 0) {
        // Recorded: the same callback again is MF_S_MULTIPLE_BEGIN, another
        // MF_E_MULTIPLE_SUBSCRIBERS.
        return m_sub_cb == cb ? MF_S_MULTIPLE_BEGIN_HR : MF_E_MULTIPLE_SUBSCRIBERS_HR;
    }
    m_rt.add_ref(m, cb);
    m_rt.add_ref(m, state);
    m_sub_cb = cb;
    m_sub_state = state;
    dispatch_locked(m, lock);
    return S_OK_HR;
}

u32 MfEventQueueObject::end_get_event(Marshaler& m, GuestAddr result, GuestAddr out) {
    GuestAddr event = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return MF_E_SHUTDOWN_HR;
        auto it = m_issued.find(result);
        if (it == m_issued.end()) return E_FAIL_HR;  // recorded "EndGetEvent(foreign result) -> 80004005"
        event = it->second;
        m_issued.erase(it);
    }
    (void)m_rt.table.release(m, result);
    if (out == 0 || m.write_ptr(out, event).is_err()) {
        (void)m_rt.release(m, event);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u32 MfEventQueueObject::shutdown(Marshaler& m) {
    std::vector<GuestAddr> drop;
    std::map<GuestAddr, GuestAddr> issued;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return S_OK_HR;  // recorded "Shutdown twice -> 0"
        m_shutdown = true;
        m_listener.reset();
        drop.assign(m_queue.begin(), m_queue.end());
        m_queue.clear();
        // Recorded: a pending BeginGetEvent is dropped without Invoke.
        drop.push_back(m_sub_cb);
        drop.push_back(m_sub_state);
        m_sub_cb = m_sub_state = 0;
        issued.swap(m_issued);
        m_cv.notify_all();
    }
    for (GuestAddr p : drop) (void)m_rt.release(m, p);
    for (auto& [result, event] : issued) {
        (void)m_rt.table.release(m, result);
        (void)m_rt.release(m, event);
    }
    return S_OK_HR;
}

void MfEventQueueObject::on_final_release(Marshaler& m) { (void)shutdown(m); }

u64 MfEventQueueObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    const bool is64 = m.cpu_is_64bit();
    (void)is64;
    switch (slot) {
        case 3: return get_event(m, m.arg32(1), m.arg_ptr(2));          // GetEvent(DWORD, IMFMediaEvent**)
        case 4: return begin_get_event(m, m.arg_ptr(1), m.arg_ptr(2));  // BeginGetEvent(cb, state)
        case 5: return end_get_event(m, m.arg_ptr(1), m.arg_ptr(2));    // EndGetEvent(result, IMFMediaEvent**)
        case 6: return queue_event(m, m.arg_ptr(1));                    // QueueEvent(IMFMediaEvent*)
        case 7:   // QueueEventParamVar(met, REFGUID, HRESULT, const PROPVARIANT*)
        case 8: { // QueueEventParamUnk(met, REFGUID, HRESULT, IUnknown*)
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_shutdown) return MF_E_SHUTDOWN_HR;  // recorded
            }
            MfGuid ext{};
            if (const GuestAddr pg = m.arg_ptr(2); pg != 0 && !MfAttributeStore::read_guid(m, pg, ext)) return E_POINTER_HR;
            MfAttributeStore::Item value;
            if (slot == 7) {
                if (const GuestAddr pv = m.arg_ptr(4); pv != 0 && !MfAttributeStore::read_propvariant(m, pv, value)) {
                    return E_INVALIDARG_HR;
                }
            } else {
                value.vt = kVtUnknown;
                value.punk = m.arg_ptr(4);  // NULL allowed (recorded)
            }
            const GuestAddr ev = m_events.new_event(m, m.arg32(1), ext, m.arg32(3), value);
            if (ev == 0) return E_OUTOFMEMORY_HR;
            const u32 hr = queue_event(m, ev);
            (void)m_rt.table.release(m, ev);
            return hr;
        }
        case 9: return shutdown(m);
        default: return E_NOTIMPL_HR;
    }
}

// ---------------------------------------------------------------------------
// Factories
// ---------------------------------------------------------------------------

GuestAddr MfEvents::new_event(Marshaler& m, u32 type, const MfGuid& ext, u32 status,
                              const MfAttributeStore::Item& value) {
    if (value.vt == kVtUnknown) m_rt.add_ref(m, value.punk);  // recorded refcount 2 while held
    auto e = std::make_shared<MfMediaEventObject>(m_rt, type, ext, status, value);
    const GuestAddr cell = m_rt.table.create(m, e, MfIface::MediaEvent);
    if (cell == 0) e->on_final_release(m);
    return cell;
}

u32 MfEvents::create_event(Marshaler& m, u32 type, GuestAddr ext_guid, u32 status, GuestAddr pv, GuestAddr out) {
    if (out == 0) return E_POINTER_HR;  // recorded "MFCreateMediaEvent(NULL out) -> 80004003"
    MfGuid ext{};  // GUID_NULL when not given
    if (ext_guid != 0 && !MfAttributeStore::read_guid(m, ext_guid, ext)) return E_POINTER_HR;
    MfAttributeStore::Item value;  // NULL pvValue: VT_EMPTY (recorded)
    if (pv != 0 && !MfAttributeStore::read_propvariant(m, pv, value)) return E_INVALIDARG_HR;
    const GuestAddr cell = new_event(m, type, ext, status, value);
    if (cell == 0) {
        (void)m.write_ptr(out, 0);
        return E_OUTOFMEMORY_HR;
    }
    return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
}

u32 MfEvents::create_queue(Marshaler& m, GuestAddr out) {
    if (out == 0) return E_POINTER_HR;
    auto q = std::make_shared<MfEventQueueObject>(m_rt, *this);
    const GuestAddr cell = m_rt.table.create(m, q, MfIface::MediaEventQueue);
    if (cell == 0) {
        (void)m.write_ptr(out, 0);
        return E_OUTOFMEMORY_HR;
    }
    return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
}

u32 MfEvents::queue_event_param(Marshaler& m, GuestAddr queue, u32 type, const MfGuid& ext, u32 status,
                                const MfAttributeStore::Item& value) {
    auto q = m_rt.table.find_as<MfEventQueueObject>(queue);
    if (!q) return E_INVALIDARG_HR;
    const GuestAddr ev = new_event(m, type, ext, status, value);
    if (ev == 0) return E_OUTOFMEMORY_HR;
    const u32 hr = q->queue_event(m, ev);
    (void)m_rt.table.release(m, ev);
    return hr;
}

} // namespace vitreo::winapi::mfplat
