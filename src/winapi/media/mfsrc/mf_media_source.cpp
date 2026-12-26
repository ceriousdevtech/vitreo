// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfsrc/mf_media_source.hpp"

#include "winapi/media/mfplat/mf_buffers.hpp"
#include "winapi/media/mfplat/mf_descriptors.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"
#include "winapi/media/mfplat/mf_work_queues.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"

#include <cstring>

namespace vitreo::winapi::inline mfsrc {

namespace {

using Item = MfAttributeStore::Item;
using vitreo::media::ContainerKind;
using vitreo::media::DemuxStatus;

// HRESULTs (winerror.h, mferror.h).
constexpr u32 S_OK_ = 0;
constexpr u32 E_NOTIMPL_ = 0x80004001u;
constexpr u32 E_NOINTERFACE_ = 0x80004002u;
constexpr u32 E_POINTER_ = 0x80004003u;
constexpr u32 E_INVALIDARG_ = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_ = 0x8007000Eu;
constexpr u32 MF_E_SHUTDOWN_ = 0xC00D3E85u;
constexpr u32 MF_E_INVALID_STATE_TRANSITION_ = 0xC00D3E82u;
constexpr u32 MF_E_MEDIA_SOURCE_WRONGSTATE_ = 0xC00D3E9Bu;
constexpr u32 MF_E_END_OF_STREAM_ = 0xC00D3E84u;
constexpr u32 MF_E_UNSUPPORTED_TIME_FORMAT_ = 0xC00D36C5u;
constexpr u32 MF_E_OUT_OF_RANGE_ = 0xC00D36E5u;  // recorded MESourceSeeked[c00d36e5] (MF_E_NO_DURATION's neighbour)
constexpr u32 MF_E_UNSUPPORTED_SERVICE_ = 0xC00D36BAu;
constexpr u32 MF_E_NOT_FOUND_ = 0xC00D36D5u;
constexpr u32 MF_E_UNSUPPORTED_RATE_ = 0xC00D36D0u;
constexpr u32 MF_E_THINNING_UNSUPPORTED_ = 0xC00D36D1u;
constexpr u32 MF_E_REVERSE_UNSUPPORTED_ = 0xC00D36D2u;

// PROPVARIANT types (wtypes.h).
constexpr u16 VT_EMPTY_ = 0, VT_I4_ = 3, VT_R4_ = 4, VT_R8_ = 5, VT_UNKNOWN_ = 13, VT_I8_ = 20;

/// MFASYNC_CALLBACK_QUEUE_STANDARD (mfapi.h): the parent of a source's serial queue.
constexpr u32 kQueueStandard = 1;
/// MF_EVENT_SOURCE_ACTUAL_START (mfidl.h) is not attached: the recorded
/// MESourceStarted after Start(VT_EMPTY) from stopped carries VT_I8=0 itself.

/// MF_SCRUBBING_SERVICE: declared in mfidl.h, its value lives in mfuuid.lib;
/// recorded by mf_m5_rawguid_probe "== Service GUIDs".
constexpr MfGuid MF_SCRUBBING_SERVICE = mf_guid(0xdd0ac3d8, 0x40e3, 0x4128, 0xac, 0x48, 0xc0, 0xad, 0xd0, 0x67, 0xb7, 0x14);

bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

/// Stores @p items one by one, so the staged store keeps the recorded
/// Windows enumeration order (by Data1).
void set_all(Marshaler& m, MfAttributeStore& store, const mfconv::Items& items) {
    for (const auto& it : items) store.set(m, it);
}

Item item_empty() { return Item{}; }
Item item_i8(i64 v) {
    Item it;
    it.vt = VT_I8_;
    std::memcpy(it.raw.data(), &v, 8);
    return it;
}
Item item_r4(float v) {
    Item it;
    it.vt = VT_R4_;
    std::memcpy(it.raw.data(), &v, 4);
    return it;
}
Item item_unknown(GuestAddr p) {
    Item it;
    it.vt = VT_UNKNOWN_;
    it.punk = p;
    return it;
}
i64 i8_of(const Item& it) {
    i64 v = 0;
    std::memcpy(&v, it.raw.data(), 8);
    return v;
}

/// What each in-box source answers beyond IMFMediaSource
/// (mf_m5_source_probe "== Source services", per file kind).
struct SourceCaps {
    bool ex{true};              ///< IMFMediaSourceEx and IMFAttributes (MP3: neither)
    bool source_attributes{true};  ///< GetSourceAttributes S_OK (ADTS / WAVE: E_NOTIMPL)
    enum class SeekInfo : u8 { None, Scrubbing, RateControl } seek_info{SeekInfo::None};
    bool thin{true};
    bool reverse{true};
    /// The MP3 source checks Start / Pause at the call ("== Source state
    /// machine -- mp3_44s.mp3": "Pause from stopped -> c00d3e82",
    /// "Start(VT_I4 0) -> c00d36c5", "beyond duration -> c00d36b2",
    /// "Start(NULL pd) -> 80004003") and its event values follow the request
    /// ("MESourceStarted[VT_EMPTY]" from stopped, "MESourceSeeked[VT_EMPTY]");
    /// the others accept and report failures in the events.
    bool checks_at_call{false};
};
SourceCaps caps_for(const vitreo::media::ContainerInfo& info) {
    SourceCaps c;
    switch (info.kind) {
        case ContainerKind::IsoBmff:
            c.seek_info = SourceCaps::SeekInfo::Scrubbing;
            // frag.mp4: thinning and reverse refused.
            c.thin = c.reverse = !info.fragmented;
            break;
        case ContainerKind::Adts:
            c.source_attributes = false;
            break;
        case ContainerKind::MpegAudio:
            c.checks_at_call = true;
            c.ex = false;
            c.source_attributes = false;
            c.seek_info = SourceCaps::SeekInfo::RateControl;
            c.reverse = false;
            break;
        case ContainerKind::Wave:
            c.source_attributes = false;
            c.reverse = false;
            break;
        default: break;
    }
    return c;
}

/// IMFPresentationDescriptor : IMFAttributes (33 slots) and
/// IMFStreamDescriptor : IMFAttributes, for a guest-implemented descriptor.
constexpr u32 kPdGetStreamDescriptorCount = 33, kPdGetStreamDescriptorByIndex = 34, kSdGetStreamIdentifier = 33;

/// A guest out pointer for the host's use of a guest-facing factory.
struct Out {
    MfRuntime& rt;
    GuestAddr at;
    explicit Out(MfRuntime& r) : rt(r), at(r.task_alloc(8)) {}
    ~Out() { rt.task_free(at); }
};

}  // namespace

// ============================================================================
// MfMediaSourceObject
// ============================================================================

MfMediaSourceObject::MfMediaSourceObject(MfPlatManager& mgr, std::unique_ptr<vitreo::media::IDemuxer> demuxer,
                                         std::unique_ptr<MfByteSource> bytes)
    : m_mgr(mgr), m_rt(mgr.runtime()), m_demux(std::move(demuxer)), m_bytes(std::move(bytes)) {}

MfMediaSourceObject::~MfMediaSourceObject() = default;

u32 MfMediaSourceObject::create(MfPlatManager& mgr, Marshaler& m, std::unique_ptr<vitreo::media::IDemuxer> demuxer,
                                std::unique_ptr<MfByteSource> bytes, std::shared_ptr<MfMediaSourceObject>& out,
                                GuestAddr& out_cell) {
    out_cell = 0;
    auto src = std::make_shared<MfMediaSourceObject>(mgr, std::move(demuxer), std::move(bytes));
    const GuestAddr cell = mgr.runtime().table.create(m, src, MfIface::MediaSourceEx);
    if (cell == 0) {
        src->finish_shutdown(m);
        return E_OUTOFMEMORY_;
    }
    if (const u32 hr = src->init(m); failed(hr)) {
        (void)src->shutdown(m);
        (void)mgr.runtime().table.release(m, cell);
        return hr;
    }
    out = src;
    out_cell = cell;
    return S_OK_;
}

u32 MfMediaSourceObject::open(MfPlatManager& mgr, Marshaler& m, GuestAddr byte_stream, vitreo::media::ContainerKind kind,
                              std::shared_ptr<MfMediaSourceObject>& out, GuestAddr& out_cell) {
    out_cell = 0;
    auto bytes = std::make_unique<MfByteSource>(mgr.byte_streams(), m, byte_stream);
    if (failed(bytes->open_hr())) {
        const u32 hr = bytes->open_hr();
        bytes->close(m, false);
        return hr;
    }
    std::unique_ptr<vitreo::media::IDemuxer> dmx;
    DemuxStatus st = DemuxStatus::InvalidFormat;
    {
        MfByteSource::Binding bind(*bytes, m);
        if (kind == ContainerKind::Unknown) kind = vitreo::media::sniff_container(*bytes);
        if (kind != ContainerKind::Unknown) st = vitreo::media::open_demuxer(kind, *bytes, dmx);
    }
    u32 hr = S_OK_;
    switch (st) {
        case DemuxStatus::Ok: break;
        case DemuxStatus::Unsupported: hr = 0x80004005u; break;            // E_FAIL
        case DemuxStatus::NotSeekable: hr = 0xC00D36EEu; break;            // MF_E_BYTESTREAM_NOT_SEEKABLE
        case DemuxStatus::IoError: hr = failed(bytes->last_hr()) ? bytes->last_hr() : 0x80004005u; break;
        default: hr = 0xC00D36C4u; break;                                  // MF_E_UNSUPPORTED_BYTESTREAM_TYPE
    }
    // The MP3 handler meeting a short read reports the end of the stream
    // (recorded "probe stream 1-byte reads mp3_44s.mp3 -> c00d3e84"; the
    // other handlers c00d36c4).
    if (hr == 0xC00D36C4u && kind == ContainerKind::MpegAudio && bytes->short_reads() > 0) hr = 0xC00D3E84u;
    // The MP3 source parses MPEG-1/2 Layer III only.
    if (hr == S_OK_ && kind == ContainerKind::MpegAudio && !dmx->info().tracks.empty() &&
        dmx->info().tracks[0].format_tag != 0x55)
        hr = 0xC00D36C4u;
    if (hr != S_OK_) {
        dmx.reset();
        bytes->close(m, false);
        return hr;
    }
    return create(mgr, m, std::move(dmx), std::move(bytes), out, out_cell);
}

u32 MfMediaSourceObject::init(Marshaler& m) {
    m_profile = mf_container_profile(m_demux->info());
    {
        Out o(m_rt);
        if (o.at == 0) return E_OUTOFMEMORY_;
        if (const u32 hr = m_mgr.queues().allocate_serial(m, kQueueStandard, o.at); failed(hr)) return hr;
        m_work_queue = m.read_u32(o.at).value_or(0);
        if (const u32 hr = m_mgr.events().create_queue(m, o.at); failed(hr)) return hr;
        m_queue_cell = static_cast<GuestAddr>(m.read_ptr(o.at).value_or(0));
        auto q = m_rt.table.find_as<MfEventQueueObject>(m_queue_cell);
        if (!q) return E_OUTOFMEMORY_;
        std::lock_guard<std::mutex> ql(m_queue_mu);
        m_queue = std::move(q);
    }
    m_source_attrs = std::make_shared<MfAttributeObject>(m_rt);
    m_source_attrs_cell = m_rt.table.create(m, m_source_attrs, MfIface::Attributes);
    if (m_source_attrs_cell == 0) return E_OUTOFMEMORY_;

    const auto& info = m_demux->info();
    // The byte stream's length and modification time for the PD.
    std::optional<std::vector<u8>> modified;
    if (auto own = m_rt.table.find_as<MfByteStreamObject>(m_bytes->stream())) {
        if (auto it = own->attrs.get(mfsrc::MF_BYTESTREAM_LAST_MODIFIED_TIME); it && !it->blob.empty())
            modified = it->blob;
    }
    const mfconv::Items pd_items = mf_pd_items(info, m_profile, m_bytes->length(), modified);

    std::vector<MfPresentationDescriptorObject::Stream> pd_streams;
    const auto order = mf_stream_order(info);
    for (usize i = 0; i < order.size(); ++i) {
        const vitreo::media::TrackInfo& t = info.tracks[order[i]];
        auto type = std::make_shared<MfMediaTypeObject>(m_rt);
        set_all(m, type->attrs, mf_track_type_items(info, t));
        const GuestAddr type_cell = m_rt.table.create(m, type, MfIface::MediaType);
        if (type_cell == 0) return E_OUTOFMEMORY_;
        auto sd = std::make_shared<MfStreamDescriptorObject>(m_rt, static_cast<u32>(i + 1),
                                                             std::vector<GuestAddr>{type_cell});
        set_all(m, sd->attrs, mf_sd_items(info, t));
        if (m_profile.sets_current_type) {
            m_rt.add_ref(m, type_cell);
            sd->adopt_current(type_cell);
        }
        const GuestAddr sd_cell = m_rt.table.create(m, sd, MfIface::StreamDescriptor);
        if (sd_cell == 0) {
            (void)m_rt.table.release(m, type_cell);
            return E_OUTOFMEMORY_;
        }
        StreamSlot s;
        s.sd_id = static_cast<u32>(i + 1);
        s.track = order[i];
        s.sd = sd_cell;
        s.policy = mf_sample_policy(info, t);
        m_streams.push_back(std::move(s));
        m_rt.add_ref(m, sd_cell);
        pd_streams.push_back({sd_cell, true});  // recorded "selected=1" for every stream
    }
    auto pd = std::make_shared<MfPresentationDescriptorObject>(m_rt, std::move(pd_streams));
    set_all(m, pd->attrs, pd_items);
    m_pd = m_rt.table.create(m, pd, MfIface::PresentationDescriptor);
    return m_pd ? S_OK_ : E_OUTOFMEMORY_;
}

std::optional<MfIface> MfMediaSourceObject::query(const MfGuid& iid) const {
    const SourceCaps c = caps_for(m_demux->info());
    if (iid == mfsrc::kIidIMFMediaSource || iid == mfsrc::kIidIMFMediaEventGenerator) return MfIface::MediaSourceEx;
    if (iid == mfsrc::kIidIMFMediaSourceEx && c.ex) return MfIface::MediaSourceEx;
    if (iid == mfsrc::kIidIMFGetService) return MfIface::GetService;
    if (iid == mfsrc::kIidIMFRateSupport) return MfIface::RateSupport;
    if (iid == mfsrc::kIidIMFRateControl) return MfIface::RateControl;
    // IPropertyStore (shell metadata) is answered by Windows' sources and is
    // not here: a known deviation.
    return std::nullopt;
}

std::optional<u32> MfMediaSourceObject::query_forward(Marshaler& m, const MfGuid& iid, GuestAddr riid,
                                                      GuestAddr out) {
    // Recorded "source QI IMFAttributes -> 00000000" (not for MP3): the
    // source attribute store (GetSourceAttributes' object).
    if (iid != mfsrc::kIidIMFAttributes || !caps_for(m_demux->info()).ex) return std::nullopt;
    (void)riid;
    if (out == 0) return E_POINTER_;
    if (m_source_attrs_cell == 0) {
        (void)m.write_ptr(out, 0);
        return E_NOINTERFACE_;
    }
    (void)m_rt.table.add_ref(m_source_attrs_cell);
    return m.write_ptr(out, m_source_attrs_cell).is_ok() ? S_OK_ : E_POINTER_;
}

MfMediaSourceObject::State MfMediaSourceObject::state() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_state;
}

