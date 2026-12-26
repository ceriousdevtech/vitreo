// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_source_reader.cpp
/// @brief IMFSourceReader / IMFSourceReaderEx. See the header for the
/// contract sources and the threading model; each rule Learn leaves open
/// cites its recorded row (tests/oracle_data/mf_reader_probe and
/// mf_m5_source_probe).

#include "winapi/media/mfreadwrite/mf_source_reader.hpp"

#include "winapi/media/mfplat/mf_descriptors.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_media_type_convert.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mf_work_queues.hpp"
#include "winapi/media/mfplat/mft_driver.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"
#include "winapi/media/mft/mft_constants.hpp"

#include <chrono>
#include <cstring>

namespace vitreo::winapi::inline mfreadwrite {

namespace {

using Item = MfAttributeStore::Item;
using Items = std::vector<Item>;
namespace g = mfguid;
namespace s = mfsrc;

constexpr u32 S_OK_ = 0;
constexpr u32 E_INVALIDARG_ = 0x80070057u;
constexpr u32 E_POINTER_ = 0x80004003u;
constexpr u32 E_NOINTERFACE_ = 0x80004002u;
constexpr u32 E_NOTIMPL_ = 0x80004001u;
constexpr u32 E_OUTOFMEMORY_ = 0x8007000Eu;
constexpr u32 kInvalidStream = s::kMfEInvalidStreamNumber;
constexpr u32 kInvalidRequest = s::kMfEInvalidRequest;
constexpr u32 kNotAccepting = s::kMfENotAccepting;
constexpr u32 kAttributeNotFound = s::kMfEAttributeNotFound;
constexpr u32 kInvalidPosition = 0xC00D36E5u;  // MF_E_INVALID_POSITION (mferror.h)
constexpr u32 kInvalidIndex = 0xC00D36BFu;     // MF_E_INVALIDINDEX
constexpr u32 kUnsupportedService = s::kMfEUnsupportedService;
constexpr u32 kShutdown = s::kMfEShutdown;

constexpr u32 kAnyStream = s::kReaderAnyStream;  // == ALL_STREAMS
constexpr u32 kFirstVideo = s::kReaderFirstVideoStream;
constexpr u32 kFirstAudio = s::kReaderFirstAudioStream;
constexpr u32 kMediaSource = s::kReaderMediaSource;

// IMFSourceReaderCallback (mfreadwrite.h): OnReadSample 3, OnFlush 4,
// OnEvent 5; IMFSourceReaderCallback2: OnTransformChange 6, OnStreamError 7.
constexpr u32 kOnReadSample = 3, kOnFlush = 4, kOnTransformChange = 6;
// IMFPresentationDescriptor SelectStream 35, DeselectStream 36; IMFGetService 3.
constexpr u32 kSelectStream = 35, kDeselectStream = 36, kGetService = 3;

bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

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

Items items_of(MfRuntime& rt, Marshaler& m, GuestAddr obj) {
    u32 hr = 0;
    auto it = MfAttributeStore::read_any(rt, m, obj, hr);
    return it ? *it : Items{};
}

/// QueryInterface for @p iid; the interface (one reference) or 0.
GuestAddr qi(MfRuntime& rt, Marshaler& m, GuestAddr obj, const MfGuid& iid) {
    Scratch sc(rt, 24);
    if (!sc.ok() || !MfAttributeStore::write_guid(m, sc.at(), iid)) return 0;
    (void)m.write_ptr(sc.at(16), 0);
    if (failed(rt.query(m, obj, sc.at(), sc.at(16)))) return 0;
    return static_cast<GuestAddr>(m.read_ptr(sc.at(16)).value_or(0));
}

Item item_i8(i64 v) {
    Item it;
    it.vt = kVtI8;
    std::memcpy(it.raw.data(), &v, 8);
    return it;
}

i64 i8_of(const Item& it) {
    i64 v = 0;
    std::memcpy(&v, it.raw.data(), 8);
    return v;
}

bool is_clean_point(MfPlatManager& mgr, Marshaler& m, GuestAddr sample) {
    if (auto so = mgr.samples().find(sample)) return so->attrs.get_u32(s::MFSampleExtension_CleanPoint).value_or(0) != 0;
    for (const auto& it : items_of(mgr.runtime(), m, sample))
        if (it.key == s::MFSampleExtension_CleanPoint) return it.u32v != 0;
    return false;
}

/// The decode-order time of a source sample, and the time after it.
i64 next_time_after(MfPlatManager& mgr, Marshaler& m, GuestAddr sample, i64 fallback) {
    auto so = mgr.samples().find(sample);
    if (!so) return fallback;
    const i64 dur = so->sample_duration().value_or(0);
    const auto dts = so->attrs.get_u64(s::MFSampleExtension_DecodeTimestamp);
    const i64 t = dts ? static_cast<i64>(*dts) : so->sample_time().value_or(fallback);
    return t + dur;
}

}  // namespace

// ---------------------------------------------------------------- creation

MfSourceReaderObject::MfSourceReaderObject(MfPlatManager& mgr, std::shared_ptr<MfReaderSource> source)
    : m_mgr(mgr), m_rt(mgr.runtime()), m_source(std::move(source)) {}

MfSourceReaderObject::~MfSourceReaderObject() = default;

std::optional<MfIface> MfSourceReaderObject::query(const MfGuid& iid) const {
    // Recorded "reader QI IID_IMFSourceReaderEx -> 00000000"; IMFMediaEventGenerator,
    // IMFAttributes and IMFGetService -> 80004002.
    if (iid == s::kIidIMFSourceReaderEx || iid == s::kIidIMFSourceReader) return MfIface::SourceReaderEx;
    return std::nullopt;
}

u32 MfSourceReaderObject::create(MfPlatManager& mgr, Marshaler& m, std::shared_ptr<MfReaderSource> source,
                                 GuestAddr attributes, bool owns_source, GuestAddr& out_reader) {
    out_reader = 0;
    auto r = std::make_shared<MfSourceReaderObject>(mgr, std::move(source));
    const u32 hr = r->init(m, attributes, owns_source);
    if (failed(hr)) {
        r->teardown(m, false);
        return hr;
    }
    out_reader = mgr.table().create(m, r, MfIface::SourceReaderEx);
    if (!out_reader) {
        r->teardown(m);
        return E_OUTOFMEMORY_;
    }
    return S_OK_;
}

u32 MfSourceReaderObject::init(Marshaler& m, GuestAddr attributes, bool owns_source) {
    m_owns_source = owns_source;
    // Learn "Source Reader Attributes"; an attribute the reader does not know
    // is ignored (recorded "create with MF_READWRITE_ENABLE_AUTOFINALIZE -> 0").
    bool mmcss_class_audio = false, mmcss_priority_audio = false;
    if (attributes) {
        u32 hr = 0;
        auto items = MfAttributeStore::read_any(m_rt, m, attributes, hr);
        if (!items) return hr;
        for (const auto& it : *items) {
            const auto flag = [&] { return it.vt == kVtUi4 && it.u32v != 0; };
            if (it.key == s::MF_SOURCE_READER_DISCONNECT_MEDIASOURCE_ON_SHUTDOWN) m_disconnect = flag();
            else if (it.key == s::MF_READWRITE_DISABLE_CONVERTERS) m_disable_converters = flag();
            else if (it.key == s::MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING) m_video_processing = flag();
            else if (it.key == s::MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING) m_advanced_video_processing = flag();
            else if (it.key == s::MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS) m_hardware_transforms = flag();
            else if (it.key == s::MF_SOURCE_READER_DISABLE_DXVA) m_disable_dxva = flag();
            else if (it.key == s::MF_LOW_LATENCY) m_low_latency = flag();
            else if (it.key == s::MF_READWRITE_MMCSS_CLASS_AUDIO) mmcss_class_audio = true;
            else if (it.key == s::MF_READWRITE_MMCSS_PRIORITY_AUDIO) mmcss_priority_audio = true;
            else if (it.key == s::MF_SOURCE_READER_MEDIASOURCE_CONFIG) {
                // An IMFAttributes store (Learn); recorded "create with
                // MF_SOURCE_READER_MEDIASOURCE_CONFIG (string) -> 80070057".
                if (it.vt != kVtUnknown) return E_INVALIDARG_;
            } else if (it.key == s::MF_SOURCE_READER_D3D_MANAGER) {
                if (it.vt != kVtUnknown) return E_INVALIDARG_;
                m_d3d_manager = it.punk;
                m_rt.add_ref(m, m_d3d_manager);
            } else if (it.key == s::MF_SOURCE_READER_ASYNC_CALLBACK && it.vt == kVtUnknown && it.punk) {
                // A non-callback object leaves the reader synchronous (recorded
                // "create with ASYNC_CALLBACK=IMFAttributes -> 0", "sync ReadSample
                // -> 0", "async ReadSample -> 80004003").
                m_callback = qi(m_rt, m, it.punk, s::kIidIMFSourceReaderCallback);
                if (m_callback) m_callback2 = qi(m_rt, m, it.punk, s::kIidIMFSourceReaderCallback2);
            }
        }
    }
    // Recorded "MFCreateSourceReaderFromURL(av.mp4, D3D_MANAGER +
    // ENABLE_VIDEO_PROCESSING) -> 80070057" (Learn: the two are exclusive).
    if (m_d3d_manager && m_video_processing) return E_INVALIDARG_;
    // Recorded "create with MF_READWRITE_MMCSS_PRIORITY_AUDIO -> 80070057"
    // (set alone; "create with MF_READWRITE_MMCSS_CLASS_AUDIO -> 0").
    if (mmcss_priority_audio && !mmcss_class_audio) return E_INVALIDARG_;

    GuestAddr pd = 0;
    u32 hr = m_source->presentation_descriptor(m, pd);
    if (failed(hr)) return hr;
    m_pd = pd;
    // The streams through the descriptor's vtable (a guest source's
    // descriptor is the guest's; a Vitreo one answers the same calls):
    // IMFPresentationDescriptor GetStreamDescriptorCount 33 /
    // GetStreamDescriptorByIndex 34, IMFStreamDescriptor GetStreamIdentifier 33 /
    // GetMediaTypeHandler 34, IMFMediaTypeHandler GetMediaTypeCount 4 /
    // GetMediaTypeByIndex 5 / GetCurrentMediaType 7.
    Scratch sc(m_rt, 32);
    if (!sc.ok()) return E_OUTOFMEMORY_;
    const auto vcall = [&](GuestAddr obj, u32 slot, std::initializer_list<u64> rest) {
        std::vector<u64> a{obj};
        a.insert(a.end(), rest.begin(), rest.end());
        return m_rt.call(m, obj, slot, a.data(), a.size());
    };
    const auto out_ptr = [&](u32 off) { return static_cast<GuestAddr>(m.read_ptr(sc.at(off)).value_or(0)); };
    (void)m.write_u32(sc.at(), 0);
    hr = vcall(pd, 33, {sc.at()});
    if (failed(hr)) return hr;
    const u32 count = m.read_u32(sc.at()).value_or(0);
    for (u32 index = 0; index < count; ++index) {
        (void)m.write_u32(sc.at(), 0);
        (void)m.write_ptr(sc.at(8), 0);
        hr = vcall(pd, 34, {index, sc.at(), sc.at(8)});
        if (failed(hr)) return hr;
        MfReaderStream rs;
        rs.index = index;
        rs.selected = rs.initially_selected = m.read_u32(sc.at()).value_or(0) != 0;
        rs.sd = out_ptr(8);  // GetStreamDescriptorByIndex's reference
        (void)vcall(rs.sd, 33, {sc.at()});
        rs.sd_id = m.read_u32(sc.at()).value_or(0);
        (void)m.write_ptr(sc.at(8), 0);
        GuestAddr handler = 0;
        if (!failed(vcall(rs.sd, 34, {sc.at(8)}))) handler = out_ptr(8);
        if (handler) {
            (void)m.write_u32(sc.at(), 0);
            (void)vcall(handler, 4, {sc.at()});
            const u32 nt = m.read_u32(sc.at()).value_or(0);
            for (u32 k = 0; k < nt; ++k) {
                (void)m.write_ptr(sc.at(8), 0);
                if (!failed(vcall(handler, 5, {k, sc.at(8)})))
                    if (const GuestAddr t = out_ptr(8)) rs.native.push_back(t);
            }
            (void)m.write_ptr(sc.at(8), 0);
            if (!failed(vcall(handler, 7, {sc.at(8)}))) rs.native_current = out_ptr(8);
            (void)m_rt.release(m, handler);
        }
        if (!rs.native_current && !rs.native.empty()) {
            rs.native_current = rs.native[0];
            m_rt.add_ref(m, rs.native_current);
        }
        rs.major = mfconv::get_guid(items_of(m_rt, m, rs.native_current), g::MF_MT_MAJOR_TYPE).value_or(MfGuid{});
        // "GetCurrentMediaType(0) before set equals native -> 00000000 1".
        rs.current = copy_type(m, rs.native_current);
        m_streams.push_back(std::move(rs));
    }
    std::weak_ptr<MfSourceReaderObject> weak = weak_from_this();
    m_source->set_sink([weak](Marshaler& wm, const MfReaderSourceEvent& e) {
        if (auto self = weak.lock()) self->on_source_event(wm, e);
    });
    return S_OK_;
}

void MfSourceReaderObject::teardown(Marshaler& m, bool release_source) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shut) return;
        m_shut = true;
        m_requests.clear();
        m_flush_pending.clear();
        m_cv.notify_all();
    }
    std::lock_guard<std::mutex> pump(m_pump);
    // Learn MF_SOURCE_READER_DISCONNECT_MEDIASOURCE_ON_SHUTDOWN: the source is
    // stopped, not shut down (recorded "R3 DISCONNECT_MEDIASOURCE_ON_SHUTDOWN
    // call on release: Stop", "source Shutdown calls on reader release: 0");
    // a source the reader made itself is always shut down.
    if (m_source) {
        if (!release_source) {
            // nothing: a failed creation (the caller still owns the source)
        } else if (m_disconnect && !m_owns_source) (void)m_source->stop(m);
        else (void)m_source->shutdown(m);
        m_source->detach(m);
    }
    for (auto& st : m_streams) {
        chain_release(m, st);
        reset_stream_data(m, st, false);
        for (GuestAddr t : st.native) (void)m_rt.release(m, t);
        st.native.clear();
        (void)m_rt.release(m, st.native_current);
        (void)m_rt.release(m, st.current);
        (void)m_rt.release(m, st.sd);
        st.native_current = st.current = st.sd = 0;
    }
    if (m_pd) (void)m_rt.release(m, m_pd);
    m_pd = 0;
    if (m_copy_out) m_copy_out->detach(m);  // samples out stay valid
    m_copy_out.reset();
    for (GuestAddr* p : {&m_d3d_manager, &m_callback, &m_callback2}) {
        if (*p) (void)m_rt.release(m, *p);
        *p = 0;
    }
}

