// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mf/mf_sink_driver.hpp"

#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mf/mf_stream_sink_base.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_events.hpp"
#include "winapi/media/mfplat/mft_driver.hpp"

#include <vector>

namespace vitreo::winapi::inline mf {

namespace {

using namespace mfsession;

constexpr u32 S_OK_HR = 0;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_NOINTERFACE_HR = 0x80004002u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;

// mfidl.h / mfobjects.h slots. IMFMediaEventGenerator BeginGetEvent 4,
// EndGetEvent 5; IMFStreamSink GetIdentifier 8, GetMediaTypeHandler 9,
// ProcessSample 10, PlaceMarker 11, Flush 12; IMFMediaTypeHandler
// IsMediaTypeSupported 3, GetMediaTypeCount 4, GetMediaTypeByIndex 5,
// SetCurrentMediaType 6, GetCurrentMediaType 7; IMFMediaSink
// GetCharacteristics 3, GetStreamSinkCount 6, GetStreamSinkByIndex 7,
// SetPresentationClock 9, Shutdown 11; IMFMediaSinkPreroll NotifyPreroll 3;
// IMFGetService GetService 3; IMFMediaEvent GetType 33, GetStatus 35,
// GetValue 36.
constexpr u32 kBeginGetEvent = 4, kEndGetEvent = 5, kGetIdentifier = 8, kGetHandler = 9, kProcessSample = 10,
              kPlaceMarker = 11, kFlush = 12;
constexpr u32 kIsSupported = 3, kTypeCount = 4, kTypeAt = 5, kSetType = 6, kCurrentType = 7;
constexpr u32 kSinkChars = 3, kSinkCount = 6, kSinkAt = 7, kSinkSetClock = 9, kSinkShutdown = 11;
constexpr u32 kNotifyPreroll = 3, kGetService = 3, kEvGetType = 33, kEvGetStatus = 35, kEvGetValue = 36;

[[nodiscard]] bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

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

GuestAddr qi(MfRuntime& rt, Marshaler& m, GuestAddr obj, const MfGuid& iid, u32& hr) {
    Tmp t(rt, 24);
    hr = E_OUTOFMEMORY_HR;
    if (!t.at || !MfAttributeStore::write_guid(m, t.at, iid)) return 0;
    (void)m.write_ptr(t.at + 16, 0);
    hr = rt.query(m, obj, t.at, t.at + 16);
    if (failed(hr)) return 0;
    return static_cast<GuestAddr>(m.read_ptr(t.at + 16).value_or(0));
}

/// A PROPVARIANT for a guest call (owned by @p t); 0 for VT_EMPTY.
GuestAddr put_pv(MfRuntime& rt, Marshaler& m, GuestAddr at, const MfAttributeStore::Item& v) {
    for (u32 b = 0; b < 24; b += 4) (void)m.write_u32(at + b, 0);
    if (v.vt == kVtEmpty) return 0;
    if (failed(MfAttributeStore::write_propvariant(rt, m, at, v))) return 0;
    return at;
}

} // namespace

// ---------------------------------------------------------------------------
// MfStreamSinkDriver
// ---------------------------------------------------------------------------

std::shared_ptr<MfStreamSinkDriver> MfStreamSinkDriver::attach(MfPlatManager& mgr, Marshaler& m, GuestAddr ss,
                                                               u32& hr) {
    if (ss == 0) {
        hr = E_POINTER_HR;
        return nullptr;
    }
    mgr.runtime().add_ref(m, ss);
    auto d = std::make_shared<MfStreamSinkDriver>(mgr, ss);
    hr = d->init(m);
    if (failed(hr)) {
        d->detach(m);
        return nullptr;
    }
    return d;
}

u32 MfStreamSinkDriver::init(Marshaler& m) {
    MfRuntime& rt = m_mgr.runtime();
    m_host = rt.table.find_as<MfStreamSinkBase>(m_ss);
    if (m_host) {
        m_id = m_host->id();
        return m_host->is_shut_down() ? kMF_E_STREAMSINK_REMOVED : S_OK_HR;
    }
    Tmp t(rt, 8);
    if (!t.at) return E_OUTOFMEMORY_HR;
    (void)m.write_u32(t.at, 0);
    if (const u32 hr = vcall(rt, m, m_ss, kGetIdentifier, {t.at}); failed(hr)) return hr;
    m_id = m.read_u32(t.at).value_or(0);
    (void)m.write_ptr(t.at, 0);
    if (const u32 hr = vcall(rt, m, m_ss, kGetHandler, {t.at}); failed(hr)) return hr;
    m_handler = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    return m_handler ? S_OK_HR : E_POINTER_HR;
}

void MfStreamSinkDriver::set_listener(Marshaler& m, Sink s) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_detached) return;
        m_sink = std::move(s);
    }
    if (m_host) {
        if (auto* q = m_host->events()) {
            std::weak_ptr<MfStreamSinkDriver> weak = weak_from_this();
            q->set_host_listener(m, [weak](Marshaler& wm, GuestAddr ev) {
                if (auto self = weak.lock()) self->deliver(wm, ev);
            });
        }
        return;
    }
    (void)arm(m);
}