std::shared_ptr<MfMediaStreamObject> MfMediaSourceObject::stream(u32 sd_id) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& s : m_streams)
        if (s.sd_id == sd_id) return s.stream;
    return nullptr;
}

u32 MfMediaSourceObject::characteristics(u32& out) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_state == State::Shutdown) return MF_E_SHUTDOWN_;
    out = m_profile.characteristics;
    return S_OK_;
}

u32 MfMediaSourceObject::create_presentation_descriptor(Marshaler& m, GuestAddr& out_pd) {
    out_pd = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_state == State::Shutdown) return MF_E_SHUTDOWN_;
    }
    // Learn IMFMediaSource::CreatePresentationDescriptor: a copy (the
    // stream descriptors are shared, the selection is the copy's own).
    auto own = m_rt.table.find_as<MfPresentationDescriptorObject>(m_pd);
    if (!own) return MF_E_SHUTDOWN_;
    auto streams = own->streams();
    for (auto& s : streams) m_rt.add_ref(m, s.sd);
    auto pd = std::make_shared<MfPresentationDescriptorObject>(m_rt, std::move(streams));
    set_all(m, pd->attrs, own->attrs.items());
    out_pd = m_rt.table.create(m, pd, MfIface::PresentationDescriptor);
    return out_pd ? S_OK_ : E_OUTOFMEMORY_;
}