void MfSourceReaderObject::on_final_release(Marshaler& m) { teardown(m); }

// ---------------------------------------------------------------- streams

MfReaderStream* MfSourceReaderObject::stream_at(u32 index) {
    if (index == kFirstVideo || index == kFirstAudio) {
        const MfGuid want = index == kFirstVideo ? g::MFMediaType_Video : g::MFMediaType_Audio;
        for (auto& st : m_streams)
            if (st.major == want) return &st;
        return nullptr;
    }
    if (index < m_streams.size()) return &m_streams[index];
    return nullptr;
}

u32 MfSourceReaderObject::get_stream_selection(u32 index, bool& selected) {
    selected = false;
    std::lock_guard<std::mutex> pump(m_pump);
    MfReaderStream* st = stream_at(index);
    // Recorded "GetStreamSelection(2|ALL_STREAMS|MEDIASOURCE) -> c00d36b3 0".
    if (!st) return kInvalidStream;
    selected = st->selected;
    return S_OK_;
}

u32 MfSourceReaderObject::set_stream_selection(Marshaler& m, u32 index, bool selected) {
    std::lock_guard<std::mutex> pump(m_pump);
    // MF_SOURCE_READERF_ERROR (Learn): no further calls succeed (recorded
    // "SetStreamSelection(5, TRUE) -> 80070057" and "SetStreamSelection(FIRST_VIDEO,
    // TRUE) mid-stream -> 80070057" after the reader's error).
    if (m_sticky) return m_sticky;
    std::vector<MfReaderStream*> targets;
    if (index == kAnyStream) {
        for (auto& st : m_streams) targets.push_back(&st);
    } else if (MfReaderStream* st = stream_at(index)) {
        targets.push_back(st);
    } else {
        return kInvalidStream;
    }
    for (MfReaderStream* st : targets) {
        if (st->selected == selected) continue;
        st->selected = selected;
        if (!selected) {
            reset_stream_data(m, *st, true);
        } else if (m_started) {
            m_restart = true;
        }
    }
    return S_OK_;
}