void MfStreamSinkDriver::deliver(Marshaler& m, GuestAddr ev) {
    Sink s;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_detached) return;
        s = m_sink;
    }
    if (!s || ev == 0) return;
    MfSinkEvent e;
    e.stream_id = m_id;
    e.event = ev;
    MfRuntime& rt = m_mgr.runtime();
    if (auto own = rt.table.find_as<MfMediaEventObject>(ev)) {
        e.type = own->type();
        e.status = own->status();
        e.value = own->value();
        s(m, e);
        return;
    }
    Tmp t(rt, 40);
    if (!t.at) return;
    (void)vcall(rt, m, ev, kEvGetType, {t.at});
    (void)vcall(rt, m, ev, kEvGetStatus, {t.at + 4});
    e.type = m.read_u32(t.at).value_or(0);
    e.status = m.read_u32(t.at + 4).value_or(0);
    for (u32 b = 0; b < 24; b += 4) (void)m.write_u32(t.at + 8 + b, 0);
    (void)vcall(rt, m, ev, kEvGetValue, {t.at + 8});
    (void)MfAttributeStore::read_propvariant(m, t.at + 8, e.value);
    s(m, e);
    // GetValue's copy is the caller's (PropVariantClear): an IUnknown holds
    // one reference, strings / GUIDs / blobs are CoTaskMem allocations.
    if (e.value.vt == kVtUnknown) (void)rt.release(m, e.value.punk);
    if (e.value.vt == kVtLpwstr || e.value.vt == kVtClsid)
        rt.task_free(static_cast<GuestAddr>(m.read_ptr(t.at + 16).value_or(0)));
    if (e.value.vt == kVtBlob)
        rt.task_free(static_cast<GuestAddr>(m.read_ptr(t.at + 8 + (m.cpu_is_64bit() ? 16 : 12)).value_or(0)));
}

u32 MfStreamSinkDriver::arm(Marshaler& m) {
    GuestAddr cb = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_detached) return kMF_E_SHUTDOWN;
        cb = m_callback;
    }
    if (!cb) {
        std::weak_ptr<MfStreamSinkDriver> weak = weak_from_this();
        cb = m_mgr.table().create(m,
                                  std::make_shared<MfHostCallbackObject>([weak](Marshaler& wm, GuestAddr r) {
                                      if (auto self = weak.lock()) self->on_invoke(wm, r);
                                  }),
                                  MfIface::AsyncCallback);
        if (!cb) return E_OUTOFMEMORY_HR;
        std::lock_guard<std::mutex> lock(m_mutex);
        m_callback = cb;
    }
    return vcall(m_mgr.runtime(), m, m_ss, kBeginGetEvent, {cb, 0});
}

void MfStreamSinkDriver::on_invoke(Marshaler& m, GuestAddr result) {
    MfRuntime& rt = m_mgr.runtime();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_detached) return;
    }
    Tmp t(rt, 8);
    if (!t.at) return;
    (void)m.write_ptr(t.at, 0);
    // A failed EndGetEvent (the sink shut down) ends the event loop.
    if (failed(vcall(rt, m, m_ss, kEndGetEvent, {result, t.at}))) return;
    const GuestAddr ev = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    deliver(m, ev);
    (void)rt.release(m, ev);
    (void)arm(m);
}

u32 MfStreamSinkDriver::handler_call(Marshaler& m, u32 slot, std::initializer_list<u64> rest) {
    return vcall(m_mgr.runtime(), m, m_handler, slot, rest);
}

u32 MfStreamSinkDriver::is_type_supported(Marshaler& m, GuestAddr type, GuestAddr* closest) {
    if (m_host) {
        Tmp t(m_mgr.runtime(), 8);
        const u32 hr = m_host->is_type_supported(m, type, closest ? t.at : 0);
        if (closest) *closest = t.at ? static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0)) : 0;
        return hr;
    }
    Tmp t(m_mgr.runtime(), 8);
    if (closest && t.at) (void)m.write_ptr(t.at, 0);
    const u32 hr = handler_call(m, kIsSupported, {type, closest ? t.at : 0});
    if (closest) *closest = t.at ? static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0)) : 0;
    return hr;
}