u32 MfMediaSourceObject::read_selection(Marshaler& m, GuestAddr pd, std::vector<std::pair<u32, bool>>& out) {
    out.clear();
    if (pd == 0) {
        // Recorded "Start(NULL pd) -> 00000000": the current selection.
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& s : m_streams) out.emplace_back(s.sd_id, true);
        return S_OK_;
    }
    if (auto own = m_rt.table.find_as<MfPresentationDescriptorObject>(pd)) {
        for (const auto& s : own->streams()) {
            auto sd = m_rt.table.find_as<MfStreamDescriptorObject>(s.sd);
            if (sd) out.emplace_back(sd->id(), s.selected);
        }
        return S_OK_;
    }
    // A guest-implemented descriptor (vtable calls; no lock held).
    const GuestAddr cnt = m_rt.task_alloc(16);
    if (cnt == 0) return E_OUTOFMEMORY_;
    (void)m.write_u32(cnt, 0);
    const u64 a[2] = {pd, cnt};
    u32 hr = m_rt.call(m, pd, kPdGetStreamDescriptorCount, a, 2);
    const u32 n = failed(hr) ? 0 : m.read_u32(cnt).value_or(0);
    for (u32 i = 0; i < n && i < 64 && !failed(hr); ++i) {
        const GuestAddr sel = cnt, psd = cnt + 8;
        (void)m.write_ptr(psd, 0);
        const u64 b[4] = {pd, i, sel, psd};
        hr = m_rt.call(m, pd, kPdGetStreamDescriptorByIndex, b, 4);
        if (failed(hr)) break;
        const bool selected = m.read_u32(sel).value_or(0) != 0;
        const GuestAddr sd = static_cast<GuestAddr>(m.read_ptr(psd).value_or(0));
        u32 id = 0;
        if (auto own_sd = m_rt.table.find_as<MfStreamDescriptorObject>(sd)) {
            id = own_sd->id();
        } else if (sd) {
            const u64 c[2] = {sd, sel};
            if (!failed(m_rt.call(m, sd, kSdGetStreamIdentifier, c, 2))) id = m.read_u32(sel).value_or(0);
        }
        if (sd) (void)m_rt.release(m, sd);
        out.emplace_back(id, selected);
    }
    m_rt.task_free(cnt);
    return failed(hr) ? hr : S_OK_;
}

u32 MfMediaSourceObject::put(Marshaler& m, std::function<void(Marshaler&, MfMediaSourceObject&)> job) {
    std::weak_ptr<MfMediaSourceObject> weak = weak_from_this();
    return m_mgr.queues().put_host(m, m_work_queue, [weak, job = std::move(job)](Marshaler& wm) {
        if (auto self = weak.lock()) job(wm, *self);
    });
}

u32 MfMediaSourceObject::start(Marshaler& m, GuestAddr pd, const MfGuid& time_format, const Item& at) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_state == State::Shutdown) return MF_E_SHUTDOWN_;
    }
    // Learn: GUID_NULL (or NULL, recorded "Start(NULL time format) -> 0") is
    // 100 ns units; any other format is refused at once.
    if (!(time_format == MfGuid{})) return MF_E_UNSUPPORTED_TIME_FORMAT_;
    if (caps_for(m_demux->info()).checks_at_call) {
        if (pd == 0) return E_POINTER_;
        if (at.vt != VT_EMPTY_ && at.vt != VT_I8_) return MF_E_UNSUPPORTED_TIME_FORMAT_;
        if (at.vt == VT_I8_ && i8_of(at) > m_demux->info().duration_hns) return 0xC00D36B2u;  // MF_E_INVALIDREQUEST
    }
    StartJob job;
    job.at = at;
    if (const u32 hr = read_selection(m, pd, job.selection); failed(hr)) return hr;
    return put(m, [job](Marshaler& wm, MfMediaSourceObject& self) { self.run_start(wm, job); });
}