u32 MfSourceReaderObject::get_native_type(Marshaler& m, u32 index, u32 type_index, GuestAddr& out) {
    out = 0;
    std::lock_guard<std::mutex> pump(m_pump);
    MfReaderStream* st = stream_at(index);
    if (!st) return kInvalidStream;
    GuestAddr t = 0;
    if (type_index == s::kReaderCurrentTypeIndex) t = st->native_current;
    else if (type_index < st->native.size()) t = st->native[type_index];
    else return s::kMfENoMoreTypes;  // recorded "GetNativeMediaType(0, 1) -> c00d36b9"
    out = copy_type(m, t);
    return out ? S_OK_ : E_OUTOFMEMORY_;
}

u32 MfSourceReaderObject::get_current_type(Marshaler& m, u32 index, GuestAddr& out) {
    out = 0;
    std::lock_guard<std::mutex> pump(m_pump);
    MfReaderStream* st = stream_at(index);
    if (!st) return kInvalidStream;
    out = copy_type(m, st->current);
    return out ? S_OK_ : E_OUTOFMEMORY_;
}

u32 MfSourceReaderObject::set_current_type(Marshaler& m, u32 index, GuestAddr type) {
    std::lock_guard<std::mutex> pump(m_pump);
    if (m_sticky) return m_sticky;
    MfReaderStream* st = stream_at(index);
    if (!st) return kInvalidStream;
    {
        // Learn SetCurrentMediaType: MF_E_INVALIDREQUEST with reads pending.
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& r : m_requests)
            if (r.index == index || r.index == kAnyStream) return kInvalidRequest;
    }
    return mf_reader_set_current_type(*this, m, *st, type);
}

