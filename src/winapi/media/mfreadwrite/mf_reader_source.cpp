// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfreadwrite/mf_reader_source.hpp"

#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_events.hpp"
#include "winapi/media/mfplat/mft_driver.hpp"
#include "winapi/media/mfsrc/mf_media_source.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"

#include <cstring>

namespace vitreo::winapi::inline mfreadwrite {

namespace {
constexpr u32 kInvalidRequest = mfsrc::kMfEInvalidRequest;
constexpr u32 kShutdown = mfsrc::kMfEShutdown;
constexpr u32 E_OUTOFMEMORY_ = 0x8007000Eu;
bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

// IMFMediaEventGenerator BeginGetEvent 4, EndGetEvent 5; IMFMediaSource
// GetCharacteristics 7, CreatePresentationDescriptor 8, Start 9, Stop 10,
// Shutdown 12; IMFMediaStream GetStreamDescriptor 8, RequestSample 9;
// IMFMediaEvent GetType 33, GetStatus 35, GetValue 36; IMFStreamDescriptor
// GetStreamIdentifier 33; IMFPresentationDescriptor Clone 37 (mfidl.h,
// mfobjects.h).
constexpr u32 kBeginGetEvent = 4, kEndGetEvent = 5, kGetCharacteristics = 7, kCreatePd = 8, kStart = 9, kStop = 10,
              kPause = 11, kShutdownSlot = 12, kGetStreamDescriptor = 8, kRequestSample = 9, kEvGetType = 33, kEvGetStatus = 35,
              kEvGetValue = 36, kSdGetId = 33, kPdClone = 37;

u32 vcall(MfRuntime& rt, Marshaler& m, GuestAddr obj, u32 slot, std::initializer_list<u64> rest) {
    std::vector<u64> a{obj};
    a.insert(a.end(), rest.begin(), rest.end());
    return rt.call(m, obj, slot, a.data(), a.size());
}

/// Guest scratch for out parameters.
struct Tmp {
    MfRuntime& rt;
    GuestAddr at;
    Tmp(MfRuntime& r, u32 n) : rt(r), at(r.task_alloc(n)) {}
    ~Tmp() { rt.task_free(at); }
};

GuestAddr qi(MfRuntime& rt, Marshaler& m, GuestAddr obj, const MfGuid& iid) {
    Tmp t(rt, 24);
    if (!t.at || !MfAttributeStore::write_guid(m, t.at, iid)) return 0;
    (void)m.write_ptr(t.at + 16, 0);
    if (failed(rt.query(m, obj, t.at, t.at + 16))) return 0;
    return static_cast<GuestAddr>(m.read_ptr(t.at + 16).value_or(0));
}
}  // namespace

std::shared_ptr<HostReaderSource> HostReaderSource::make(MfPlatManager& mgr, Marshaler& m,
                                                         std::shared_ptr<MfMediaSourceObject> src, GuestAddr cell) {
    mgr.runtime().add_ref(m, cell);
    auto h = std::make_shared<HostReaderSource>(mgr, std::move(src), cell);
    h->attach_listener(m);
    return h;
}

void HostReaderSource::attach_listener(Marshaler& m) {
    std::weak_ptr<HostReaderSource> weak = weak_from_this();
    if (MfEventQueueObject* q = m_src->events()) {
        q->set_host_listener(m, [weak](Marshaler& wm, GuestAddr ev) {
            if (auto self = weak.lock()) self->on_source_event(wm, ev);
        });
    }
}

void HostReaderSource::on_source_event(Marshaler& m, GuestAddr event) {
    auto ev = m_mgr.table().find_as<MfMediaEventObject>(event);
    if (!ev) return;
    MfReaderSourceEvent e;
    e.type = ev->type();
    e.status = ev->status();
    e.event = event;
    if (e.type == mfsrc::kMeNewStream || e.type == mfsrc::kMeUpdatedStream) {
        const GuestAddr cell = ev->value().vt == kVtUnknown ? ev->value().punk : 0;
        auto st = m_mgr.table().find_as<MfMediaStreamObject>(cell);
        if (!st) return;
        e.sd_id = st->sd_id();
        e.stream = cell;
        GuestAddr old = 0;
        bool fresh = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_detached) return;
            StreamRef& r = m_streams[e.sd_id];
            if (r.stream != st) {
                old = r.cell;
                r.stream = st;
                r.cell = cell;
                fresh = true;
            }
        }
        if (fresh) {
            (void)m_mgr.table().add_ref(cell);
            if (old) (void)m_mgr.table().release(m, old);
            std::weak_ptr<HostReaderSource> weak = weak_from_this();
            const u32 id = e.sd_id;
            // Set here, on the serial queue, before the source queues the
            // stream's MEStreamStarted (recorded order: MENewStream first).
            if (MfEventQueueObject* q = st->events()) {
                q->set_host_listener(m, [weak, id](Marshaler& wm, GuestAddr sev) {
                    if (auto self = weak.lock()) self->on_stream_event(wm, id, sev);
                });
            }
        }
    }
    deliver(m, e);
}