void MfMediaSourceObject::run_start(Marshaler& m, const StartJob& job) {
    const Item& at = job.at;
    // A value other than VT_EMPTY / VT_I8 fails asynchronously, with the
    // value echoed (recorded "MESourceStarted[80070057 VT_I4=0]") and
    // nothing changed.
    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_state == State::Shutdown) return;
    const State before = m_state;
    const bool seek_kind = before != State::Stopped && at.vt == VT_I8_;
    if (at.vt != VT_EMPTY_ && at.vt != VT_I8_) {
        lock.unlock();
        queue(m, events_ref(), seek_kind ? mfsrc::kMeSourceSeeked : mfsrc::kMeSourceStarted, E_INVALIDARG_, at);
        return;
    }
    // Position: VT_EMPTY from stopped = 0 (recorded VT_I8=0 in the event);
    // VT_EMPTY while paused / running = continue (event value VT_EMPTY);
    // VT_I8 = that time (negative accepted and delivered from 0, recorded
    // "MESourceStarted[00000000 VT_I8=-1]").
    const bool reposition = at.vt == VT_I8_ || before == State::Stopped;
    const i64 position = at.vt == VT_I8_ ? i8_of(at) : 0;
    Item event_value = at.vt == VT_I8_ ? at : (before == State::Stopped ? item_i8(0) : item_empty());
    Item stream_value = event_value;
    if (caps_for(m_demux->info()).checks_at_call) {
        // MP3: the source event carries the request as given (VT_EMPTY from
        // stopped) and a seek reports VT_EMPTY on both; a start from stopped
        // reports the position on the stream.
        event_value = seek_kind ? item_empty() : at;
        stream_value = seek_kind ? item_empty() : (before == State::Stopped ? item_i8(position) : item_empty());
    }
    const bool fragmented = m_demux->info().fragmented;
    // The WAVE source reads the position as unsigned: a negative start is
    // past the end ("-- pcm16.wav Start(VT_I8 -1) source: ... MESourceStarted
    // [00000000 VT_I8=-1] MEEndOfPresentation"); the MPEG-4 and MP3 sources
    // start such a request at 0.
    const bool past_end_negative = m_demux->info().kind == ContainerKind::Wave && position < 0;
    {
        // No stream selected: the start fails asynchronously and nothing
        // changes (mf_m6_session_probe "v.mp4 Start(its only stream
        // deselected) -> 00000000", "MESourceStarted[80070057 VT_I8 0]", then
        // "Start(VT_I8 0) fresh" is a start, not a seek).
        bool any = false;
        for (const auto& [id, selected] : job.selection) any = any || selected;
        if (!any) {
            lock.unlock();
            queue(m, events_ref(), seek_kind ? mfsrc::kMeSourceSeeked : mfsrc::kMeSourceStarted, E_INVALIDARG_,
                  event_value);
            return;
        }
    }
    if (reposition) {
        const i64 dur = m_demux->info().duration_hns;
        // The fragmented-file source takes any time and ends its streams
        // ("-- frag.mp4 Start(beyond) source: ... MESourceSeeked[00000000
        // VT_I8=100000000] MEEndOfPresentation MEEndOfPresentation").
        if (position > dur && dur > 0 && !fragmented) {
            // Recorded "Start(VT_I8 beyond duration) -> 0" then
            // "MESourceSeeked[c00d36e5 VT_I8=100000000]", streams silent.
            // The streams are left at the end: the next request answers
            // MEEndOfStream, then MEEndOfPresentation ("== Source buffers"
            // v1080.mp4: "MESourceSeeked[c00d36e5] MEEndOfPresentation",
            // stream "MEStreamStarted MEEndOfStream").
            (void)m_demux->seek(dur);
            for (auto& s : m_streams) s.carry.reset();
            lock.unlock();
            queue(m, events_ref(), seek_kind ? mfsrc::kMeSourceSeeked : mfsrc::kMeSourceStarted,
                  MF_E_OUT_OF_RANGE_, at);
            return;
        }
    }

    // Selection: streams deselected are shut down and replaced on their next
    // selection (recorded "MENewStream(1,other)").
    struct Note {
        u32 index;
        bool is_new;
    };
    std::vector<Note> notes;
    std::vector<std::shared_ptr<MfMediaStreamObject>> retired;
    std::vector<GuestAddr> retired_cells;
    for (u32 i = 0; i < m_streams.size(); ++i) {
        StreamSlot& s = m_streams[i];
        bool selected = false;
        for (const auto& [id, sel] : job.selection)
            if (id == s.sd_id) selected = sel;
        if (!selected) {
            if (s.stream) retired.push_back(std::move(s.stream));
            if (s.stream_cell) retired_cells.push_back(s.stream_cell);
            s.stream_cell = 0;
            s.active = false;
            continue;
        }
        bool is_new = false;
        if (!s.stream) {
            auto st = std::make_shared<MfMediaStreamObject>(m_rt, weak_from_this(), s.sd_id, s.sd, nullptr, 0);
            lock.unlock();
            Out o(m_rt);
            GuestAddr qcell = 0;
            if (o.at && !failed(m_mgr.events().create_queue(m, o.at)))
                qcell = static_cast<GuestAddr>(m.read_ptr(o.at).value_or(0));
            {
                auto q = m_rt.table.find_as<MfEventQueueObject>(qcell);
                std::lock_guard<std::mutex> ql(st->m_queue_mu);
                st->m_queue = std::move(q);
            }
            st->m_queue_cell = qcell;
            m_rt.add_ref(m, s.sd);
            const GuestAddr cell = m_rt.table.create(m, st, MfIface::MediaStream);
            // The stream holds its source (recorded "source refcount held by a stream").
            const GuestAddr src_cell = m_rt.table.primary_cell(*this);
            if (src_cell) (void)m_rt.table.add_ref(src_cell);
            st->m_source_cell = src_cell;
            lock.lock();
            if (m_state == State::Shutdown) {
                lock.unlock();
                st->detach(m);
                if (cell) (void)m_rt.table.release(m, cell);
                return;
            }
            s.stream = st;
            s.stream_cell = cell;
            is_new = true;
        }
        s.active = true;
        if (reposition) {
            s.ended = false;
            s.carry.reset();
            s.first_after_start = true;
            s.groups = 0;
        }
        notes.push_back({i, is_new});
    }
    if (reposition) {
        (void)m_demux->seek(std::max<i64>(position, 0));
        // A start at or past the end ends every stream at once, without a
        // request ("-- pcm16.wav ... seek 0.5 s source: ... MESourceSeeked
        // ... MEEndOfPresentation", stream "MEStreamSeeked ... MEEndOfStream").
        const i64 dur = m_demux->info().duration_hns;
        for (auto& s : m_streams) s.ended = past_end_negative || (dur > 0 && position >= dur);
        m_seek_base = position;
    }
    m_state = State::Started;
    const bool seeked = seek_kind;
    std::vector<std::pair<std::shared_ptr<MfMediaStreamObject>, bool>> events;
    for (const auto& n : notes) events.emplace_back(m_streams[n.index].stream, n.is_new);
    lock.unlock();

    for (auto& r : retired) r->detach(m);
    for (GuestAddr c : retired_cells) (void)m_rt.table.release(m, c);
    // Recorded order: MENewStream / MEUpdatedStream per stream (value = the
    // stream), then MESourceStarted / MESourceSeeked, then per stream
    // MEStreamStarted / MEStreamSeeked.
    for (const auto& [st, is_new] : events) {
        const GuestAddr cell = m_rt.table.primary_cell(*st);
        queue(m, events_ref(), is_new ? mfsrc::kMeNewStream : mfsrc::kMeUpdatedStream, S_OK_, item_unknown(cell));
    }
    queue(m, events_ref(), seeked ? mfsrc::kMeSourceSeeked : mfsrc::kMeSourceStarted, S_OK_, event_value);
    for (const auto& [st, is_new] : events)
        queue(m, st->events_ref(), seeked ? mfsrc::kMeStreamSeeked : mfsrc::kMeStreamStarted, S_OK_, stream_value);
    // Streams at their end report it again on every start ("resume ...
    // MEStreamStarted ... MEEndOfStream" at the end of pcm16.wav).
    bool any_ended = false, all_ended = !events.empty();
    for (const auto& n : notes) {
        const StreamSlot& s = m_streams[n.index];
        if (s.ended) {
            any_ended = true;
            queue(m, s.stream->events_ref(), mfsrc::kMeEndOfStream, S_OK_, item_empty());
            // The fragmented-file source reports the end of the presentation
            // once per ended stream (recorded twice for frag.mp4's two).
            if (fragmented) queue(m, events_ref(), mfsrc::kMeEndOfPresentation, S_OK_, item_empty());
        } else {
            all_ended = false;
        }
    }
    if (any_ended && all_ended && !fragmented)
        queue(m, events_ref(), mfsrc::kMeEndOfPresentation, S_OK_, item_empty());
    pump(m);
}

u32 MfMediaSourceObject::stop(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_state == State::Shutdown) return MF_E_SHUTDOWN_;
    }
    return put(m, [](Marshaler& wm, MfMediaSourceObject& self) {
        std::vector<std::shared_ptr<MfMediaStreamObject>> streams;
        std::vector<GuestAddr> tokens;
        {
            std::lock_guard<std::mutex> lock(self.m_mutex);
            if (self.m_state == State::Shutdown) return;
            self.m_state = State::Stopped;
            for (auto& s : self.m_streams) {
                // Learn "Writing a Custom Media Source": Stop drops the
                // pending requests (their tokens are released, no event).
                for (GuestAddr t : s.requests) tokens.push_back(t);
                s.requests.clear();
                s.carry.reset();
                if (s.active && s.stream) streams.push_back(s.stream);
            }
        }
        for (GuestAddr t : tokens) (void)self.m_rt.release(wm, t);
        self.queue(wm, self.events_ref(), mfsrc::kMeSourceStopped, S_OK_, item_empty());
        for (auto& st : streams) self.queue(wm, st->events_ref(), mfsrc::kMeStreamStopped, S_OK_, item_empty());
    });
}

u32 MfMediaSourceObject::pause(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_state == State::Shutdown) return MF_E_SHUTDOWN_;
        if (caps_for(m_demux->info()).checks_at_call && m_state != State::Started)
            return MF_E_INVALID_STATE_TRANSITION_;
    }
    return put(m, [](Marshaler& wm, MfMediaSourceObject& self) {
        std::vector<std::shared_ptr<MfMediaStreamObject>> streams;
        u32 status = S_OK_;
        {
            std::lock_guard<std::mutex> lock(self.m_mutex);
            if (self.m_state == State::Shutdown) return;
            // Recorded: from stopped or paused, S_OK and
            // MESourcePaused[c00d3e82] with no stream event.
            if (self.m_state != State::Started) {
                status = MF_E_INVALID_STATE_TRANSITION_;
            } else {
                self.m_state = State::Paused;
                for (auto& s : self.m_streams)
                    if (s.active && s.stream) streams.push_back(s.stream);
            }
        }
        self.queue(wm, self.events_ref(), mfsrc::kMeSourcePaused, status, item_empty());
        for (auto& st : streams) self.queue(wm, st->events_ref(), mfsrc::kMeStreamPaused, S_OK_, item_empty());
    });
}