void MfSourceReaderObject::reset_stream_data(Marshaler& m, MfReaderStream& st, bool keep_requests) {
    std::deque<GuestAddr> inbox;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        inbox.swap(st.inbox);
        st.source_ended = false;
        if (!keep_requests) st.outstanding = 0;
    }
    for (GuestAddr x : inbox) (void)m_rt.release(m, x);
    for (auto& o : st.outputs)
        if (o.sample) (void)m_rt.release(m, o.sample);
    st.outputs.clear();
    st.end_queued = false;
}

void MfSourceReaderObject::push_output(MfReaderStream& st, MfReaderOutput o) {
    if (st.type_changed && o.sample) {
        o.flags |= s::kReaderFCurrentMediaTypeChanged;
        st.type_changed = false;
    }
    o.seq = ++m_out_seq;
    st.outputs.push_back(o);
}

// ---------------------------------------------------------------- source events

void MfSourceReaderObject::on_source_event(Marshaler& m, const MfReaderSourceEvent& e) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_shut) return;
    if (!e.stream_event) {
        // A failed start / seek, or MEError, ends the reading with that status.
        if ((e.type == s::kMeSourceStarted || e.type == s::kMeSourceSeeked || e.type == s::kMeError) && failed(e.status))
            m_source_status = e.status;
        m_cv.notify_all();
        return;
    }
    MfReaderStream* st = nullptr;
    for (auto& x : m_streams)
        if (x.sd_id == e.sd_id) st = &x;
    if (!st) return;
    switch (e.type) {
        case s::kMeStreamStarted:
        case s::kMeStreamSeeked:
            st->stream_started = true;
            st->awaiting_seek = false;
            break;
        case s::kMeMediaSample:
            if (st->outstanding) --st->outstanding;
            if (st->awaiting_seek || !e.sample) break;  // the old position's answer
            m_rt.add_ref(m, e.sample);
            st->inbox.push_back(e.sample);
            break;
        case s::kMeEndOfStream:
            if (st->outstanding) --st->outstanding;
            if (!st->awaiting_seek) st->source_ended = true;
            break;
        case s::kMeError:
            if (failed(e.status)) m_source_status = e.status;
            break;
        default: break;
    }
    m_cv.notify_all();
}

// ---------------------------------------------------------------- reading

u32 MfSourceReaderObject::ensure_started(Marshaler& m) {
    if (m_started && !m_restart) return S_OK_;
    // Learn "Source Reader": the source starts on the first read with the
    // selected streams. Recorded R3 "Start(GUID_NULL,VT_I8,pd=other)": a
    // presentation descriptor of the reader's own, the position as VT_I8.
    // Recorded R3 "call while reading: GetCharacteristics" before the Start.
    u32 caps = 0;
    if (!m_started) (void)m_source->characteristics(m, caps);
    GuestAddr pd = 0;
    u32 hr = m_source->presentation_descriptor(m, pd);
    if (failed(hr)) return hr;
    for (const auto& st : m_streams) {
        const u64 args[2] = {pd, st.index};
        (void)m_rt.call(m, pd, st.selected ? kSelectStream : kDeselectStream, args, 2);
    }
    Item at = item_i8(m_position);
    if (m_restart && m_started) at = Item{};  // continue where the source is (VT_EMPTY)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& st : m_streams)
            if (st.selected && !m_started) st.awaiting_seek = false;
    }
    hr = m_source->start(m, pd, at);
    (void)m_rt.release(m, pd);
    if (failed(hr)) return hr;
    m_started = true;
    m_restart = false;
    return S_OK_;
}

bool MfSourceReaderObject::step(Marshaler& m, MfReaderStream& st, u32& error) {
    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_shut) {
        error = kShutdown;
        return false;
    }
    // A sample before the stream's MEStreamStarted waits for it (recorded "R3
    // no MEStreamStarted first ReadSample: pending at 3 s", then "after late
    // MEStreamStarted -> 00000000 sample=set").
    if (!st.inbox.empty() && st.stream_started) {
        const GuestAddr sample = st.inbox.front();
        st.inbox.pop_front();
        lock.unlock();
        st.next_time = next_time_after(m_mgr, m, sample, st.next_time);
        if (st.need_key && !is_clean_point(m_mgr, m, sample)) {
            (void)m_rt.release(m, sample);
            return true;
        }
        st.need_key = false;
        const u32 hr = chain_feed(m, st, sample);
        (void)m_rt.release(m, sample);
        if (failed(hr)) {
            MfReaderOutput o;
            o.hr = hr;
            o.flags = s::kReaderFError;
            push_output(st, o);
        }
        return true;
    }
    if (st.source_ended) {
        lock.unlock();
        const u32 hr = chain_drain(m, st);
        MfReaderOutput o;
        o.hr = failed(hr) ? hr : S_OK_;
        o.flags = failed(hr) ? s::kReaderFError : s::kReaderFEndOfStream;
        push_output(st, o);
        st.end_queued = true;
        return true;
    }
    if (failed(m_source_status)) {
        error = m_source_status;
        return false;
    }
    if (st.outstanding == 0 && st.inbox.empty()) {
        ++st.outstanding;
        ++st.requests_total;
        lock.unlock();
        const u32 hr = m_source->request_sample(m, st.sd_id, 0);
        lock.lock();
        if (failed(hr)) {
            if (st.outstanding) --st.outstanding;
            // Learn "Writing a Custom Media Source": a stream at its end answers
            // RequestSample with MF_E_END_OF_STREAM.
            if (hr == s::kMfEEndOfStream) {
                st.source_ended = true;
                return true;
            }
            // Before the stream's MENewStream the request has nowhere to go:
            // wait for it.
            if (hr != kInvalidRequest) {
                error = hr;
                return false;
            }
        }
    }
    // Recorded "R3 no MEStreamStarted first ReadSample: pending at 3 s": the
    // read waits as long as the source takes.
    m_cv.wait_for(lock, std::chrono::milliseconds(100), [&] {
        return m_shut || (!st.inbox.empty() && st.stream_started) || st.source_ended || failed(m_source_status);
    });
    return true;
}