void HostReaderSource::on_stream_event(Marshaler& m, u32 sd_id, GuestAddr event) {
    auto ev = m_mgr.table().find_as<MfMediaEventObject>(event);
    if (!ev) return;
    MfReaderSourceEvent e;
    e.type = ev->type();
    e.status = ev->status();
    e.sd_id = sd_id;
    e.stream_event = true;
    if (e.type == mfsrc::kMeMediaSample && ev->value().vt == kVtUnknown) e.sample = ev->value().punk;
    deliver(m, e);
}

u32 HostReaderSource::characteristics(Marshaler&, u32& out) { return m_src->characteristics(out); }

u32 HostReaderSource::presentation_descriptor(Marshaler& m, GuestAddr& pd) {
    return m_src->create_presentation_descriptor(m, pd);
}

u32 HostReaderSource::start(Marshaler& m, GuestAddr pd, const MfAttributeStore::Item& at) {
    return m_src->start(m, pd, MfGuid{}, at);
}

u32 HostReaderSource::stop(Marshaler& m) { return m_src->stop(m); }

u32 HostReaderSource::pause(Marshaler& m) { return m_src->pause(m); }

u32 HostReaderSource::shutdown(Marshaler& m) { return m_src->shutdown(m); }

u32 HostReaderSource::request_sample(Marshaler& m, u32 sd_id, GuestAddr token) {
    std::shared_ptr<MfMediaStreamObject> st;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_streams.find(sd_id);
        if (it == m_streams.end() || m_detached) return kInvalidRequest;
        st = it->second.stream;
    }
    return st->request_sample(m, token);
}

void HostReaderSource::detach(Marshaler& m) {
    drop_sink();
    std::map<u32, StreamRef> streams;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_detached) return;
        m_detached = true;
        streams.swap(m_streams);
    }
    if (MfEventQueueObject* q = m_src->events()) q->set_host_listener(m, nullptr);
    for (auto& [id, r] : streams) {
        if (MfEventQueueObject* q = r.stream->events()) q->set_host_listener(m, nullptr);
        (void)m_mgr.table().release(m, r.cell);
    }
    (void)m_mgr.runtime().release(m, m_cell);
    m_cell = 0;
}

// ---------------------------------------------------------------- GuestReaderSource

std::shared_ptr<GuestReaderSource> GuestReaderSource::make(MfPlatManager& mgr, Marshaler& m, GuestAddr source, u32& hr) {
    mgr.runtime().add_ref(m, source);
    auto g = std::make_shared<GuestReaderSource>(mgr, source);
    hr = g->init(m);
    if (failed(hr)) {
        g->detach(m);
        return nullptr;
    }
    return g;
}

u32 GuestReaderSource::init(Marshaler& m) {
    MfRuntime& rt = m_mgr.runtime();
    // The recorded order ("R3 normal call during create: ..."); the results of
    // the optional interfaces are not needed beyond the query.
    for (const MfGuid& iid : {mfsrc::kIidIMFMediaSourceEx, mfsrc::kIidIMFAttributes}) {
        const GuestAddr p = qi(rt, m, m_source, iid);
        if (p) (void)rt.release(m, p);
    }
    Tmp t(rt, 8);
    if (!t.at) return E_OUTOFMEMORY_;
    (void)m.write_ptr(t.at, 0);
    const u32 hr = vcall(rt, m, m_source, kCreatePd, {t.at});
    if (failed(hr)) return hr;
    m_pd = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    for (const MfGuid& iid : {mfsrc::kIidIMFMediaSource2, mfsrc::kIidIMFRealTimeClient, mfsrc::kIidIMFRealTimeClientEx}) {
        const GuestAddr p = qi(rt, m, m_source, iid);
        if (p) (void)rt.release(m, p);
    }
    // The token RequestSample carries ("requests_with_token=25"): any IUnknown
    // the reader owns (Learn IMFMediaStream::RequestSample).
    m_token = m_mgr.table().create(m, std::make_shared<MfHostCallbackObject>(nullptr), MfIface::AsyncCallback);
    return arm(m, m_source, kSourceId);
}