u32 MfMediaSourceObject::shutdown(Marshaler& m) {
    std::vector<std::shared_ptr<MfMediaStreamObject>> streams;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_state == State::Shutdown) return S_OK_;  // recorded "Shutdown twice -> 00000000"
        m_state = State::Shutdown;
        for (auto& s : m_streams)
            if (s.stream) streams.push_back(s.stream);
    }
    // Waiters on the queues are released at once and every stream method
    // fails MF_E_SHUTDOWN from here (recorded "after Shutdown stream 0
    // GetStreamDescriptor -> c00d3e85"); a read in flight on the serial
    // queue completes and queues nothing (every job checks the state).
    if (auto q = events_ref()) (void)q->shutdown(m);
    for (auto& st : streams) st->detach(m);
    // The byte stream is closed and the streams released by the last item
    // of the serial queue, after anything in flight.
    const u32 hr = put(m, [](Marshaler& wm, MfMediaSourceObject& self) { self.finish_shutdown(wm); });
    if (failed(hr)) finish_shutdown(m);  // the queue is gone (platform shut down): close here
    (void)m_mgr.queues().unlock(m_work_queue);
    return S_OK_;
}

void MfMediaSourceObject::finish_shutdown(Marshaler& m) {
    std::vector<GuestAddr> release;
    std::vector<std::shared_ptr<MfMediaStreamObject>> streams;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_closed) return;
        m_closed = true;
        m_state = State::Shutdown;
        for (auto& s : m_streams) {
            for (GuestAddr t : s.requests) release.push_back(t);
            s.requests.clear();
            if (s.stream) streams.push_back(std::move(s.stream));
            if (s.stream_cell) release.push_back(s.stream_cell);
            s.stream_cell = 0;
            if (s.sd) release.push_back(s.sd);
            s.sd = 0;
        }
        if (m_pd) release.push_back(m_pd);
        m_pd = 0;
        if (m_source_attrs_cell) release.push_back(m_source_attrs_cell);
        m_source_attrs_cell = 0;
        if (m_d3d_manager) release.push_back(m_d3d_manager);
        m_d3d_manager = 0;
    }
    for (auto& st : streams) st->detach(m);
    // Recorded: a source's Shutdown closes the byte stream.
    if (m_bytes) m_bytes->close(m, true);
    for (GuestAddr p : release) (void)m_rt.release(m, p);
}

void MfMediaSourceObject::on_final_release(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_state != State::Shutdown) m_state = State::Shutdown;
    }
    if (auto q = events_ref()) (void)q->shutdown(m);
    finish_shutdown(m);
    if (m_queue_cell) (void)m_rt.release(m, m_queue_cell);
    m_queue_cell = 0;
    std::shared_ptr<MfEventQueueObject> gone;
    {
        std::lock_guard<std::mutex> lock(m_queue_mu);
        gone.swap(m_queue);  // a delivery in flight holds its own reference
    }
    if (m_work_queue) (void)m_mgr.queues().unlock(m_work_queue);
    m_work_queue = 0;
}

void MfMediaSourceObject::queue(Marshaler& m, const std::shared_ptr<MfEventQueueObject>& q, u32 type, u32 status, const Item& value) {
    if (!q) return;
    const GuestAddr ev = m_mgr.events().new_event(m, type, MfGuid{}, status, value);
    if (ev == 0) return;
    (void)q->queue_event(m, ev);
    (void)m_rt.table.release(m, ev);
}

// ---------------------------------------------------------------- samples

GuestAddr MfMediaSourceObject::next_sample(Marshaler& m, StreamSlot& s) {
    // On the serial queue only (the demuxer and the byte source are used
    // from here and nowhere else).
    MfByteSource::Binding bind(*m_bytes, m);
    std::vector<vitreo::media::Packet> group;
    i64 total = 0;
    for (;;) {
        vitreo::media::Packet p;
        if (s.carry) {
            p = std::move(*s.carry);
            s.carry.reset();
        } else if (m_demux->read(s.track, p) != DemuxStatus::Ok) {
            break;
        }
        if (s.policy.group_hns == 0) {
            group.push_back(std::move(p));
            break;
        }
        // Recorded ADTS / MPEG audio groups: frames while the group stays
        // within the limit ("#0 time=0 dur=9813318" = 46 ADTS frames).
        if (!group.empty() && total + p.duration_hns > s.policy.group_hns) {
            s.carry = std::move(p);
            break;
        }
        total += p.duration_hns;
        group.push_back(std::move(p));
    }
    if (group.empty()) return 0;

    Out o(m_rt);
    if (o.at == 0 || failed(m_mgr.samples().create(m, o.at))) return 0;
    const GuestAddr cell = static_cast<GuestAddr>(m.read_ptr(o.at).value_or(0));
    auto sample = m_mgr.samples().find(cell);
    if (!sample) return 0;

    const vitreo::media::Packet& first = group.front();
    i64 duration = 0;
    usize bytes = 0;
    for (const auto& p : group) {
        duration += p.duration_hns;
        bytes += p.data.size();
    }
    i64 time = first.pts_hns;
    // MPEG audio: the first sample after a seek is timed by its byte offset
    // over the average byte rate ("-- mp3_44s.mp3 after seek 0.5 s ...
    // time=4963125" = 7941 bytes / 16000 B/s), not the frame count.
    const vitreo::media::TrackInfo& tinfo = m_demux->info().tracks[s.track];
    if (m_demux->info().kind == ContainerKind::MpegAudio && s.groups == 0 && m_seek_base > 0 &&
        first.file_offset != ~0ull && tinfo.avg_bytes_per_sec)
        time = static_cast<i64>((first.file_offset - tinfo.data_offset) * 10'000'000 / tinfo.avg_bytes_per_sec);
    sample->set_sample_time(time);
    sample->set_sample_duration(duration);

    auto add_buffer = [&](const u8* data, usize n) {
        auto b = m_mgr.buffers().new_memory(m, static_cast<u32>(n), 16);
        if (!b) return;
        const GuestAddr bc = m_rt.table.create(m, b, MfIface::MediaBuffer);
        if (bc == 0) return;
        if (n) (void)m.memory().write_bytes(b->data(), reinterpret_cast<const Byte*>(data), n);
        (void)b->set_current_length(static_cast<u32>(n));
        sample->add_buffer(m, bc);
        (void)m_rt.table.release(m, bc);
    };
    // Buffers as the in-box sources hand them out: views of their 256 KiB
    // read blocks (the recorded "BR(0,262144)" reads), so a sample that
    // crosses a block boundary has one buffer per block ("ext51.wav #4 ...
    // len=57600 bufs=2", bytes 230468..288068).
    constexpr u64 kBlock = 262144;
    auto blocks_touched = [&](u64 offset, usize n) -> u64 {
        if (offset == ~0ull || n == 0) return 1;
        return (offset + n - 1) / kBlock - offset / kBlock + 1;
    };
    if (s.policy.split_nal_units && group.size() == 1 && !first.nalu_lengths.empty()) {
        // H.264 / HEVC: the prepended parameter sets in one buffer; then,
        // for a file sample inside one block, a start-code buffer and a
        // payload buffer per NAL unit ("bufs=5" for 2 + 2 NAL units, "bufs=2"
        // for 1), and for one that spans blocks the converted sample in one
        // buffer ("v1080.mp4 #0 len=264179 bufs=2"). A track with in-band
        // parameter sets has an empty first buffer on the first sample the
        // source ever delivers, not after a later start ("== Source
        // buffers": avc3.mp4 "start 0 ... #0 bufs=0,4,11,..." but "seek 0.5 s
        // ... #0 bufs=4,11,..." and "restart 0 ... #0 bufs=4,11,...").
        const auto& p = first;
        usize at = 0, k = 0;
        if (p.prepended_nalus) {
            usize n = 0;
            for (; k < p.prepended_nalus && k < p.nalu_lengths.size(); ++k) n += p.nalu_lengths[k];
            add_buffer(p.data.data(), n);
            at = n;
        } else if (!s.delivered_any && m_demux->info().tracks[s.track].parameter_sets_in_band) {
            add_buffer(nullptr, 0);
        }
        if (blocks_touched(p.file_offset, p.data.size() - at) > 1) {
            add_buffer(p.data.data() + at, p.data.size() - at);
        } else {
            for (; k < p.nalu_lengths.size() && at + p.nalu_lengths[k] <= p.data.size(); ++k) {
                const usize n = p.nalu_lengths[k];
                add_buffer(p.data.data() + at, std::min<usize>(4, n));
                if (n > 4) add_buffer(p.data.data() + at + 4, n - 4);
                at += n;
            }
        }
    } else {
        std::vector<u8> all;
        all.reserve(bytes);
        for (const auto& p : group) all.insert(all.end(), p.data.begin(), p.data.end());
        // One buffer per block the (contiguous) bytes lie in.
        const u64 off = first.file_offset;
        usize at = 0;
        if (off != ~0ull && blocks_touched(off, all.size()) > 1) {
            while (at < all.size()) {
                const u64 here = off + at;
                const usize n = static_cast<usize>(std::min<u64>(all.size() - at, kBlock - here % kBlock));
                add_buffer(all.data() + at, n);
                at += n;
            }
        } else {
            add_buffer(all.data(), all.size());
        }
    }

    // Attributes (recorded per container; MFSampleExtension_Token is set by
    // the caller, VT_UNKNOWN even for a NULL token).
    bool clean = false;
    switch (s.policy.clean) {
        case MfSamplePolicy::Clean::KeyPackets: clean = first.key; break;
        case MfSamplePolicy::Clean::FirstOnly: clean = s.groups == 0; break;
        case MfSamplePolicy::Clean::Never: clean = false; break;
    }
    if (clean) sample->attrs.set_u32(m, mfsrc::MFSampleExtension_CleanPoint, 1);
    if (s.policy.discontinuity && first.discontinuity) sample->attrs.set_u32(m, mfsrc::MFSampleExtension_Discontinuity, 1);
    if (first.has_dts) sample->attrs.set_u64(m, mfsrc::MFSampleExtension_DecodeTimestamp, static_cast<u64>(first.dts_hns));
    if (s.policy.split_nal_units && !first.nalu_lengths.empty()) {
        std::vector<u8> info;
        for (u32 len : first.nalu_lengths)
            for (int b = 0; b < 4; ++b) info.push_back(static_cast<u8>(len >> (8 * b)));
        sample->attrs.set_blob(m, mfsrc::MF_NALU_LENGTH_INFORMATION, std::move(info));
    }
    s.first_after_start = false;
    s.delivered_any = true;
    ++s.groups;
    return cell;
}