MfSourceReaderObject::ReadResult MfSourceReaderObject::read_locked(Marshaler& m, u32 index, u32 control) {
    // MF_SOURCE_READER_CONTROLF_DRAIN: recorded identical to an ordinary read
    // on a file source ("CONTROLF_DRAIN mid-stream: samples=21 end
    // flags=MF_SOURCE_READERF_ENDOFSTREAM": every remaining frame, then the
    // end; "-- av.mp4 drain": the reads continue after the drain's frames).
    (void)control;
    ReadResult r;
    const bool any = index == kAnyStream;
    const auto fail = [&](u32 hr, bool write_stream) {
        r.hr = hr;
        r.flags = s::kReaderFError;
        r.stream = index;
        r.wrote_stream = write_stream;
        return r;
    };
    if (m_sticky) return fail(m_sticky, !any);
    bool any_selected = false;
    for (const auto& st : m_streams) any_selected = any_selected || st.selected;
    MfReaderStream* target = nullptr;
    if (!any) {
        target = stream_at(index);
        if (!target) return fail(kInvalidStream, true);
    }
    if (!any_selected) {
        // Recorded "ReadSample(ANY) with nothing selected -> 80070057
        // flags=MF_SOURCE_READERF_ERROR" and the error stays ("ReadSample(ANY)
        // after reselect 0 -> 80070057").
        m_sticky = E_INVALIDARG_;
        return fail(E_INVALIDARG_, !any);
    }
    // Recorded "ReadSample(FIRST_VIDEO) deselected -> c00d36b2 stream=4294967292
    // flags=MF_SOURCE_READERF_ERROR" while another stream is selected.
    if (target && !target->selected) return fail(kInvalidRequest, true);
    u32 hr = ensure_started(m);
    if (failed(hr)) return fail(hr, !any);

    for (;;) {
        MfReaderStream* from = nullptr;
        if (any) {
            // The output produced first among the selected streams; when none
            // is queued, the stream whose next sample comes first in decode
            // order is fed (the source's interleave: recorded "ReadSample(ANY)
            // #0..#5" stream=0,0,1,0,0,0).
            bool all_ended = true;
            MfReaderStream* feed = nullptr;
            for (auto& st : m_streams) {
                if (!st.selected) continue;
                if (!st.outputs.empty() && (!from || st.outputs.front().seq < from->outputs.front().seq)) from = &st;
                if (!st.end_queued) {
                    all_ended = false;
                    if (!feed || st.next_time < feed->next_time) feed = &st;
                }
            }
            if (!from) {
                if (all_ended) {
                    // Recorded "read after EOS -> 00000000 flags=MF_SOURCE_READERF_ENDOFSTREAM".
                    r.hr = S_OK_;
                    r.flags = s::kReaderFEndOfStream;
                    for (auto& st : m_streams)
                        if (st.selected) {
                            r.stream = st.index;
                            break;
                        }
                    r.wrote_stream = true;
                    return r;
                }
                u32 err = 0;
                if (!step(m, *feed, err)) return fail(err, false);
                continue;
            }
        } else {
            if (!target->outputs.empty()) from = target;
            else if (target->end_queued) {
                r.hr = S_OK_;
                r.flags = s::kReaderFEndOfStream;
                r.stream = target->index;
                r.wrote_stream = true;
                return r;
            } else {
                u32 err = 0;
                if (!step(m, *target, err)) return fail(err, true);
                continue;
            }
        }
        MfReaderOutput o = from->outputs.front();
        from->outputs.pop_front();
        r.hr = o.hr;
        r.flags = o.flags;
        r.time = o.time;
        r.sample = o.sample;
        r.stream = from->index;
        r.wrote_stream = true;
        if (failed(o.hr)) m_sticky = o.hr;
        return r;
    }
}

MfSourceReaderObject::ReadResult MfSourceReaderObject::read_sample(Marshaler& m, u32 index, u32 control) {
    std::lock_guard<std::mutex> pump(m_pump);
    return read_locked(m, index, control);
}

u32 MfSourceReaderObject::set_position(Marshaler& m, const MfGuid& format, const Item& at) {
    // Learn SetCurrentPosition: GUID_NULL is 100 ns units; recorded
    // "SetCurrentPosition(probe time format) -> c00d36c5",
    // "SetCurrentPosition(GUID_NULL, VT_I4) -> 80070057",
    // "SetCurrentPosition(10 s, beyond duration) -> c00d36e5" with the
    // position unchanged ("after failed seek beyond duration first video ...
    // barcode=14").
    if (!(format == MfGuid{})) return s::kMfEUnsupportedTimeFormat;
    if (at.vt != kVtI8) return E_INVALIDARG_;
    const i64 t = i8_of(at);
    std::lock_guard<std::mutex> pump(m_pump);
    if (m_sticky) return m_sticky;
    u32 caps = 0;
    if (!failed(m_source->characteristics(m, caps)) && !(caps & s::kMfMediaSourceCanSeek)) return kInvalidRequest;
    if (m_pd) {
        for (const auto& it : items_of(m_rt, m, m_pd))
            if (it.key == s::MF_PD_DURATION && it.vt == kVtUi8 && it.u64v != 0 && t > static_cast<i64>(it.u64v))
                return kInvalidPosition;
    }
    for (auto& st : m_streams) {
        chain_flush(m, st);
        st.need_key = false;  // the source repositions on a key frame
        reset_stream_data(m, st, true);
        st.next_time = t;
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_started) st.awaiting_seek = true;
    }
    m_position = t;
    if (!m_started) return S_OK_;
    GuestAddr pd = 0;
    u32 hr = m_source->presentation_descriptor(m, pd);
    if (failed(hr)) return hr;
    for (const auto& st : m_streams) {
        const u64 args[2] = {pd, st.index};
        (void)m_rt.call(m, pd, st.selected ? kSelectStream : kDeselectStream, args, 2);
    }
    hr = m_source->start(m, pd, item_i8(t));
    (void)m_rt.release(m, pd);
    m_restart = false;
    return hr;
}

u32 MfSourceReaderObject::flush(Marshaler& m, u32 index) {
    if (async_mode()) return async_flush(m, index);
    std::lock_guard<std::mutex> pump(m_pump);
    std::vector<MfReaderStream*> targets;
    if (index == kAnyStream) {
        for (auto& st : m_streams) targets.push_back(&st);
    } else if (MfReaderStream* st = stream_at(index)) {
        targets.push_back(st);
    } else {
        return kInvalidStream;
    }
    // Learn Flush (synchronous): queued samples are discarded and the chain
    // flushed; reading continues from the source (decision 2: where Windows
    // blocks the next decoded read, recorded "after Flush(FIRST_VIDEO) first
    // video: BLOCKS", Vitreo continues on the next key frame).
    for (MfReaderStream* st : targets) {
        chain_flush(m, *st);
        for (auto& o : st->outputs)
            if (o.sample) (void)m_rt.release(m, o.sample);
        st->outputs.clear();
        if (st->end_queued) st->end_queued = false;
    }
    return S_OK_;
}