u32 GuestReaderSource::arm(Marshaler& m, GuestAddr generator, u32 stream_id) {
    GuestAddr cb = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_detached) return kShutdown;
        cb = stream_id == kSourceId ? m_source_callback : m_streams[stream_id].callback;
    }
    if (!cb) {
        std::weak_ptr<GuestReaderSource> weak = weak_from_this();
        cb = m_mgr.table().create(m,
                                  std::make_shared<MfHostCallbackObject>([weak, generator, stream_id](Marshaler& wm, GuestAddr r) {
                                      if (auto self = weak.lock()) self->on_invoke(wm, generator, stream_id, r);
                                  }),
                                  MfIface::AsyncCallback);
        if (!cb) return E_OUTOFMEMORY_;
        std::lock_guard<std::mutex> lock(m_mutex);
        if (stream_id == kSourceId) m_source_callback = cb;
        else m_streams[stream_id].callback = cb;
    }
    return vcall(m_mgr.runtime(), m, generator, kBeginGetEvent, {cb, 0});
}

void GuestReaderSource::on_invoke(Marshaler& m, GuestAddr generator, u32 stream_id, GuestAddr result) {
    MfRuntime& rt = m_mgr.runtime();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_detached) return;
    }
    Tmp t(rt, 48);
    if (!t.at) return;
    (void)m.write_ptr(t.at, 0);
    if (failed(vcall(rt, m, generator, kEndGetEvent, {result, t.at}))) return;
    const GuestAddr ev = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    if (!ev) return;
    MfReaderSourceEvent e;
    (void)vcall(rt, m, ev, kEvGetType, {t.at + 8});
    (void)vcall(rt, m, ev, kEvGetStatus, {t.at + 12});
    e.type = m.read_u32(t.at + 8).value_or(0);
    e.status = m.read_u32(t.at + 12).value_or(0);
    for (u32 b = 0; b < 24; b += 4) (void)m.write_u32(t.at + 16 + b, 0);
    (void)vcall(rt, m, ev, kEvGetValue, {t.at + 16});
    MfAttributeStore::Item value;
    (void)MfAttributeStore::read_propvariant(m, t.at + 16, value);
    const GuestAddr punk = value.vt == kVtUnknown ? value.punk : 0;  // GetValue's reference
    e.stream_event = stream_id != kSourceId;
    if (!e.stream_event) e.event = ev;
    e.sd_id = e.stream_event ? stream_id : 0;
    bool rearm = true;
    if (!e.stream_event && (e.type == mfsrc::kMeNewStream || e.type == mfsrc::kMeUpdatedStream) && punk) {
        // The stream's descriptor gives its id; its events are taken next
        // ("R3 normal call while reading: stream GetStreamDescriptor",
        // "stream BeginGetEvent").
        GuestAddr sd = 0;
        (void)m.write_ptr(t.at + 40, 0);
        if (!failed(vcall(rt, m, punk, kGetStreamDescriptor, {t.at + 40})))
            sd = static_cast<GuestAddr>(m.read_ptr(t.at + 40).value_or(0));
        u32 id = 0;
        if (sd) {
            (void)vcall(rt, m, sd, kSdGetId, {t.at + 8});
            id = m.read_u32(t.at + 8).value_or(0);
            (void)rt.release(m, sd);
        }
        e.sd_id = id;
        e.stream = punk;
        bool fresh = false;
        GuestAddr old = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            StreamRef& r = m_streams[id];
            if (r.stream != punk) {
                old = r.stream;
                r.stream = punk;
                rt.add_ref(m, punk);
                fresh = true;
            }
        }
        if (old) (void)rt.release(m, old);
        if (fresh) (void)arm(m, punk, id);
    }
    if (punk && e.type == mfsrc::kMeMediaSample) e.sample = punk;
    deliver(m, e);
    if (punk) (void)rt.release(m, punk);
    (void)rt.release(m, ev);
    // A source's MEError ends its events; everything else is followed by the
    // next BeginGetEvent (Learn "Media Event Generators").
    if (e.type == mfsrc::kMeError) rearm = false;
    if (rearm) (void)arm(m, generator, stream_id);
}

u32 GuestReaderSource::characteristics(Marshaler& m, u32& out) {
    Tmp t(m_mgr.runtime(), 8);
    if (!t.at) return E_OUTOFMEMORY_;
    const u32 hr = vcall(m_mgr.runtime(), m, m_source, kGetCharacteristics, {t.at});
    out = m.read_u32(t.at).value_or(0);
    return hr;
}