void MfMediaSourceObject::pump(Marshaler& m) {
    // Serve the queued requests of every running stream, in request order.
    for (;;) {
        StreamSlot* slot = nullptr;
        GuestAddr token = 0;
        std::shared_ptr<MfMediaStreamObject> st;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_state != State::Started) return;
            for (auto& s : m_streams) {
                if (s.active && s.stream && !s.requests.empty()) {
                    slot = &s;
                    break;
                }
            }
            if (!slot) return;
            token = slot->requests.front();
            slot->requests.pop_front();
            st = slot->stream;
        }
        // Learn "Writing a Custom Media Source" (DeliverSample): the queue's
        // reference (RequestSample's AddRef) moves to the sample's
        // MFSampleExtension_Token (an AddRef by the attribute store), then
        // the queue's reference is released. Recorded "token: in
        // sample=same addrefs=3 releases=3 ref=1" counts the probe's own
        // GetUnknown (a QueryInterface AddRef and its Release) too.
        const GuestAddr sample = slot->ended ? 0 : next_sample(m, *slot);
        if (sample == 0) {
            bool all_ended = true, newly = false;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_state == State::Shutdown) {
                    (void)m_rt.release(m, token);
                    return;
                }
                newly = !slot->ended;
                slot->ended = true;
                for (const auto& s : m_streams)
                    if (s.active && !s.ended) all_ended = false;
            }
            (void)m_rt.release(m, token);
            if (newly) {
                queue(m, st->events_ref(), mfsrc::kMeEndOfStream, S_OK_, item_empty());
                if (all_ended) queue(m, events_ref(), mfsrc::kMeEndOfPresentation, S_OK_, item_empty());
            }
            continue;
        }
        if (auto obj = m_mgr.samples().find(sample)) {
            Item tok = item_unknown(token);
            tok.key = mfsrc::MFSampleExtension_Token;
            obj->attrs.set(m, std::move(tok));
        }
        (void)m_rt.release(m, token);
        bool live = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            live = m_state != State::Shutdown;
        }
        if (live) queue(m, st->events_ref(), mfsrc::kMeMediaSample, S_OK_, item_unknown(sample));
        (void)m_rt.table.release(m, sample);
    }
}

// ---------------------------------------------------------------- rate and seek

u32 MfMediaSourceObject::slowest_rate(u32 direction, bool thin, float& out) const {
    (void)thin;
    const SourceCaps c = caps_for(m_demux->info());
    if (direction == mfsrc::kRateReverse && !c.reverse) return MF_E_REVERSE_UNSUPPORTED_;
    out = 0.0f;  // recorded "GetSlowestRate(...) -> 00000000 0" (rate 0 = scrubbing)
    return S_OK_;
}

u32 MfMediaSourceObject::fastest_rate(u32 direction, bool thin, float& out) const {
    const SourceCaps c = caps_for(m_demux->info());
    if (direction == mfsrc::kRateReverse && !c.reverse) return MF_E_REVERSE_UNSUPPORTED_;
    if (thin && !c.thin) return MF_E_THINNING_UNSUPPORTED_;
    out = direction == mfsrc::kRateReverse ? -1e6f : 1e6f;  // recorded "1e+06" / "-1e+06"
    return S_OK_;
}

u32 MfMediaSourceObject::is_rate_supported(bool thin, float rate, float& nearest) const {
    const SourceCaps c = caps_for(m_demux->info());
    nearest = rate;  // recorded "nearest=<rate>" in every row
    if (thin && !c.thin) return MF_E_UNSUPPORTED_RATE_;
    if (rate < 0 && !c.reverse) return MF_E_REVERSE_UNSUPPORTED_;
    if (rate > 1e6f || rate < -1e6f) return MF_E_UNSUPPORTED_RATE_;
    return S_OK_;
}

u32 MfMediaSourceObject::set_rate(Marshaler& m, bool thin, float rate) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_state == State::Shutdown) return MF_E_SHUTDOWN_;
    }
    float nearest = rate;
    if (const u32 hr = is_rate_supported(thin, rate, nearest); failed(hr)) return hr;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_thin = thin;
        m_rate = rate;
    }
    // Learn "Rate Control": MESourceRateChanged with the new rate (VT_R4).
    return put(m, [rate](Marshaler& wm, MfMediaSourceObject& self) {
        if (self.state() == State::Shutdown) return;
        self.queue(wm, self.events_ref(), mfsrc::kMeSourceRateChanged, S_OK_, item_r4(rate));
    });
}

u32 MfMediaSourceObject::get_rate(bool& thin, float& rate) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_state == State::Shutdown) return MF_E_SHUTDOWN_;
    thin = m_thin;
    rate = m_rate;
    return S_OK_;
}