u32 MfSourceReaderObject::transform_for_stream(Marshaler& m, u32 index, u32 n, MfGuid& category, GuestAddr& transform) {
    transform = 0;
    std::lock_guard<std::mutex> pump(m_pump);
    MfReaderStream* st = stream_at(index);
    if (!st) return kInvalidStream;  // recorded "GetTransformForStream(9, 0) -> c00d36b3"
    u32 k = 0;
    for (const auto& node : st->chain) {
        if (!node.listed) continue;
        if (k++ != n) continue;
        category = node.category;
        transform = node.transform;
        m_rt.add_ref(m, transform);
        return S_OK_;
    }
    return kInvalidIndex;  // recorded "GetTransformForStream(0, 2) -> c00d36bf"
}

// ---------------------------------------------------------------- async

u32 MfSourceReaderObject::async_read(Marshaler& m, u32 index, u32 control) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_shut) return kShutdown;
    // Learn "Using the Source Reader in Asynchronous Mode": a read between
    // Flush and OnFlush is refused (recorded "ReadSample right after Flush ->
    // c00d36b5").
    if (!m_flush_pending.empty()) return kNotAccepting;
    // No limit on queued requests (recorded "async 8 outstanding ReadSample ->
    // 00000000 ... callbacks=8").
    m_requests.push_back({index, control, m_generation});
    ++m_pending_reads;
    schedule_worker(m);
    return S_OK_;
}

u32 MfSourceReaderObject::async_flush(Marshaler& m, u32 index) {
    {
        std::lock_guard<std::mutex> pump_probe(m_mutex);
        if (m_shut) return kShutdown;
        if (index != kAnyStream && index != kFirstVideo && index != kFirstAudio && index >= m_streams.size())
            return kInvalidStream;
        // Pending reads are dropped without OnReadSample (recorded "async after
        // Flush: OnFlush=1 pending reads completed=0"), then OnFlush.
        ++m_generation;
        std::deque<AsyncRequest> keep;
        for (const auto& r : m_requests) {
            const bool hit = index == kAnyStream || r.index == index || r.index == kAnyStream;
            if (!hit) keep.push_back(r);
            else if (m_pending_reads) --m_pending_reads;
        }
        m_requests.swap(keep);
        m_flush_pending.push_back(index);
        m_requests.push_back({index, 0xFFFFFFFFu, m_generation});  // the flush marker
        schedule_worker(m);
    }
    m_cv.notify_all();
    return S_OK_;
}

void MfSourceReaderObject::schedule_worker(Marshaler& m) {
    // m_mutex held.
    if (m_worker_running) return;
    m_worker_running = true;
    std::weak_ptr<MfSourceReaderObject> weak = weak_from_this();
    const u32 hr = m_mgr.queues().put_host(m, MfWorkQueues::kStandard, [weak](Marshaler& wm) {
        if (auto self = weak.lock()) self->run_worker(wm);
    });
    if (failed(hr)) m_worker_running = false;
}

void MfSourceReaderObject::run_worker(Marshaler& m) {
    for (;;) {
        AsyncRequest req;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_shut || m_requests.empty()) {
                m_worker_running = false;
                return;
            }
            req = m_requests.front();
            m_requests.pop_front();
        }
        if (req.control == 0xFFFFFFFFu) {
            {
                std::lock_guard<std::mutex> pump(m_pump);
                std::vector<MfReaderStream*> targets;
                if (req.index == kAnyStream) {
                    for (auto& st : m_streams) targets.push_back(&st);
                } else if (MfReaderStream* st = stream_at(req.index)) {
                    targets.push_back(st);
                }
                for (MfReaderStream* st : targets) {
                    chain_flush(m, *st);
                    for (auto& o : st->outputs)
                        if (o.sample) (void)m_rt.release(m, o.sample);
                    st->outputs.clear();
                    st->end_queued = false;
                }
            }
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (!m_flush_pending.empty()) m_flush_pending.pop_front();
            }
            callback_on_flush(m, req.index);
            continue;
        }
        ReadResult r;
        {
            std::lock_guard<std::mutex> pump(m_pump);
            r = read_locked(m, req.index, req.control);
        }
        bool deliver;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            deliver = !m_shut && req.generation == m_generation;
            if (deliver && m_pending_reads) --m_pending_reads;
        }
        if (deliver) callback_on_read(m, r);
        if (r.sample) (void)m_rt.release(m, r.sample);
    }
}

void MfSourceReaderObject::callback_on_read(Marshaler& m, const ReadResult& r) {
    GuestAddr cb;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shut || !m_callback) return;
        cb = m_callback;
        m_rt.add_ref(m, cb);
    }
    // IMFSourceReaderCallback2::OnTransformChange before the read that
    // carries the new type (recorded "callback2 decoded reads: ... tchanges=1
    // ... log=TC R(00000000,1,MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED,...)").
    GuestAddr cb2 = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_callback2 && (r.flags & s::kReaderFCurrentMediaTypeChanged)) {
            cb2 = m_callback2;
            m_rt.add_ref(m, cb2);
        }
    }
    if (cb2) {
        const u64 a[1] = {cb2};
        (void)m_rt.call(m, cb2, kOnTransformChange, a, 1);
        (void)m_rt.release(m, cb2);
    }
    // OnReadSample(hrStatus, dwStreamIndex, dwStreamFlags, llTimestamp, pSample):
    // the LONGLONG is one slot on x64, low then high dword on x86. Its
    // HRESULT is ignored (recorded "-- OnReadSample failing": reads continue).
    std::vector<u64> args{cb, r.hr, r.stream, r.flags};
    const u64 t = static_cast<u64>(r.time);
    if (m.cpu_is_64bit()) args.push_back(t);
    else {
        args.push_back(t & 0xFFFFFFFFu);
        args.push_back(t >> 32);
    }
    args.push_back(r.sample);
    (void)m_rt.call(m, cb, kOnReadSample, args.data(), args.size());
    (void)m_rt.release(m, cb);
}