u32 MfStreamSinkDriver::type_count(Marshaler& m, u32& n) {
    if (m_host) return m_host->type_count(n);
    Tmp t(m_mgr.runtime(), 8);
    if (!t.at) return E_OUTOFMEMORY_HR;
    const u32 hr = handler_call(m, kTypeCount, {t.at});
    n = failed(hr) ? 0 : m.read_u32(t.at).value_or(0);
    return hr;
}

u32 MfStreamSinkDriver::type_at(Marshaler& m, u32 i, GuestAddr& type) {
    if (m_host) return m_host->type_at(m, i, type);
    Tmp t(m_mgr.runtime(), 8);
    if (!t.at) return E_OUTOFMEMORY_HR;
    (void)m.write_ptr(t.at, 0);
    const u32 hr = handler_call(m, kTypeAt, {i, t.at});
    type = failed(hr) ? 0 : static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    return hr;
}

u32 MfStreamSinkDriver::set_type(Marshaler& m, GuestAddr type) {
    if (m_host) return m_host->set_type(m, type);
    return handler_call(m, kSetType, {type});
}

u32 MfStreamSinkDriver::current_type(Marshaler& m, GuestAddr& type) {
    if (m_host) return m_host->current_type(m, type);
    Tmp t(m_mgr.runtime(), 8);
    if (!t.at) return E_OUTOFMEMORY_HR;
    (void)m.write_ptr(t.at, 0);
    const u32 hr = handler_call(m, kCurrentType, {t.at});
    type = failed(hr) ? 0 : static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    return hr;
}

u32 MfStreamSinkDriver::process_sample(Marshaler& m, GuestAddr sample) {
    if (m_host) return m_host->process_sample(m, sample);
    return vcall(m_mgr.runtime(), m, m_ss, kProcessSample, {sample});
}

u32 MfStreamSinkDriver::place_marker(Marshaler& m, u32 kind, const MfAttributeStore::Item& value,
                                     const MfAttributeStore::Item& context) {
    if (m_host) return m_host->place_marker(m, kind, value, context);
    MfRuntime& rt = m_mgr.runtime();
    Tmp t(rt, 48);
    if (!t.at) return E_OUTOFMEMORY_HR;
    const GuestAddr pv = put_pv(rt, m, t.at, value);
    const GuestAddr pc = put_pv(rt, m, t.at + 24, context);
    const u32 hr = vcall(rt, m, m_ss, kPlaceMarker, {kind, pv, pc});
    // The PROPVARIANTs were the caller's (PropVariantClear).
    if (value.vt == kVtUnknown) (void)rt.release(m, value.punk);
    if (context.vt == kVtUnknown) (void)rt.release(m, context.punk);
    return hr;
}

u32 MfStreamSinkDriver::flush(Marshaler& m) {
    if (m_host) return m_host->flush(m);
    return vcall(m_mgr.runtime(), m, m_ss, kFlush, {});
}

u32 MfStreamSinkDriver::get_service(Marshaler& m, const MfGuid& svc, const MfGuid& iid, GuestAddr out) {
    if (m_host) return m_host->get_service(m, svc, iid, out);
    MfRuntime& rt = m_mgr.runtime();
    u32 hr = 0;
    const GuestAddr gs = qi(rt, m, m_ss, IID_IMFGetService, hr);
    if (!gs) {
        if (out) (void)m.write_ptr(out, 0);
        return kMF_E_UNSUPPORTED_SERVICE;
    }
    Tmp t(rt, 32);
    hr = E_OUTOFMEMORY_HR;
    if (t.at && MfAttributeStore::write_guid(m, t.at, svc) && MfAttributeStore::write_guid(m, t.at + 16, iid))
        hr = vcall(rt, m, gs, kGetService, {t.at, t.at + 16, out});
    (void)rt.release(m, gs);
    return hr;
}

void MfStreamSinkDriver::detach(Marshaler& m) {
    GuestAddr cb = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_detached) return;
        m_detached = true;
        m_sink = nullptr;
        cb = m_callback;
        m_callback = 0;
    }
    MfRuntime& rt = m_mgr.runtime();
    if (m_host) {
        if (auto* q = m_host->events()) q->set_host_listener(m, {});
        m_host.reset();
    }
    if (cb) (void)m_mgr.table().release(m, cb);
    (void)rt.release(m, m_handler);
    (void)rt.release(m, m_ss);
    m_handler = 0;
    m_ss = 0;
}

// ---------------------------------------------------------------------------
// MfSinkDriver
// ---------------------------------------------------------------------------