u32 MfMediaSourceObject::nearest_key_frames(const MfGuid& fmt, const Item& at, i64& prev, i64& next) {
    if (!(fmt == MfGuid{})) return MF_E_UNSUPPORTED_TIME_FORMAT_;  // recorded "(bad format) -> c00d36c5"
    if (at.vt != VT_I8_) return E_INVALIDARG_;                      // recorded "(VT_I4) -> 80070057"
    const i64 t = i8_of(at);
    const auto& info = m_demux->info();
    if (info.kind != ContainerKind::IsoBmff || info.fragmented) {
        // frag.mp4: the time itself, also past the duration (no index).
        prev = next = t;
        return S_OK_;
    }
    if (t > info.duration_hns) return MF_E_OUT_OF_RANGE_;  // recorded "(1000000000) -> c00d36e5"
    i64 p = 0, n = 0;
    const DemuxStatus st = m_demux->nearest_key_frames(t, p, n);
    // Recorded: both are the key frame at or before the time
    // ("GetNearestKeyFrames(5000000) -> prev=4666666 next=4666666"), or the
    // first key frame when none is ("(0) -> prev=666666 next=666666").
    if (st == DemuxStatus::Ok) prev = next = p;
    else if (n > 0) prev = next = n;
    else return MF_E_OUT_OF_RANGE_;
    return S_OK_;
}

// ---------------------------------------------------------------- COM slots

u64 MfMediaSourceObject::call(MfIface iface, u32 slot, Marshaler& m) {
    switch (iface) {
        case MfIface::MediaSourceEx: return call_source(slot, m);
        case MfIface::GetService: return slot == 3 ? call_service(m) : E_NOTIMPL_;
        case MfIface::RateSupport: return call_rate_support(slot, m);
        case MfIface::RateControl: return call_rate_control(slot, m);
        case MfIface::SeekInfo: return call_seek_info(slot, m);
        default: return E_NOTIMPL_;
    }
}

u64 MfMediaSourceObject::call_source(u32 slot, Marshaler& m) {
    if (slot >= 3 && slot <= 6) {
        // IMFMediaEventGenerator = the event queue's GetEvent / BeginGetEvent /
        // EndGetEvent and QueueEventParamVar (same arguments).
        const auto q = events_ref();
        if (!q) return MF_E_SHUTDOWN_;
        return q->call(MfIface::MediaEventQueue, slot == 6 ? 7 : slot, m);
    }
    switch (slot) {
        case 7: {  // GetCharacteristics(DWORD*)
            u32 c = 0;
            const u32 hr = characteristics(c);
            if (failed(hr)) return hr;
            if (m.arg_ptr(1) == 0) return E_POINTER_;
            return m.write_u32(m.arg_ptr(1), c).is_ok() ? S_OK_ : E_POINTER_;
        }
        case 8: {  // CreatePresentationDescriptor(IMFPresentationDescriptor**)
            if (m.arg_ptr(1) == 0) return E_POINTER_;
            GuestAddr pd = 0;
            const u32 hr = create_presentation_descriptor(m, pd);
            (void)m.write_ptr(m.arg_ptr(1), pd);
            return hr;
        }
        case 9: {  // Start(pd, const GUID*, const PROPVARIANT*)
            if (state() == State::Shutdown) return MF_E_SHUTDOWN_;
            const GuestAddr pfmt = m.arg_ptr(2), pv = m.arg_ptr(3);
            if (pv == 0) return E_POINTER_;  // recorded "Start(NULL position) -> 80004003"
            MfGuid fmt{};
            if (pfmt && !MfAttributeStore::read_guid(m, pfmt, fmt)) return E_POINTER_;
            Item at;
            if (!MfAttributeStore::read_propvariant(m, pv, at)) return E_POINTER_;
            return start(m, m.arg_ptr(1), fmt, at);
        }
        case 10: return stop(m);
        case 11: return pause(m);
        case 12: return shutdown(m);
        case 13: case 14: {  // GetSourceAttributes(IMFAttributes**), GetStreamAttributes(DWORD, IMFAttributes**)
            if (state() == State::Shutdown) return MF_E_SHUTDOWN_;
            const GuestAddr out = m.arg_ptr(slot == 13 ? 1 : 2);
            if (out == 0) return E_POINTER_;
            if (slot == 14) {
                const u32 id = m.arg32(1);
                bool known = false;
                for (const auto& s : m_streams) known |= s.sd_id == id;
                if (!known) return MF_E_NOT_FOUND_;  // recorded "GetStreamAttributes(0) -> c00d36d5"
            }
            if (!caps_for(m_demux->info()).source_attributes) return E_NOTIMPL_;  // recorded ADTS / WAVE
            (void)m_rt.table.add_ref(m_source_attrs_cell);
            return m.write_ptr(out, m_source_attrs_cell).is_ok() ? S_OK_ : E_POINTER_;
        }
        case 15: {  // SetD3DManager(IUnknown*)
            const GuestAddr mgr = m.arg_ptr(1);
            if (mgr == 0) return E_INVALIDARG_;  // recorded "SetD3DManager(NULL) -> 80070057"
            const GuestAddr riid = m_rt.task_alloc(32);
            if (riid == 0) return E_OUTOFMEMORY_;
            (void)MfAttributeStore::write_guid(m, riid, mfsrc::kIidIMFDXGIDeviceManager);
            const u32 hr = m_rt.query(m, mgr, riid, riid + 16);
            const GuestAddr dm = failed(hr) ? 0 : static_cast<GuestAddr>(m.read_ptr(riid + 16).value_or(0));
            m_rt.task_free(riid);
            if (dm == 0) return E_NOINTERFACE_;
            GuestAddr old = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                old = m_d3d_manager;
                m_d3d_manager = dm;
            }
            if (old) (void)m_rt.release(m, old);
            return S_OK_;
        }
        default: return E_NOTIMPL_;
    }
}

u64 MfMediaSourceObject::call_service(Marshaler& m) {
    // GetService(REFGUID guidService, REFIID riid, LPVOID* ppv)
    const GuestAddr out = m.arg_ptr(3);
    if (out == 0) return E_POINTER_;
    (void)m.write_ptr(out, 0);
    if (state() == State::Shutdown) return MF_E_SHUTDOWN_;
    MfGuid service{}, iid{};
    if (!MfAttributeStore::read_guid(m, m.arg_ptr(1), service) || !MfAttributeStore::read_guid(m, m.arg_ptr(2), iid))
        return E_POINTER_;
    const SourceCaps c = caps_for(m_demux->info());
    MfIface cell_iface{};
    const bool rate = service == mfsrc::MF_RATE_CONTROL_SERVICE, scrub = service == MF_SCRUBBING_SERVICE;
    if (!rate && !scrub) return MF_E_UNSUPPORTED_SERVICE_;  // GUID_NULL, metadata, property handler (decision 11)
    const bool seek_here = (scrub && c.seek_info == SourceCaps::SeekInfo::Scrubbing) ||
                           (rate && c.seek_info == SourceCaps::SeekInfo::RateControl);
    if (iid == mfsrc::kIidIMFSeekInfo) {
        if (seek_here) cell_iface = MfIface::SeekInfo;
        // Recorded: "GetService(MF_RATE_CONTROL_SERVICE, IMFSeekInfo) -> 80004002"
        // (MP4), "(MF_SCRUBBING_SERVICE, IMFSeekInfo) -> c00d36ba" (audio).
        else return rate ? E_NOINTERFACE_ : MF_E_UNSUPPORTED_SERVICE_;
    } else if (rate && iid == mfsrc::kIidIMFRateSupport) {
        cell_iface = MfIface::RateSupport;
    } else if (rate && iid == mfsrc::kIidIMFRateControl) {
        cell_iface = MfIface::RateControl;
    } else {
        // "MFGetService(SCRUBBING, IMFRateSupport) -> c00d36ba"
        return scrub ? MF_E_UNSUPPORTED_SERVICE_ : E_NOINTERFACE_;
    }
    auto self = shared_from_this();
    const GuestAddr cell = m_rt.table.cell_for(m, self, cell_iface);
    if (cell == 0) return E_OUTOFMEMORY_;
    (void)m_rt.table.add_ref(cell);
    return m.write_ptr(out, cell).is_ok() ? S_OK_ : E_POINTER_;
}