void MfSourceReaderObject::callback_on_flush(Marshaler& m, u32 index) {
    GuestAddr cb;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shut || !m_callback) return;
        cb = m_callback;
        m_rt.add_ref(m, cb);
    }
    const u64 args[2] = {cb, index};
    (void)m_rt.call(m, cb, kOnFlush, args, 2);
    (void)m_rt.release(m, cb);
}

// ---------------------------------------------------------------- slots

u64 MfSourceReaderObject::slot_read_sample(Marshaler& m) {
    // ReadSample(dwStreamIndex, dwControlFlags, pdwActualStreamIndex,
    // pdwStreamFlags, pllTimestamp, ppSample).
    const u32 index = m.arg32(1), control = m.arg32(2);
    const GuestAddr pidx = m.arg_ptr(3), pflags = m.arg_ptr(4), pts = m.arg_ptr(5), psample = m.arg_ptr(6);
    if (async_mode()) {
        // Recorded "async ReadSample with out params -> 80070057" (any of them).
        if (pidx || pflags || pts || psample) return E_INVALIDARG_;
        return async_read(m, index, control);
    }
    // Recorded "ReadSample NULL pdwStreamFlags (sync) -> 80004003"; a NULL
    // ppSample likewise (recorded "async ReadSample -> 80004003" on a reader
    // whose ASYNC_CALLBACK is no callback).
    if (pflags == 0 || psample == 0) return E_POINTER_;
    ReadResult r = read_sample(m, index, control);
    (void)m.write_ptr(psample, r.sample);
    (void)m.write_u32(pflags, r.flags);
    if (pidx && r.wrote_stream) (void)m.write_u32(pidx, r.stream);
    if (pts && !failed(r.hr)) (void)m.write_u64(pts, static_cast<u64>(r.time));
    return r.hr;
}

u64 MfSourceReaderObject::slot_service(Marshaler& m) {
    // GetServiceForStream(dwStreamIndex, guidService, riid, ppvObject).
    const u32 index = m.arg32(1);
    const GuestAddr pservice = m.arg_ptr(2), riid = m.arg_ptr(3), out = m.arg_ptr(4);
    if (out == 0 || riid == 0 || pservice == 0) return E_POINTER_;
    (void)m.write_ptr(out, 0);
    MfGuid service{};
    (void)MfAttributeStore::read_guid(m, pservice, service);
    GuestAddr target = 0;
    {
        std::lock_guard<std::mutex> pump(m_pump);
        if (index == kMediaSource) {
            target = m_source ? m_source->source_iface() : 0;
            if (!target) return kShutdown;
            m_rt.add_ref(m, target);
        } else {
            MfReaderStream* st = stream_at(index);
            if (!st) return kInvalidStream;
            // The stream's last listed transform (recorded "GetServiceForStream(0,
            // GUID_NULL, IMFTransform) after PCM 44100 -> 00000000" then "that
            // transform QI IMediaObject -> 00000000": the resampler, which answers
            // IMediaObject where the AAC decoder does not, "Resampler / AAC QI
            // IID_IMediaObject"; the probe's "no" is its argument evaluation
            // order); none yet: "before decoder -> 80004002".
            for (auto it = st->chain.rbegin(); it != st->chain.rend() && !target; ++it)
                if (it->listed) target = it->transform;
            if (!target) return E_NOINTERFACE_;
            m_rt.add_ref(m, target);
        }
    }
    u32 hr;
    if (service == MfGuid{}) {
        hr = m_rt.query(m, target, riid, out);
    } else {
        const GuestAddr gs = qi(m_rt, m, target, s::kIidIMFGetService);
        if (!gs) hr = kUnsupportedService;
        else {
            const u64 args[4] = {gs, pservice, riid, out};
            hr = m_rt.call(m, gs, kGetService, args, 4);
            (void)m_rt.release(m, gs);
        }
    }
    (void)m_rt.release(m, target);
    return hr;
}

u64 MfSourceReaderObject::slot_presentation_attribute(Marshaler& m) {
    // GetPresentationAttribute(dwStreamIndex, guidAttribute, pvarAttribute).
    const u32 index = m.arg32(1);
    const GuestAddr pkey = m.arg_ptr(2), pv = m.arg_ptr(3);
    if (pkey == 0 || pv == 0) return E_POINTER_;
    MfGuid key{};
    (void)MfAttributeStore::read_guid(m, pkey, key);
    std::optional<Item> found;
    {
        std::lock_guard<std::mutex> pump(m_pump);
        if (index == kMediaSource) {
            if (key == s::MF_SOURCE_READER_MEDIASOURCE_CHARACTERISTICS) {
                // Recorded "... MF_SOURCE_READER_MEDIASOURCE_CHARACTERISTICS) ->
                // 00000000 VT_UI4 134".
                u32 caps = 0;
                const u32 hr = m_source->characteristics(m, caps);
                if (failed(hr)) return hr;
                Item it;
                it.key = key;
                it.vt = kVtUi4;
                it.u32v = caps;
                found = it;
            } else {
                for (const auto& it : items_of(m_rt, m, m_pd))
                    if (it.key == key) found = it;
            }
        } else {
            MfReaderStream* st = stream_at(index);
            // Recorded "GetPresentationAttribute(5, ...) -> c00d36b3 VT_EMPTY".
            if (!st) return kInvalidStream;
            for (const auto& it : items_of(m_rt, m, st->sd))
                if (it.key == key) found = it;
        }
    }
    // Recorded "GetPresentationAttribute(0, MF_MT_MAJOR_TYPE) -> c00d36e6
    // VT_EMPTY": the stream's attributes, not its media type's.
    if (!found) return kAttributeNotFound;
    return MfAttributeStore::write_propvariant(m_rt, m, pv, *found);
}