std::shared_ptr<MfSinkDriver> MfSinkDriver::attach(MfPlatManager& mgr, Marshaler& m, GuestAddr sink, u32& hr) {
    if (sink == 0) {
        hr = E_POINTER_HR;
        return nullptr;
    }
    mgr.runtime().add_ref(m, sink);
    hr = S_OK_HR;
    return std::make_shared<MfSinkDriver>(mgr, sink);
}

u32 MfSinkDriver::characteristics(Marshaler& m, u32& out) {
    MfRuntime& rt = m_mgr.runtime();
    Tmp t(rt, 8);
    if (!t.at) return E_OUTOFMEMORY_HR;
    const u32 hr = vcall(rt, m, m_sink, kSinkChars, {t.at});
    out = failed(hr) ? 0 : m.read_u32(t.at).value_or(0);
    return hr;
}

u32 MfSinkDriver::stream_count(Marshaler& m, u32& out) {
    MfRuntime& rt = m_mgr.runtime();
    Tmp t(rt, 8);
    if (!t.at) return E_OUTOFMEMORY_HR;
    const u32 hr = vcall(rt, m, m_sink, kSinkCount, {t.at});
    out = failed(hr) ? 0 : m.read_u32(t.at).value_or(0);
    return hr;
}

u32 MfSinkDriver::stream_at(Marshaler& m, u32 i, GuestAddr& out) {
    MfRuntime& rt = m_mgr.runtime();
    Tmp t(rt, 8);
    if (!t.at) return E_OUTOFMEMORY_HR;
    (void)m.write_ptr(t.at, 0);
    const u32 hr = vcall(rt, m, m_sink, kSinkAt, {i, t.at});
    out = failed(hr) ? 0 : static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    return hr;
}

u32 MfSinkDriver::set_clock(Marshaler& m, GuestAddr clock) {
    return vcall(m_mgr.runtime(), m, m_sink, kSinkSetClock, {clock});
}

u32 MfSinkDriver::preroll(Marshaler& m, i64 start) {
    MfRuntime& rt = m_mgr.runtime();
    u32 hr = 0;
    const GuestAddr pr = qi(rt, m, m_sink, IID_IMFMediaSinkPreroll, hr);
    if (!pr) return E_NOINTERFACE_HR;
    if (m.cpu_is_64bit()) hr = vcall(rt, m, pr, kNotifyPreroll, {static_cast<u64>(start)});
    else hr = vcall(rt, m, pr, kNotifyPreroll, {static_cast<u64>(start) & 0xFFFFFFFFull, static_cast<u64>(start) >> 32});
    (void)rt.release(m, pr);
    return hr;
}

u32 MfSinkDriver::time_source(Marshaler& m, GuestAddr& ts) {
    u32 hr = 0;
    ts = qi(m_mgr.runtime(), m, m_sink, IID_IMFPresentationTimeSource, hr);
    return ts ? S_OK_HR : (failed(hr) ? hr : E_NOINTERFACE_HR);
}

u32 MfSinkDriver::shutdown(Marshaler& m) {
    return vcall(m_mgr.runtime(), m, m_sink, kSinkShutdown, {});
}

u32 MfSinkDriver::get_service(Marshaler& m, const MfGuid& svc, const MfGuid& iid, GuestAddr out) {
    MfRuntime& rt = m_mgr.runtime();
    u32 hr = 0;
    const GuestAddr gs = qi(rt, m, m_sink, IID_IMFGetService, hr);
    if (!gs) {
        if (out) (void)m.write_ptr(out, 0);
        return kMF_E_UNSUPPORTED_SERVICE;
    }
    Tmp t(rt, 32);
    hr = E_OUTOFMEMORY_HR;
    if (t.at && MfAttributeStore::write_guid(m, t.at, svc) && MfAttributeStore::write_guid(m, t.at + 16, iid))
        hr = vcall(rt, m, gs, kGetService, {t.at, t.at + 16, out});
    (void)rt.release(m, gs);
    return hr;
}

bool MfSinkDriver::set_listener(Marshaler& m, Listener f) {
    std::shared_ptr<MfEventQueueObject> q = m_events;
    if (!q && m_sink) {
        if (auto e = m_mgr.runtime().table.find(m_sink); e && e->object) q = e->object->host_event_queue();
    }
    if (!q) return false;
    m_events = f ? q : nullptr;
    if (f) q->set_host_listener(m, std::move(f));
    else q->set_host_listener(m, {});
    return true;
}

void MfSinkDriver::detach(Marshaler& m) {
    if (m_events) {
        m_events->set_host_listener(m, {});
        m_events.reset();
    }
    (void)m_mgr.runtime().release(m, m_sink);
    m_sink = 0;
}

} // namespace vitreo::winapi::mf