u64 MfMediaSourceObject::call_rate_support(u32 slot, Marshaler& m) {
    switch (slot) {
        case 3: case 4: {  // GetSlowestRate / GetFastestRate(MFRATE_DIRECTION, BOOL fThin, float*)
            const GuestAddr out = m.arg_ptr(3);
            if (out == 0) return E_POINTER_;
            float r = 0;
            const u32 hr = slot == 3 ? slowest_rate(m.arg32(1), m.arg32(2) != 0, r)
                                     : fastest_rate(m.arg32(1), m.arg32(2) != 0, r);
            if (failed(hr)) return hr;  // recorded: *pflRate untouched ("-999")
            u32 bits = 0;
            std::memcpy(&bits, &r, 4);
            return m.write_u32(out, bits).is_ok() ? S_OK_ : E_POINTER_;
        }
        case 5: {  // IsRateSupported(BOOL fThin, float flRate, float* pflNearestSupportedRate)
            const float rate = m.arg_f32(2);
            float nearest = rate;
            const u32 hr = is_rate_supported(m.arg32(1) != 0, rate, nearest);
            if (const GuestAddr out = m.arg_ptr(3)) {
                u32 bits = 0;
                std::memcpy(&bits, &nearest, 4);
                (void)m.write_u32(out, bits);
            }
            return hr;
        }
        default: return E_NOTIMPL_;
    }
}

u64 MfMediaSourceObject::call_rate_control(u32 slot, Marshaler& m) {
    switch (slot) {
        case 3: return set_rate(m, m.arg32(1) != 0, m.arg_f32(2));  // SetRate(BOOL fThin, float flRate)
        case 4: {  // GetRate(BOOL* pfThin, float* pflRate); recorded "GetRate(NULL thin) -> 0"
            bool thin = false;
            float rate = 1;
            const u32 hr = get_rate(thin, rate);
            if (failed(hr)) return hr;
            if (const GuestAddr p = m.arg_ptr(1)) (void)m.write_u32(p, thin ? 1u : 0u);
            if (const GuestAddr p = m.arg_ptr(2)) {
                u32 bits = 0;
                std::memcpy(&bits, &rate, 4);
                (void)m.write_u32(p, bits);
            }
            return S_OK_;
        }
        default: return E_NOTIMPL_;
    }
}

u64 MfMediaSourceObject::call_seek_info(u32 slot, Marshaler& m) {
    if (slot != 3) return E_NOTIMPL_;
    // GetNearestKeyFrames(const GUID*, const PROPVARIANT*, PROPVARIANT* prev, PROPVARIANT* next)
    const GuestAddr pfmt = m.arg_ptr(1), pv = m.arg_ptr(2), pprev = m.arg_ptr(3), pnext = m.arg_ptr(4);
    if (pv == 0 || pprev == 0 || pnext == 0) return E_POINTER_;
    MfGuid fmt{};
    if (pfmt && !MfAttributeStore::read_guid(m, pfmt, fmt)) return E_POINTER_;
    Item at;
    if (!MfAttributeStore::read_propvariant(m, pv, at)) return E_POINTER_;
    i64 prev = 0, next = 0;
    const u32 hr = nearest_key_frames(fmt, at, prev, next);
    if (failed(hr)) return hr;  // recorded: both left VT_EMPTY
    (void)MfAttributeStore::write_propvariant(m_rt, m, pprev, item_i8(prev));
    (void)MfAttributeStore::write_propvariant(m_rt, m, pnext, item_i8(next));
    return S_OK_;
}

// ============================================================================
// MfMediaStreamObject
// ============================================================================

MfMediaStreamObject::MfMediaStreamObject(MfRuntime& rt, std::weak_ptr<MfMediaSourceObject> source, u32 sd_id,
                                         GuestAddr sd, std::shared_ptr<MfEventQueueObject> queue, GuestAddr queue_cell)
    : m_rt(rt), m_source(std::move(source)), m_sd_id(sd_id), m_sd(sd), m_queue(std::move(queue)),
      m_queue_cell(queue_cell) {}

std::optional<MfIface> MfMediaStreamObject::query(const MfGuid& iid) const {
    if (iid == mfsrc::kIidIMFMediaStream || iid == mfsrc::kIidIMFMediaEventGenerator) return MfIface::MediaStream;
    return std::nullopt;
}

void MfMediaStreamObject::detach(Marshaler& m) {
    GuestAddr src = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_detached) return;
        m_detached = true;
        src = m_source_cell;
        m_source_cell = 0;
    }
    if (auto q = events_ref()) (void)q->shutdown(m);
    if (src) (void)m_rt.table.release(m, src);
}

void MfMediaStreamObject::on_final_release(Marshaler& m) {
    detach(m);
    if (m_queue_cell) (void)m_rt.release(m, m_queue_cell);
    m_queue_cell = 0;
    std::shared_ptr<MfEventQueueObject> gone;
    {
        std::lock_guard<std::mutex> lock(m_queue_mu);
        gone.swap(m_queue);  // a delivery in flight holds its own reference
    }
    if (m_sd) (void)m_rt.release(m, m_sd);
    m_sd = 0;
}

u32 MfMediaStreamObject::request_sample(Marshaler& m, GuestAddr token) {
    auto src = m_source.lock();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_detached || !src) return MF_E_SHUTDOWN_;  // recorded "deselected stream RequestSample -> c00d3e85"
    }
    bool run = false;
    {
        std::lock_guard<std::mutex> lock(src->m_mutex);
        if (src->m_state == MfMediaSourceObject::State::Shutdown) return MF_E_SHUTDOWN_;
        MfMediaSourceObject::StreamSlot* slot = nullptr;
        for (auto& s : src->m_streams)
            if (s.sd_id == m_sd_id && s.stream.get() == this) slot = &s;
        if (!slot || !slot->active) return MF_E_SHUTDOWN_;
        if (src->m_state == MfMediaSourceObject::State::Stopped) return MF_E_MEDIA_SOURCE_WRONGSTATE_;  // "after Stop -> c00d3e9b"
        if (slot->ended) return MF_E_END_OF_STREAM_;  // "after MEEndOfStream -> c00d3e84"
        slot->requests.push_back(token);
        run = src->m_state == MfMediaSourceObject::State::Started;
    }
    m_rt.add_ref(m, token);  // the queue's reference (Learn: RequestSample AddRefs the token)
    // Paused: queued, served after the restart (recorded "while paused delivered=0").
    if (run) return src->put(m, [](Marshaler& wm, MfMediaSourceObject& self) { self.pump(wm); });
    return S_OK_;
}

u64 MfMediaStreamObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    bool detached = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        detached = m_detached;
    }
    if (slot >= 3 && slot <= 6) {
        const auto q = events_ref();
        if (detached || !q) return MF_E_SHUTDOWN_;
        return q->call(MfIface::MediaEventQueue, slot == 6 ? 7 : slot, m);
    }
    switch (slot) {
        case 7: {  // GetMediaSource(IMFMediaSource**)
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_;
            GuestAddr src = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                src = m_source_cell;
                if (src) (void)m_rt.table.add_ref(src);
            }
            if (src == 0) {
                (void)m.write_ptr(out, 0);
                return MF_E_SHUTDOWN_;  // recorded "after Shutdown stream 0 GetMediaSource -> c00d3e85"
            }
            return m.write_ptr(out, src).is_ok() ? S_OK_ : E_POINTER_;
        }
        case 8: {  // GetStreamDescriptor(IMFStreamDescriptor**)
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_;
            if (detached) {
                (void)m.write_ptr(out, 0);
                return MF_E_SHUTDOWN_;
            }
            m_rt.add_ref(m, m_sd);
            return m.write_ptr(out, m_sd).is_ok() ? S_OK_ : E_POINTER_;
        }
        case 9: return request_sample(m, m.arg_ptr(1));
        default: return E_NOTIMPL_;
    }
}

}  // namespace vitreo::winapi::mfsrc