u32 GuestReaderSource::presentation_descriptor(Marshaler& m, GuestAddr& pd) {
    pd = 0;
    MfRuntime& rt = m_mgr.runtime();
    if (!m_pd) return kShutdown;
    if (!m_pd_handed) {
        // The reader's own read of the streams uses the descriptor made at
        // creation (one CreatePresentationDescriptor call, recorded).
        m_pd_handed = true;
        rt.add_ref(m, m_pd);
        pd = m_pd;
        return 0;
    }
    // Start gets a clone (recorded "Start(GUID_NULL,VT_I8,pd=other)").
    Tmp t(rt, 8);
    if (!t.at) return E_OUTOFMEMORY_;
    (void)m.write_ptr(t.at, 0);
    const u32 hr = vcall(rt, m, m_pd, kPdClone, {t.at});
    if (failed(hr)) return hr;
    pd = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    return hr;
}

u32 GuestReaderSource::start(Marshaler& m, GuestAddr pd, const MfAttributeStore::Item& at) {
    MfRuntime& rt = m_mgr.runtime();
    Tmp t(rt, 48);
    if (!t.at) return E_OUTOFMEMORY_;
    (void)MfAttributeStore::write_guid(m, t.at, MfGuid{});
    for (u32 b = 0; b < 24; b += 4) (void)m.write_u32(t.at + 16 + b, 0);
    (void)m.write_u16(t.at + 16, at.vt);
    if (at.vt == kVtI8) {
        u64 v = 0;
        std::memcpy(&v, at.raw.data(), 8);
        (void)m.write_u64(t.at + 24, v);
    }
    return vcall(rt, m, m_source, kStart, {pd, t.at, t.at + 16});
}

u32 GuestReaderSource::start_format(Marshaler& m, GuestAddr pd, const MfGuid& format, const MfAttributeStore::Item& at) {
    if (format == MfGuid{}) return start(m, pd, at);
    MfRuntime& rt = m_mgr.runtime();
    Tmp t(rt, 48);
    if (!t.at) return E_OUTOFMEMORY_;
    (void)MfAttributeStore::write_guid(m, t.at, format);
    for (u32 b = 0; b < 24; b += 4) (void)m.write_u32(t.at + 16 + b, 0);
    // The PROPVARIANT as the caller gave it (a segment offset is VT_UNKNOWN).
    const u32 w = MfAttributeStore::write_propvariant(rt, m, t.at + 16, at);
    if (failed(w)) return w;
    const u32 hr = vcall(rt, m, m_source, kStart, {pd, t.at, t.at + 16});
    if (at.vt == kVtUnknown && at.punk) (void)rt.release(m, at.punk);  // write_propvariant's reference
    return hr;
}

u32 GuestReaderSource::stop(Marshaler& m) { return vcall(m_mgr.runtime(), m, m_source, kStop, {}); }

u32 GuestReaderSource::pause(Marshaler& m) { return vcall(m_mgr.runtime(), m, m_source, kPause, {}); }

u32 GuestReaderSource::shutdown(Marshaler& m) { return vcall(m_mgr.runtime(), m, m_source, kShutdownSlot, {}); }

u32 GuestReaderSource::request_sample(Marshaler& m, u32 sd_id, GuestAddr token) {
    (void)token;
    GuestAddr st = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_streams.find(sd_id);
        if (m_detached) return kShutdown;
        if (it == m_streams.end() || !it->second.stream) return kInvalidRequest;
        st = it->second.stream;
        m_mgr.runtime().add_ref(m, st);
    }
    const u32 hr = vcall(m_mgr.runtime(), m, st, kRequestSample, {m_token});
    (void)m_mgr.runtime().release(m, st);
    return hr;
}

void GuestReaderSource::detach(Marshaler& m) {
    drop_sink();
    std::map<u32, StreamRef> streams;
    GuestAddr scb = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_detached) return;
        m_detached = true;
        streams.swap(m_streams);
        scb = m_source_callback;
        m_source_callback = 0;
    }
    MfRuntime& rt = m_mgr.runtime();
    for (auto& [id, r] : streams) {
        if (r.stream) (void)rt.release(m, r.stream);
        if (r.callback) (void)m_mgr.table().release(m, r.callback);
    }
    if (scb) (void)m_mgr.table().release(m, scb);
    if (m_token) (void)m_mgr.table().release(m, m_token);
    if (m_pd) (void)rt.release(m, m_pd);
    m_token = m_pd = 0;
    (void)rt.release(m, m_source);
    m_source = 0;
}

}  // namespace vitreo::winapi::mfreadwrite