u64 MfSourceReaderObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    switch (slot) {
        case 3: {  // GetStreamSelection(dwStreamIndex, pfSelected)
            const GuestAddr p = m.arg_ptr(2);
            if (p == 0) return E_POINTER_;
            bool sel = false;
            const u32 hr = get_stream_selection(m.arg32(1), sel);
            (void)m.write_u32(p, sel ? 1 : 0);
            return hr;
        }
        case 4: return set_stream_selection(m, m.arg32(1), m.arg32(2) != 0);
        case 5: {  // GetNativeMediaType(dwStreamIndex, dwMediaTypeIndex, ppMediaType)
            const GuestAddr p = m.arg_ptr(3);
            if (p == 0) return E_POINTER_;
            GuestAddr t = 0;
            const u32 hr = get_native_type(m, m.arg32(1), m.arg32(2), t);
            (void)m.write_ptr(p, t);
            return hr;
        }
        case 6: {  // GetCurrentMediaType(dwStreamIndex, ppMediaType)
            const GuestAddr p = m.arg_ptr(2);
            if (p == 0) return E_POINTER_;
            GuestAddr t = 0;
            const u32 hr = get_current_type(m, m.arg32(1), t);
            (void)m.write_ptr(p, t);
            return hr;
        }
        case 7: return set_current_type(m, m.arg32(1), m.arg_ptr(3));  // (index, pdwReserved, pMediaType)
        case 8: {  // SetCurrentPosition(guidTimeFormat, varPosition)
            const GuestAddr pf = m.arg_ptr(1), pv = m.arg_ptr(2);
            if (pf == 0 || pv == 0) return E_POINTER_;
            MfGuid fmt{};
            (void)MfAttributeStore::read_guid(m, pf, fmt);
            Item at;
            if (!MfAttributeStore::read_propvariant(m, pv, at)) {
                // A PROPVARIANT outside the attribute set: its vt and raw bytes.
                at = Item{};
                at.vt = m.read_u16(pv).value_or(0);
                const u64 v = m.read_u64(pv + 8).value_or(0);
                std::memcpy(at.raw.data(), &v, 8);
            }
            return set_position(m, fmt, at);
        }
        case 9: return slot_read_sample(m);
        case 10: return flush(m, m.arg32(1));
        case 11: return slot_service(m);
        case 12: return slot_presentation_attribute(m);
        case 13: {  // SetNativeMediaType(dwStreamIndex, pMediaType, pdwStreamFlags)
            const u32 index = m.arg32(1);
            const GuestAddr type = m.arg_ptr(2), pflags = m.arg_ptr(3);
            std::lock_guard<std::mutex> pump(m_pump);
            MfReaderStream* st = stream_at(index);
            if (!st) return kInvalidStream;
            if (pflags) (void)m.write_u32(pflags, 0);
            // Recorded "SetNativeMediaType(0, NULL) -> 00000000".
            if (type == 0) return S_OK_;
            const Items want = items_of(m_rt, m, type);
            for (GuestAddr t : st->native) {
                u32 eq = 0;
                if (!failed(mf_media_type_equal_flags(items_of(m_rt, m, t), want, eq)) && (eq & 0xF) == 0xF) {
                    // The native type in use already: nothing changes (recorded
                    // "SetNativeMediaType(0, native 0) -> 00000000 flags=0x0", the
                    // chain kept).
                    if (t == st->native_current) return S_OK_;
                    (void)m_rt.release(m, st->native_current);
                    st->native_current = t;
                    m_rt.add_ref(m, t);
                    if (auto sd = m_rt.table.find_as<MfStreamDescriptorObject>(st->sd)) sd->adopt_current(t);
                    const bool had = !st->chain.empty();
                    chain_release(m, *st);
                    (void)m_rt.release(m, st->current);
                    st->current = copy_type(m, t);
                    if (pflags)
                        (void)m.write_u32(pflags, s::kReaderFNativeMediaTypeChanged | (had ? s::kReaderFAllEffectsRemoved : 0));
                    return S_OK_;
                }
            }
            return s::kMfEInvalidMediaType;  // recorded "SetNativeMediaType(0, MP3 foreign) -> c00d36b4 flags=0x0"
        }
        case 14: {  // AddTransformForStream(dwStreamIndex, pTransformOrActivate)
            std::lock_guard<std::mutex> pump(m_pump);
            MfReaderStream* st = stream_at(m.arg32(1));
            if (!st) return kInvalidStream;  // recorded "AddTransformForStream(9, resampler) -> c00d36b3"
            return mf_reader_add_transform(*this, m, *st, m.arg_ptr(2));
        }
        case 15: {  // RemoveAllTransformsForStream(dwStreamIndex)
            std::lock_guard<std::mutex> pump(m_pump);
            MfReaderStream* st = stream_at(m.arg32(1));
            if (!st) return kInvalidStream;
            // Learn: every MFT except the decoder (recorded "after RemoveAll
            // transforms: count=1 [MFT_CATEGORY_AUDIO_DECODER/GUID_NULL]",
            // "current after RemoveAll -> ... rate=48000").
            std::vector<MfReaderNode> keep;
            for (auto& n : st->chain) {
                if (n.category == mft::MFT_CATEGORY_VIDEO_DECODER || n.category == mft::MFT_CATEGORY_AUDIO_DECODER) {
                    keep.push_back(n);
                    continue;
                }
                if (n.driver) {
                    if (n.started) (void)n.driver->notify_end_streaming(m);
                    n.driver->shutdown(m);
                }
                (void)m_rt.release(m, n.transform);
            }
            st->chain = std::move(keep);
            GuestAddr cur = 0;
            if (!st->chain.empty()) {
                Scratch sc(m_rt, 8);
                const u64 args[3] = {st->chain.back().transform, 0, sc.at()};
                if (sc.ok() && !failed(m_rt.call(m, st->chain.back().transform, 18, args, 3)))
                    cur = static_cast<GuestAddr>(m.read_ptr(sc.at()).value_or(0));
            }
            (void)m_rt.release(m, st->current);
            st->current = copy_type(m, cur ? cur : st->native_current);
            if (cur) (void)m_rt.release(m, cur);
            return S_OK_;
        }
        case 16: {  // GetTransformForStream(dwStreamIndex, dwTransformIndex, pGuidCategory, ppTransform)
            const GuestAddr pcat = m.arg_ptr(3), pt = m.arg_ptr(4);
            if (pt == 0) return E_POINTER_;
            MfGuid cat{};
            GuestAddr t = 0;
            const u32 hr = transform_for_stream(m, m.arg32(1), m.arg32(2), cat, t);
            (void)m.write_ptr(pt, t);
            // Recorded "GetTransformForStream(0, 0, NULL category) -> 00000000".
            if (!failed(hr) && pcat) (void)MfAttributeStore::write_guid(m, pcat, cat);
            return hr;
        }
        default: return E_NOTIMPL_;
    }
}

}  // namespace vitreo::winapi::mfreadwrite
