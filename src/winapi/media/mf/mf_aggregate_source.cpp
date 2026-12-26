// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mf/mf_aggregate_source.hpp"

#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mf/mf_topology.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_descriptors.hpp"
#include "winapi/media/mfplat/mf_events.hpp"
#include "winapi/media/mfplat/mft_driver.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vitreo/com_iids.hpp>

namespace vitreo::winapi::inline mf {

namespace {

using Item = MfAttributeStore::Item;

// HRESULTs (winerror.h, mferror.h).
constexpr u32 kOk_ = 0;
constexpr u32 kNotImpl_ = 0x80004001u;
constexpr u32 kNoInterface_ = 0x80004002u;
constexpr u32 kPointer_ = 0x80004003u;
constexpr u32 kInvalidArg_ = 0x80070057u;
constexpr u32 kOutOfMemory_ = 0x8007000Eu;
constexpr u32 kShutdown_ = 0xC00D3E85u;
constexpr u32 kMultipleBegin_ = 0x000D36D8u;
// IMFTopology slots (mf_vtable_table.inc): GetNodeCount 36, GetSourceNodeCollection 41.
constexpr u32 kTopoGetNodeCount_ = 36, kTopoGetSourceNodeCollection_ = 41;
// The interface Windows' sequencer asks an appended topology for (recorded
// "QI({47bae55e-80da-4046-a454-90520b5bc9a4})"); an application topology
// does not answer it.
constexpr MfGuid kIidTopologyPrivate_ = mf_guid(0x47bae55e, 0x80da, 0x4046, 0xa4, 0x54, 0x90, 0x52, 0x0b, 0x5b, 0xc9, 0xa4);

// MediaEventType (mfobjects.h): MEExtendedType 2, MENewPresentation 0x71,
// MEEndOfPresentationSegment 0xda, MESequencerSourceTopologyUpdated 0xde.
using mfsession::kMEExtendedType;
using mfsession::kMENewPresentation;
using mfsession::kMEEndOfPresentationSegment;
using mfsession::kMESequencerSourceTopologyUpdated;

// The extended type of the MEExtendedType DeleteTopology of the playing
// segment posts (recorded "sequencer offset event MEExtendedType -> 00000000
// extended=00000000 {26bfb9e6-7b3f-4feb-b1ba-161c5155be58} value=VT_EMPTY
// attributes=0"; absent without the deletion: "== Session sequencer without
// update").
constexpr MfGuid kSegmentDeletedExtType_ = mf_guid(0x26bfb9e6, 0x7b3f, 0x4feb, 0xb1, 0xba, 0x16, 0x1c, 0x51, 0x55, 0xbe, 0x58);

constexpr u16 kVtUi4_ = 19;

// PROPVARIANT types (wtypes.h).
constexpr u16 kVtI8_ = 20, kVtUnknown_ = 13, kVtEmpty_ = 0;

// Vtable slots (mfidl.h, mfobjects.h): IMFMediaEventGenerator GetEvent 3,
// BeginGetEvent 4, EndGetEvent 5, QueueEvent 6; IMFMediaSource
// GetCharacteristics 7, CreatePresentationDescriptor 8, Start 9, Stop 10,
// Pause 11, Shutdown 12; IMFMediaSourceEx GetSourceAttributes 13,
// GetStreamAttributes 14, SetD3DManager 15; IMFMediaStream
// GetStreamDescriptor 8, RequestSample 9; IMFCollection GetElementCount 3,
// GetElement 4; IMFAttributes GetUINT64 8, CopyAllItems 32;
// IMFPresentationDescriptor GetStreamDescriptorCount 33,
// GetStreamDescriptorByIndex 34, SelectStream 35, DeselectStream 36;
// IMFStreamDescriptor GetStreamIdentifier 33, GetMediaTypeHandler 34;
// IMFMediaEvent GetType 33, GetStatus 35, GetValue 36; IMFAsyncResult
// GetState 3; IMFGetService GetService 3; IMFRateSupport
// GetSlowestRate 3, GetFastestRate 4, IsRateSupported 5; IMFRateControl
// SetRate 3, GetRate 4; IMFAttributes GetUnknown 17.
enum : u32 {
    kBeginGetEvent = 4, kEndGetEvent = 5, kGetCharacteristics = 7, kCreatePd = 8, kStart = 9, kStop = 10, kPause = 11,
    kShutdownSlot = 12, kGetStreamAttributes = 14, kSetD3DManager = 15, kStreamGetSd = 8, kRequestSample = 9,
    kCollCount = 3, kCollGet = 4, kAttrGetUint64 = 8, kAttrCopyAll = 32, kPdCount = 33, kPdByIndex = 34, kPdSelect = 35,
    kPdDeselect = 36, kSdGetId = 33, kSdGetHandler = 34, kEvGetType = 33, kEvGetStatus = 35, kEvGetValue = 36,
    kResultGetState = 3, kGetService = 3, kRsSlowest = 3, kRsFastest = 4, kRsIsSupported = 5, kRcSetRate = 3,
    kAttrGetUnknown = 17,
};

// MFMEDIASOURCE_CHARACTERISTICS (mfidl.h).

constexpr u32 kCharIsLive = 0x1, kCharHasSlowSeek = 0x8, kCharMultiplePresentations = 0x10;

bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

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

/// One pointer out of @p slot (the out pointer last); 0 on failure.
u32 out_call(MfRuntime& rt, Marshaler& m, GuestAddr obj, u32 slot, std::initializer_list<u64> rest, GuestAddr& out) {
    out = 0;
    Tmp t(rt, 8);
    if (!t.at) return kOutOfMemory_;
    (void)m.write_ptr(t.at, 0);
    std::vector<u64> a{obj};
    a.insert(a.end(), rest.begin(), rest.end());
    a.push_back(t.at);
    const u32 hr = rt.call(m, obj, slot, a.data(), a.size());
    out = failed(hr) ? 0 : static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    return hr;
}

/// MFGetService(@p obj, @p service, @p iid): QI(IMFGetService) and
/// GetService (mfidl.h). One reference in @p out.
u32 get_service(MfRuntime& rt, Marshaler& m, GuestAddr obj, const MfGuid& service, const MfGuid& iid, GuestAddr& out) {
    out = 0;
    const GuestAddr gs = qi(rt, m, obj, mfsrc::kIidIMFGetService);
    if (!gs) return kNoInterface_;  // MFGetService on an object without IMFGetService (Learn)
    Tmp t(rt, 40);
    u32 hr = kOutOfMemory_;
    if (t.at) {
        (void)MfAttributeStore::write_guid(m, t.at, service);
        (void)MfAttributeStore::write_guid(m, t.at + 16, iid);
        (void)m.write_ptr(t.at + 32, 0);
        hr = vcall(rt, m, gs, kGetService, {t.at, t.at + 16, t.at + 32});
        if (!failed(hr)) out = static_cast<GuestAddr>(m.read_ptr(t.at + 32).value_or(0));
    }
    (void)rt.release(m, gs);
    return hr;
}

u32 sd_id(MfRuntime& rt, Marshaler& m, GuestAddr sd, u32& id) {
    Tmp t(rt, 8);
    if (!t.at) return kOutOfMemory_;
    (void)m.write_u32(t.at, 0);
    const u32 hr = vcall(rt, m, sd, kSdGetId, {t.at});
    id = m.read_u32(t.at).value_or(0);
    return hr;
}

/// The (selected, stream descriptor with one reference) list of @p pd.
std::vector<std::pair<bool, GuestAddr>> pd_streams(MfRuntime& rt, Marshaler& m, GuestAddr pd) {
    std::vector<std::pair<bool, GuestAddr>> out;
    Tmp t(rt, 16);
    if (!t.at) return out;
    (void)m.write_u32(t.at, 0);
    if (failed(vcall(rt, m, pd, kPdCount, {t.at}))) return out;
    const u32 n = m.read_u32(t.at).value_or(0);
    for (u32 i = 0; i < n; ++i) {
        (void)m.write_u32(t.at, 0);
        (void)m.write_ptr(t.at + 8, 0);
        if (failed(vcall(rt, m, pd, kPdByIndex, {i, t.at, t.at + 8}))) continue;
        out.emplace_back(m.read_u32(t.at).value_or(0) != 0, static_cast<GuestAddr>(m.read_ptr(t.at + 8).value_or(0)));
    }
    return out;
}

u32 write_f32(Marshaler& m, GuestAddr p, float f) {
    u32 bits = 0;
    std::memcpy(&bits, &f, 4);
    return m.write_u32(p, bits).is_ok() ? kOk_ : kPointer_;
}

float read_f32(Marshaler& m, GuestAddr p) {
    const u32 bits = m.read_u32(p).value_or(0);
    float f = 0;
    std::memcpy(&f, &bits, 4);
    return f;
}

/// IMFAsyncResult::GetState: the state object (borrowed: the result holds it).
GuestAddr result_state(MfRuntime& rt, Marshaler& m, GuestAddr result) {
    GuestAddr st = 0;
    if (failed(out_call(rt, m, result, kResultGetState, {}, st)) || !st) return 0;
    (void)rt.release(m, st);
    return st;
}

Item item_unknown(GuestAddr p) {
    Item it;
    it.vt = kVtUnknown_;
    it.punk = p;
    return it;
}


/// The COM identity (IUnknown, no reference kept) of @p obj.
GuestAddr identity(MfRuntime& rt, Marshaler& m, GuestAddr obj) {
    const GuestAddr id = qi(rt, m, obj, kIID_IUnknown);
    if (id) (void)rt.release(m, id);
    return id;
}

}  // namespace

// ============================================================================
// MfAggregateStreamDescriptorObject
// ============================================================================

std::optional<MfIface> MfAggregateStreamDescriptorObject::query(const MfGuid& iid) const {
    if (iid == MfObjectTable::iid(MfIface::StreamDescriptor) || iid == MfObjectTable::iid(MfIface::Attributes))
        return MfIface::StreamDescriptor;
    return std::nullopt;
}

u64 MfAggregateStreamDescriptorObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    if (slot < 33) return attrs.dispatch(slot, m);
    const GuestAddr out = m.arg_ptr(1);
    switch (slot) {
        case 33:  // GetStreamIdentifier(DWORD*)
            return m.write_u32(out, m_id).is_ok() ? kOk_ : kPointer_;
        case 34:  // GetMediaTypeHandler(IMFMediaTypeHandler**): the member's
            if (out == 0) return kInvalidArg_;  // as the member descriptor ("GetMediaTypeHandler(NULL) -> 80070057")
            m_rt.add_ref(m, m_handler);
            return m.write_ptr(out, m_handler).is_ok() ? kOk_ : kPointer_;
        default: return kNotImpl_;
    }
}

void MfAggregateStreamDescriptorObject::on_final_release(Marshaler& m) {
    if (m_handler) (void)m_rt.release(m, m_handler);
    m_handler = 0;
    MfAttributeObject::on_final_release(m);
}

// ============================================================================
// MfAggregateStreamObject
// ============================================================================

MfAggregateStreamObject::MfAggregateStreamObject(MfRuntime& rt, std::weak_ptr<MfAggregateSourceObject> owner, usize index,
                                                 GuestAddr sd, std::shared_ptr<MfEventQueueObject> queue,
                                                 GuestAddr queue_cell, GuestAddr source_cell)
    : m_rt(rt), m_owner(std::move(owner)), m_index(index), m_sd(sd), m_queue(std::move(queue)), m_queue_cell(queue_cell),
      m_source_cell(source_cell) {}

std::optional<MfIface> MfAggregateStreamObject::query(const MfGuid& iid) const {
    if (iid == mfsrc::kIidIMFMediaStream || iid == mfsrc::kIidIMFMediaEventGenerator) return MfIface::MediaStream;
    return std::nullopt;
}

void MfAggregateStreamObject::detach(Marshaler& m) {
    GuestAddr src = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_detached) return;
        m_detached = true;
        src = m_source_cell;
        m_source_cell = 0;
    }
    if (auto q = events_ref()) (void)q->shutdown(m);
    if (src) (void)m_rt.release(m, src);
}

void MfAggregateStreamObject::on_final_release(Marshaler& m) {
    detach(m);
    if (m_queue_cell) (void)m_rt.release(m, m_queue_cell);
    m_queue_cell = 0;
    {
        std::shared_ptr<MfEventQueueObject> gone;
        std::lock_guard<std::mutex> lock(m_queue_mu);
        gone.swap(m_queue);  // a delivery in flight holds its own reference
    }
    if (m_sd) (void)m_rt.release(m, m_sd);
    m_sd = 0;
}

u64 MfAggregateStreamObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    bool detached = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        detached = m_detached;
    }
    if (slot >= 3 && slot <= 6) {
        // "direct stream 0 GetEvent after Shutdown -> c00d3e85".
        const auto q = events_ref();
        if (detached || !q) return kShutdown_;
        return q->call(MfIface::MediaEventQueue, slot == 6 ? 7 : slot, m);
    }
    const GuestAddr arg = m.arg_ptr(1);
    switch (slot) {
        case 7: {  // GetMediaSource(IMFMediaSource**): "direct stream 0 GetMediaSource: same"
            if (arg == 0) return kPointer_;
            GuestAddr src = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                src = m_source_cell;
                if (src) m_rt.add_ref(m, src);
            }
            if (src == 0) {
                (void)m.write_ptr(arg, 0);
                return kShutdown_;  // "direct stream 0 GetMediaSource after Shutdown -> c00d3e85"
            }
            return m.write_ptr(arg, src).is_ok() ? kOk_ : kPointer_;
        }
        case 8: {  // GetStreamDescriptor(IMFStreamDescriptor**)
            if (arg == 0) return kPointer_;
            if (detached) {
                (void)m.write_ptr(arg, 0);
                return kShutdown_;
            }
            m_rt.add_ref(m, m_sd);
            return m.write_ptr(arg, m_sd).is_ok() ? kOk_ : kPointer_;
        }
        case 9: {  // RequestSample(IUnknown* pToken)
            if (detached) return kShutdown_;  // "direct stream 0 RequestSample after Shutdown -> c00d3e85"
            auto owner = m_owner.lock();
            if (!owner) return kShutdown_;
            return owner->stream_request(m, m_index, arg);
        }
        default: return kNotImpl_;
    }
}

// ============================================================================
// MfAggregateSourceObject
// ============================================================================

MfAggregateSourceObject::MfAggregateSourceObject(MfPlatManager& mgr, bool sequencer)
    : m_mgr(mgr), m_rt(mgr.runtime()), m_sequencer(sequencer) {
    // The context key is per instance (recorded: the aggregate descriptor's
    // unnamed IUnknown key differs between runs), so a descriptor of another
    // source never names a segment of this one.
    std::random_device rd;
    std::array<u8, 16> b{};
    for (auto& x : b) x = static_cast<u8>(rd());
    std::memcpy(&m_context_key, b.data(), sizeof m_context_key);
}

MfAggregateSourceObject::~MfAggregateSourceObject() = default;

std::optional<MfIface> MfAggregateSourceObject::query(const MfGuid& iid) const {
    // Recorded "aggregate QI yes: IMFMediaSource,IMFMediaSourceEx,
    // IMFMediaEventGenerator,IMFSequencerSource,IMFMediaSourceTopologyProvider,
    // IMFGetService,IMFRateControl,IMFRateSupport,
    // IMFMediaSourcePresentationProvider,IMarshal", "sequencer QI yes:" the
    // same without IMFMediaSourceEx ("sequencer QI no: IMFMediaSourceEx,
    // IMFAttributes,IMFShutdown"). IMarshal: answers_marshal.
    const MfIface src = m_sequencer ? MfIface::MediaSource : MfIface::MediaSourceEx;
    if (iid == mfsrc::kIidIMFMediaSource || iid == mfsrc::kIidIMFMediaEventGenerator) return src;
    if (iid == mfsrc::kIidIMFMediaSourceEx && !m_sequencer) return MfIface::MediaSourceEx;
    if (iid == mfsrc::kIidIMFGetService) return MfIface::GetService;
    if (iid == mfsrc::kIidIMFRateSupport) return MfIface::RateSupport;
    if (iid == mfsrc::kIidIMFRateControl) return MfIface::RateControl;
    if (iid == mfsession::IID_IMFSequencerSource) return MfIface::SequencerSource;
    if (iid == mfsession::IID_IMFMediaSourceTopologyProvider) return MfIface::MediaSourceTopologyProvider;
    if (iid == mfsrc::kIidIMFMediaSourcePresentationProvider) return MfIface::MediaSourcePresentationProvider;
    return std::nullopt;
}

bool MfAggregateSourceObject::take_start_cancelled() {
    std::lock_guard<std::recursive_mutex> lock(m_mu);
    const bool c = m_start_cancelled;
    m_start_cancelled = false;
    return c;
}

bool MfAggregateSourceObject::is_shutdown() const {
    std::lock_guard<std::recursive_mutex> lock(m_mu);
    return m_shutdown;
}

u32 MfAggregateSourceObject::init_sequencer(Marshaler& m, GuestAddr self_cell) {
    m_self = self_cell;
    {
        Tmp t(m_rt, 8);
        if (!t.at) return kOutOfMemory_;
        if (const u32 hr = m_mgr.events().create_queue(m, t.at); failed(hr)) return hr;
        m_queue_cell = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
        auto q = m_rt.table.find_as<MfEventQueueObject>(m_queue_cell);
        if (!q) return kOutOfMemory_;
        std::lock_guard<std::mutex> ql(m_queue_mu);
        m_queue = std::move(q);
    }
    // "direct GetSourceAttributes -> 00000000 count=0": an empty store of its own.
    m_source_attrs = m_rt.table.create(m, std::make_shared<MfAttributeObject>(m_rt), MfIface::Attributes);
    if (!m_source_attrs) return kOutOfMemory_;
    std::weak_ptr<MfAggregateSourceObject> weak = weak_from_this();
    m_callback = m_rt.table.create(m, std::make_shared<MfHostCallbackObject>([weak](Marshaler& wm, GuestAddr r) {
                                       if (auto self = weak.lock()) self->on_member_event(wm, r);
                                   }),
                                   MfIface::AsyncCallback);
    return m_callback ? kOk_ : kOutOfMemory_;
}

u32 MfAggregateSourceObject::init(Marshaler& m, std::vector<GuestAddr> sources, GuestAddr self_cell) {
    auto drop = [&] {
        for (GuestAddr s : sources) (void)m_rt.release(m, s);
    };
    if (const u32 hr = init_sequencer(m, self_cell); failed(hr)) {
        drop();
        return hr;
    }
    std::lock_guard<std::recursive_mutex> lock(m_mu);
    // The aggregate is segment 1 of itself ("aggregate GetPresentationContext
    // (own pd) -> 00000000 id=00000001 topology=set", "aggregate
    // AppendTopology(t1) -> id=2"), every member in it, numbered in member
    // order ("aggregate (av.mp4, a.m4a) PD streams: [0] id=2 ... [2] id=4").
    Segment seg;
    seg.id = m_next_id++;
    // It ends the presentation (the aggregate's MEEndOfPresentation, recorded
    // "aggregate event MEEndOfPresentation") unless a segment is appended.
    seg.flags = mfsession::kSequencerTopologyFlags_Last;
    u32 hr = kOk_;
    for (GuestAddr src : sources) {
        usize idx = 0;
        if (!failed(hr)) hr = member_of(m, src, idx);  // "a member of another aggregate -> c00d36da"
        if (!failed(hr) && std::find(seg.members.begin(), seg.members.end(), idx) == seg.members.end())
            seg.members.push_back(idx);
    }
    drop();
    if (failed(hr)) return hr;
    if (!failed(hr)) hr = make_segment_pd(m, seg, nullptr);
    if (!failed(hr)) hr = aggregate_topology(m, seg.topology);
    if (!failed(hr)) {
        if (auto t = m_rt.table.find_as<MfTopologyObject>(seg.topology))
            for (const auto& n : t->nodes())
                if (n->type() == static_cast<u32>(MfNodeType::SourceStream))
                    n->attrs.set_u32(m, mfsession::MF_TOPONODE_SEQUENCE_ELEMENTID, seg.id);
        hr = make_copy(m, seg);
    }
    if (failed(hr)) {
        drop_segment(m, seg);
        return hr;
    }
    m_segments.push_back(seg);
    m_active = 0;
    return kOk_;
}

u32 MfAggregateSourceObject::member_of(Marshaler& m, GuestAddr source, usize& out) {
    const GuestAddr src = qi(m_rt, m, source, mfsrc::kIidIMFMediaSource);
    if (!src) return kNoInterface_;  // "MFCreateAggregateSource(a media type) -> 80004002"
    const GuestAddr id = identity(m_rt, m, src);
    for (usize i = 0; i < m_members.size(); ++i)
        if (m_members[i].identity == id) {
            (void)m_rt.release(m, src);
            out = i;
            return kOk_;
        }
    Member mb;
    mb.source = src;  // the QI reference
    mb.identity = id;
    if (const u32 hr = out_call(m_rt, m, src, kCreatePd, {}, mb.pd); failed(hr)) {
        (void)m_rt.release(m, src);
        return hr;
    }
    const usize i = m_members.size();
    std::vector<Stream> added;
    // Streams numbered from 2 over every member, in each member's descriptor
    // order ("av sequencer PD streams: [0] id=2 audio selected [1] id=3
    // video selected" over av.mp4's "[0] id=1 audio [1] id=2 video"; the
    // second segment's a.m4a is "sd0=3").
    u32 next_id = m_streams.empty() ? 2 : m_streams.back().id + 1;
    const auto list = pd_streams(m_rt, m, mb.pd);
    u32 hr = kOk_;
    for (usize k = 0; k < list.size(); ++k) {
        const auto [selected, msd] = list[k];
        if (!msd) continue;
        if (failed(hr)) {
            (void)m_rt.release(m, msd);
            continue;
        }
        u32 mid = 0;
        (void)sd_id(m_rt, m, msd, mid);
        GuestAddr handler = 0;
        hr = out_call(m_rt, m, msd, kSdGetHandler, {}, handler);
        if (failed(hr)) {
            (void)m_rt.release(m, msd);
            continue;
        }
        auto sd = std::make_shared<MfAggregateStreamDescriptorObject>(m_rt, next_id, handler);
        const GuestAddr sd_cell = m_rt.table.create(m, sd, MfIface::StreamDescriptor);
        if (!sd_cell) {
            (void)m_rt.release(m, msd);
            hr = kOutOfMemory_;
            continue;
        }
        // "direct aggregate SD attribute count: 2" = the member's.
        (void)vcall(m_rt, m, msd, kAttrCopyAll, {sd_cell});
        (void)m_rt.release(m, msd);
        Stream st;
        st.id = next_id++;
        st.member = i;
        st.member_sd_id = mid;
        st.member_index = static_cast<u32>(k);
        st.member_selected = selected;
        st.sd = sd_cell;
        added.push_back(st);
    }
    if (failed(hr)) {
        for (auto& st : added) (void)m_rt.release(m, st.sd);
        (void)m_rt.release(m, mb.pd);
        (void)m_rt.release(m, src);
        return hr;
    }
    m_members.push_back(mb);
    for (auto& st : added) m_streams.push_back(st);
    if (hr = arm_member(m, i); failed(hr)) {
        // "MFCreateAggregateSource(a member of another aggregate) -> c00d36da":
        // the member is not kept.
        for (usize k = 0; k < added.size(); ++k) {
            (void)m_rt.release(m, m_streams.back().sd);
            m_streams.pop_back();
        }
        (void)m_rt.release(m, mb.pd);
        (void)m_rt.release(m, src);
        m_members.pop_back();
        return hr;
    }
    out = i;
    return kOk_;
}

u32 MfAggregateSourceObject::make_segment_pd(Marshaler& m, Segment& seg, const std::set<std::pair<usize, u32>>* used) {
    std::vector<MfPresentationDescriptorObject::Stream> streams;
    u64 duration = 0;
    bool has_duration = false;
    for (usize mi : seg.members) {
        // MF_PD_DURATION: the longest member's ("aggregate PD MF_PD_DURATION
        // -> 00000000 12800000" over 12800000 and 8000000).
        Tmp t(m_rt, 24);
        if (t.at) {
            (void)MfAttributeStore::write_guid(m, t.at, mfsrc::MF_PD_DURATION);
            if (!failed(vcall(m_rt, m, m_members[mi].pd, kAttrGetUint64, {t.at, t.at + 16}))) {
                duration = std::max<u64>(duration, m.read_u64(t.at + 16).value_or(0));
                has_duration = true;
            }
        }
    }
    for (const auto& st : m_streams) {
        if (std::find(seg.members.begin(), seg.members.end(), st.member) == seg.members.end()) continue;
        // A sequencer segment selects the streams its topology plays; the
        // aggregate keeps each member's own selection.
        const bool selected = used ? used->count({st.member, st.member_sd_id}) != 0 : st.member_selected;
        m_rt.add_ref(m, st.sd);
        streams.push_back({st.sd, selected});
    }
    auto pd = std::make_shared<MfPresentationDescriptorObject>(m_rt, std::move(streams));
    if (has_duration) pd->attrs.set_u64(m, mfsrc::MF_PD_DURATION, duration);
    // The context (recorded "direct aggregate PD attribute count: 2": the
    // duration and one per-instance IUnknown key).
    const GuestAddr ctx = m_rt.table.create(m, std::make_shared<MfSequencerContextObject>(this, seg.id), MfIface::Unknown);
    if (!ctx) {
        pd->on_final_release(m);
        return kOutOfMemory_;
    }
    Item it = item_unknown(ctx);
    it.key = m_context_key;
    pd->attrs.set(m, it);
    (void)m_rt.release(m, ctx);
    const GuestAddr cell = m_rt.table.create(m, pd, MfIface::PresentationDescriptor);
    if (!cell) return kOutOfMemory_;
    if (seg.pd) (void)m_rt.release(m, seg.pd);
    seg.pd = cell;
    return kOk_;
}

u32 MfAggregateSourceObject::aggregate_topology(Marshaler& m, GuestAddr& out) {
    out = 0;
    Tmp t(m_rt, 8);
    if (!t.at) return kOutOfMemory_;
    if (const u32 hr = mf_create_topology(m_mgr, m, t.at); failed(hr)) return hr;
    out = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    auto topo = m_rt.table.find_as<MfTopologyObject>(out);
    if (!topo) return kOutOfMemory_;
    // Recorded "aggregate context topology: nodes=2": per selected member
    // stream a source node (MF_TOPONODE_SOURCE the member, its descriptors,
    // MF_TOPONODE_SEQUENCE_ELEMENTID) feeding an output node with no object
    // and no attributes.
    for (const auto& st : m_streams) {
        if (!st.member_selected) continue;
        GuestAddr msd = 0;
        for (const auto& [sel, sd] : pd_streams(m_rt, m, m_members[st.member].pd)) {
            u32 id = 0;
            if (!msd && !failed(sd_id(m_rt, m, sd, id)) && id == st.member_sd_id) {
                msd = sd;
                continue;
            }
            (void)m_rt.release(m, sd);
        }
        GuestAddr cells[2] = {0, 0};
        for (u32 k = 0; k < 2; ++k) {
            if (failed(mf_create_topology_node(m_mgr, m, k == 0 ? static_cast<u32>(MfNodeType::SourceStream)
                                                                 : static_cast<u32>(MfNodeType::Output),
                                               t.at)))
                break;
            cells[k] = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
        }
        auto src = m_rt.table.find_as<MfTopologyNodeObject>(cells[0]);
        auto dst = m_rt.table.find_as<MfTopologyNodeObject>(cells[1]);
        u32 hr = (src && dst && msd) ? kOk_ : kOutOfMemory_;
        if (!failed(hr)) {
            Item a = item_unknown(m_members[st.member].source);
            a.key = mfsession::MF_TOPONODE_SOURCE;
            src->attrs.set(m, a);
            a = item_unknown(m_members[st.member].pd);
            a.key = mfsession::MF_TOPONODE_PRESENTATION_DESCRIPTOR;
            src->attrs.set(m, a);
            a = item_unknown(msd);
            a.key = mfsession::MF_TOPONODE_STREAM_DESCRIPTOR;
            src->attrs.set(m, a);
            hr = topo->host_add(m, cells[0]);
            if (!failed(hr)) hr = topo->host_add(m, cells[1]);
            if (!failed(hr)) hr = src->host_connect(m, 0, dst, 0);
        }
        for (GuestAddr c : cells)
            if (c) (void)m_rt.release(m, c);
        if (msd) (void)m_rt.release(m, msd);
        if (failed(hr)) return hr;
    }
    return kOk_;
}

u32 MfAggregateSourceObject::make_copy(Marshaler& m, Segment& seg) {
    auto orig = m_rt.table.find_as<MfTopologyObject>(seg.topology);
    if (!orig) return kNoInterface_;  // build_segment refuses a foreign topology first
    Tmp t(m_rt, 8);
    if (!t.at) return kOutOfMemory_;
    if (const u32 hr = mf_create_topology(m_mgr, m, t.at); failed(hr)) return hr;
    const GuestAddr cell = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    auto copy = m_rt.table.find_as<MfTopologyObject>(cell);
    // Recorded "first GetMediaSourceTopology -> 00000000 t1 object=copy":
    // another object with the application's TOPOID.
    u32 hr = copy ? copy->host_clone_from(m, *orig) : kOutOfMemory_;
    if (!failed(hr)) {
        for (const auto& n : copy->nodes()) {
            if (n->type() == static_cast<u32>(MfNodeType::SourceStream)) {
                // Recorded "args source topology node 0 key: MF_TOPONODE_MEDIASTART
                // vt=21 u64=0,0", then SOURCE (the sequencer: "source=aggregate"),
                // PRESENTATION_DESCRIPTOR, STREAM_DESCRIPTOR ("sd=2"),
                // SEQUENCE_ELEMENTID.
                const auto src = n->attrs.get(mfsession::MF_TOPONODE_SOURCE);
                const auto sd = n->attrs.get(mfsession::MF_TOPONODE_STREAM_DESCRIPTOR);
                if (!src || src->vt != kVtUnknown_ || !src->punk || !sd || sd->vt != kVtUnknown_ || !sd->punk) continue;
                const GuestAddr id = identity(m_rt, m, src->punk);
                u32 msid = 0;
                (void)sd_id(m_rt, m, sd->punk, msid);
                GuestAddr own_sd = 0;
                for (const auto& st : m_streams)
                    if (m_members[st.member].identity == id && st.member_sd_id == msid) own_sd = st.sd;
                if (!own_sd) continue;
                std::vector<Item> items;
                Item start;
                start.key = mfsession::MF_TOPONODE_MEDIASTART;
                start.vt = 21;  // VT_UI8
                start.u64v = n->attrs.get_u64(mfsession::MF_TOPONODE_MEDIASTART).value_or(0);
                items.push_back(start);
                for (Item it : n->attrs.items()) {
                    if (it.key == mfsession::MF_TOPONODE_MEDIASTART) continue;
                    if (it.key == mfsession::MF_TOPONODE_SOURCE) it.punk = m_self;
                    else if (it.key == mfsession::MF_TOPONODE_PRESENTATION_DESCRIPTOR) it.punk = seg.pd;
                    else if (it.key == mfsession::MF_TOPONODE_STREAM_DESCRIPTOR) it.punk = own_sd;
                    items.push_back(it);
                }
                n->attrs.assign(m, items);
            } else if (n->type() == static_cast<u32>(MfNodeType::Output)) {
                // Recorded "args source topology node 1 key: MF_TOPONODE_STREAMID vt=19 u32=0".
                if (!n->attrs.get(mfsession::MF_TOPONODE_STREAMID)) n->attrs.set_u32(m, mfsession::MF_TOPONODE_STREAMID, 0);
            }
        }
    }
    if (failed(hr)) {
        (void)m_rt.release(m, cell);
        return hr;
    }
    if (seg.copy) (void)m_rt.release(m, seg.copy);
    seg.copy = cell;
    return kOk_;
}

u32 MfAggregateSourceObject::build_segment(Marshaler& m, Segment& seg, GuestAddr topology) {
    auto topo = m_rt.table.find_as<MfTopologyObject>(topology);
    if (!topo) {
        // An application-implemented IMFTopology. Recorded (== Session
        // sequencer foreign topology): "foreign AppendTopology(Last) ->
        // 80004002 id=1", "foreign calls during AppendTopology:
        // GetNodeCount,GetSourceNodeCollection,QI({47bae55e-...})" and one
        // reference held until Shutdown.
        Tmp t(m_rt, 8);
        if (t.at) {
            (void)vcall(m_rt, m, topology, kTopoGetNodeCount_, {t.at});
            GuestAddr coll = 0;
            if (!failed(out_call(m_rt, m, topology, kTopoGetSourceNodeCollection_, {}, coll)) && coll)
                (void)m_rt.release(m, coll);
            if (const GuestAddr x = qi(m_rt, m, topology, kIidTopologyPrivate_)) (void)m_rt.release(m, x);
        }
        m_rt.add_ref(m, topology);
        m_foreign.push_back(topology);
        return kNoInterface_;
    }
    std::vector<usize> members;
    std::set<std::pair<usize, u32>> used;
    for (const auto& n : topo->nodes()) {
        if (n->type() != static_cast<u32>(MfNodeType::SourceStream)) continue;
        const auto src = n->attrs.get(mfsession::MF_TOPONODE_SOURCE);
        const auto sd = n->attrs.get(mfsession::MF_TOPONODE_STREAM_DESCRIPTOR);
        // Learn "Creating Playback Topologies": a source node names its
        // source and stream descriptor (the session's own refusals).
        if (!src || src->vt != kVtUnknown_ || !src->punk) return mfsession::kMF_E_TOPO_MISSING_SOURCE;
        if (!sd || sd->vt != kVtUnknown_ || !sd->punk) return mfsession::kMF_E_TOPO_MISSING_STREAM_DESCRIPTOR;
        usize mi = 0;
        if (const u32 hr = member_of(m, src->punk, mi); failed(hr)) return hr;
        u32 msid = 0;
        (void)sd_id(m_rt, m, sd->punk, msid);
        used.insert({mi, msid});
        if (std::find(members.begin(), members.end(), mi) == members.end()) members.push_back(mi);
    }
    // Learn "Using the Sequencer Source": the segment id "is set as an
    // attribute for all source topology nodes" (recorded "args context
    // topology node 0 ... element=00000003": the application's nodes carry
    // the last append's id).
    for (const auto& n : topo->nodes())
        if (n->type() == static_cast<u32>(MfNodeType::SourceStream))
            n->attrs.set_u32(m, mfsession::MF_TOPONODE_SEQUENCE_ELEMENTID, seg.id);
    seg.members = members;
    if (const u32 hr = make_segment_pd(m, seg, &used); failed(hr)) return hr;
    m_rt.add_ref(m, topology);
    if (seg.topology) (void)m_rt.release(m, seg.topology);
    seg.topology = topology;
    return make_copy(m, seg);
}

void MfAggregateSourceObject::drop_segment(Marshaler& m, Segment& seg) {
    for (GuestAddr* p : {&seg.topology, &seg.copy, &seg.pd}) {
        if (*p) (void)m_rt.release(m, *p);
        *p = 0;
    }
}

i32 MfAggregateSourceObject::next_segment(i32 after) const {
    for (usize i = static_cast<usize>(after + 1); i < m_segments.size(); ++i)
        if (!m_segments[i].deleted) return static_cast<i32>(i);
    return -1;
}

std::vector<GuestAddr> MfAggregateSourceObject::live_sources(Marshaler& m) {
    // The members of the segments still listed (recorded "sequencer
    // GetCharacteristics with topologies -> CAN_SEEK|..." after the deleted
    // t3's source was shut down), one reference each.
    std::set<usize> live;
    for (usize i = 0; i < m_segments.size(); ++i)
        if (!m_segments[i].deleted || static_cast<i32>(i) == m_active)
            for (usize mi : m_segments[i].members) live.insert(mi);
    std::vector<GuestAddr> out;
    for (usize mi : live) {
        m_rt.add_ref(m, m_members[mi].source);
        out.push_back(m_members[mi].source);
    }
    return out;
}

std::vector<usize> MfAggregateSourceObject::active_members() const {
    if (m_active < 0 || static_cast<usize>(m_active) >= m_segments.size()) return {};
    return m_segments[static_cast<usize>(m_active)].members;
}

void MfAggregateSourceObject::on_final_release(Marshaler& m) {
    // Released without Shutdown: the members are not shut down and keep the
    // source's pending event subscription ("MFCreateAggregateSource(a
    // member of a released aggregate) -> c00d36da"); the callback finds no
    // source and does not re-arm.
    std::vector<GuestAddr> foreign;
    std::vector<Member> members;
    std::vector<Stream> streams;
    std::vector<Segment> segments;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        members.swap(m_members);
        streams.swap(m_streams);
        segments.swap(m_segments);
        foreign.swap(m_foreign);
        m_presented.clear();
        m_cancelled.clear();
        m_active = -1;
        drop_held(m);
        m_ops.clear();
    }
    for (GuestAddr f : foreign) (void)m_rt.release(m, f);
    for (auto& s : streams) {
        if (s.obj) s.obj->detach(m);
        if (s.cell) (void)m_rt.release(m, s.cell);
        if (s.sd) (void)m_rt.release(m, s.sd);
        if (s.member_stream) (void)m_rt.release(m, s.member_stream);
        if (s.stream_callback) (void)m_rt.release(m, s.stream_callback);
    }
    for (auto& seg : segments) drop_segment(m, seg);
    for (auto& mb : members) {
        if (mb.pd) (void)m_rt.release(m, mb.pd);
        if (mb.source) (void)m_rt.release(m, mb.source);
    }
    if (m_queue_cell) (void)m_rt.release(m, m_queue_cell);
    m_queue_cell = 0;
    {
        std::shared_ptr<MfEventQueueObject> gone;
        std::lock_guard<std::mutex> lock(m_queue_mu);
        gone.swap(m_queue);  // a delivery in flight holds its own reference
    }
    for (GuestAddr* p : {&m_callback, &m_source_attrs}) {
        if (*p) (void)m_rt.release(m, *p);
        *p = 0;
    }
}

// ---------------------------------------------------------------- COM slots

u64 MfAggregateSourceObject::call(MfIface iface, u32 slot, Marshaler& m) {
    switch (iface) {
        case MfIface::MediaSource:
        case MfIface::MediaSourceEx: return call_source(slot, m);
        case MfIface::GetService: return slot == 3 ? call_service(m) : kNotImpl_;
        case MfIface::RateSupport: return call_rate_support(slot, m);
        case MfIface::RateControl: return call_rate_control(slot, m);
        case MfIface::SequencerSource: return call_sequencer(slot, m);
        case MfIface::MediaSourceTopologyProvider: return slot == 3 ? call_topology_provider(m) : kNotImpl_;
        case MfIface::MediaSourcePresentationProvider: return slot == 3 ? call_presentation_provider(m) : kNotImpl_;
        default: return kNotImpl_;
    }
}

u64 MfAggregateSourceObject::call_source(u32 slot, Marshaler& m) {
    if (slot >= 3 && slot <= 6) {
        const auto q = events_ref();
        if (!q) return kShutdown_;
        return q->call(MfIface::MediaEventQueue, slot == 6 ? 7 : slot, m);
    }
    const GuestAddr a1 = m.arg_ptr(1), a2 = m.arg_ptr(2), a3 = m.arg_ptr(3);
    const u32 a1v = m.arg32(1);
    switch (slot) {
        case 7: {  // GetCharacteristics(DWORD*)
            u32 c = 0;
            const u32 hr = characteristics(m, c);
            if (failed(hr)) return hr;  // "aggregate GetCharacteristics after Shutdown -> c00d3e85 unchanged"
            if (a1 == 0) return kPointer_;
            return m.write_u32(a1, c).is_ok() ? kOk_ : kPointer_;
        }
        case 8: {  // CreatePresentationDescriptor(IMFPresentationDescriptor**)
            if (a1 == 0) return kPointer_;
            GuestAddr pd = 0;
            const u32 hr = create_presentation_descriptor(m, pd);
            (void)m.write_ptr(a1, pd);
            return hr;
        }
        case 9: return start(m, a1, a2, a3);
        case 10: return stop_or_pause(m, OpKind::Stop);
        case 11: return stop_or_pause(m, OpKind::Pause);
        case 12: return shutdown(m);
        case 13: {  // GetSourceAttributes(IMFAttributes**)
            if (a1 == 0) return kPointer_;
            if (is_shutdown()) return kShutdown_;
            m_rt.add_ref(m, m_source_attrs);
            return m.write_ptr(a1, m_source_attrs).is_ok() ? kOk_ : kPointer_;
        }
        case 14: {  // GetStreamAttributes(DWORD dwStreamIdentifier, IMFAttributes**)
            if (a2 == 0) return kPointer_;
            GuestAddr src = 0;
            u32 mid = 0;
            {
                std::lock_guard<std::recursive_mutex> lock(m_mu);
                if (m_shutdown) return kShutdown_;
                for (const auto& s : m_streams)
                    if (s.id == a1v) {
                        src = m_members[s.member].source;
                        mid = s.member_sd_id;
                    }
                if (src) m_rt.add_ref(m, src);
            }
            // "direct GetStreamAttributes(1) -> 80070057 NULL" (no such
            // aggregate stream); a known one is the member's stream's.
            if (!src) return kInvalidArg_;
            const GuestAddr ex = qi(m_rt, m, src, mfsrc::kIidIMFMediaSourceEx);
            (void)m_rt.release(m, src);
            if (!ex) return kNoInterface_;
            const u32 hr = vcall(m_rt, m, ex, kGetStreamAttributes, {mid, a2});
            (void)m_rt.release(m, ex);
            return hr;
        }
        case 15: {  // SetD3DManager(IUnknown*)
            if (a1 == 0) return kInvalidArg_;  // "direct SetD3DManager(NULL) -> 80070057"
            std::vector<GuestAddr> srcs;
            {
                std::lock_guard<std::recursive_mutex> lock(m_mu);
                if (m_shutdown) return kShutdown_;
                for (const auto& mb : m_members) {
                    m_rt.add_ref(m, mb.source);
                    srcs.push_back(mb.source);
                }
            }
            u32 result = kOk_;
            for (GuestAddr s : srcs) {
                // Every member that is an IMFMediaSourceEx gets the manager.
                if (const GuestAddr ex = qi(m_rt, m, s, mfsrc::kIidIMFMediaSourceEx)) {
                    const u32 hr = vcall(m_rt, m, ex, kSetD3DManager, {a1});
                    if (failed(hr) && !failed(result)) result = hr;
                    (void)m_rt.release(m, ex);
                }
                (void)m_rt.release(m, s);
            }
            return result;
        }
        default: return kNotImpl_;
    }
}

u64 MfAggregateSourceObject::call_service(Marshaler& m) {
    // GetService(REFGUID guidService, REFIID riid, LPVOID* ppv)
    const GuestAddr ps = m.arg_ptr(1), pi = m.arg_ptr(2), out = m.arg_ptr(3);
    if (out == 0) return kPointer_;
    (void)m.write_ptr(out, 0);
    if (is_shutdown()) return kShutdown_;
    MfGuid service{}, iid{};
    if (!MfAttributeStore::read_guid(m, ps, service) || !MfAttributeStore::read_guid(m, pi, iid)) return kPointer_;
    // "direct MFGetService(RATE_CONTROL, IMFRateSupport | IMFRateControl) ->
    // 00000000", "(GUID_NULL, IMFRateControl) -> 80004002".
    MfIface cell_iface{};
    if (service == mfsrc::MF_RATE_CONTROL_SERVICE && iid == mfsrc::kIidIMFRateSupport) cell_iface = MfIface::RateSupport;
    else if (service == mfsrc::MF_RATE_CONTROL_SERVICE && iid == mfsrc::kIidIMFRateControl) cell_iface = MfIface::RateControl;
    else return kNoInterface_;
    auto self = shared_from_this();
    const GuestAddr cell = m_rt.table.cell_for(m, self, cell_iface);
    if (cell == 0) return kOutOfMemory_;
    (void)m_rt.table.add_ref(cell);
    return m.write_ptr(out, cell).is_ok() ? kOk_ : kPointer_;
}

u64 MfAggregateSourceObject::call_rate_support(u32 slot, Marshaler& m) {
    const u32 a1 = m.arg32(1), a2 = m.arg32(2);
    const float rate = m.arg_f32(2);
    const GuestAddr out = m.arg_ptr(3);
    switch (slot) {
        case 3: case 4: {  // GetSlowestRate / GetFastestRate(MFRATE_DIRECTION, BOOL fThin, float*)
            if (out == 0) return kPointer_;
            float r = 0;
            const u32 hr = rate_bound(m, slot, a1, a2 != 0, r);
            if (failed(hr)) return hr;
            return write_f32(m, out, r);
        }
        case 5: {  // IsRateSupported(BOOL fThin, float flRate, float* pflNearestSupportedRate)
            float nearest = rate;
            const u32 hr = is_rate_supported(m, a1 != 0, rate, nearest);
            if (out) (void)write_f32(m, out, nearest);
            return hr;
        }
        default: return kNotImpl_;
    }
}

u64 MfAggregateSourceObject::call_rate_control(u32 slot, Marshaler& m) {
    const u32 a1 = m.arg32(1);
    const float rate = m.arg_f32(2);
    const GuestAddr p1 = m.arg_ptr(1), p2 = m.arg_ptr(2);
    switch (slot) {
        case 3: return set_rate(m, a1 != 0, rate);  // SetRate(BOOL fThin, float flRate)
        case 4: {  // GetRate(BOOL* pfThin, float* pflRate)
            if (p2 == 0) return kPointer_;  // "direct GetRate(NULL, NULL) -> 80004003"
            bool thin = false;
            float r = 1.0f;
            {
                std::lock_guard<std::recursive_mutex> lock(m_mu);
                if (m_shutdown) return kShutdown_;
                thin = m_thin;
                r = m_rate;
            }
            if (p1) (void)m.write_u32(p1, thin ? 1u : 0u);  // Learn: pfThin may be NULL
            return write_f32(m, p2, r);
        }
        default: return kNotImpl_;
    }
}

// ---------------------------------------------------------------- host API

u32 MfAggregateSourceObject::characteristics(Marshaler& m, u32& out) {
    std::vector<GuestAddr> srcs;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        if (m_shutdown) return kShutdown_;
        srcs = live_sources(m);
    }
    // The members' capabilities that every member must have (CAN_SEEK,
    // CAN_PAUSE, DOES_NOT_USE_NETWORK, CAN_SKIP*) are AND'ed and the
    // properties one member gives the whole (IS_LIVE, HAS_SLOW_SEEK,
    // HAS_MULTIPLE_PRESENTATIONS) OR'ed: Learn is silent; the rows
    // ("aggregate GetCharacteristics -> CAN_SEEK|CAN_PAUSE|
    // DOES_NOT_USE_NETWORK" over two members with the same) agree.
    // An empty sequencer has none (recorded "sequencer GetCharacteristics
    // empty -> 00000000 0").
    if (srcs.empty()) {
        out = 0;
        return kOk_;
    }
    constexpr u32 kOr = kCharIsLive | kCharHasSlowSeek | kCharMultiplePresentations;
    u32 all = 0xFFFFFFFFu & ~kOr, any = 0, hr = kOk_;
    Tmp t(m_rt, 8);
    for (GuestAddr s : srcs) {
        if (!failed(hr)) {
            (void)m.write_u32(t.at, 0);
            hr = t.at ? vcall(m_rt, m, s, kGetCharacteristics, {t.at}) : kOutOfMemory_;
            const u32 c = m.read_u32(t.at).value_or(0);
            all &= c | kOr;
            any |= c & kOr;
        }
        (void)m_rt.release(m, s);
    }
    if (failed(hr)) return hr;
    out = (all & ~kOr) | any;
    return kOk_;
}

u32 MfAggregateSourceObject::create_presentation_descriptor(Marshaler& m, GuestAddr& out) {
    out = 0;
    std::lock_guard<std::recursive_mutex> lock(m_mu);
    if (m_shutdown) return kShutdown_;  // "direct CreatePresentationDescriptor after Shutdown -> c00d3e85"
    // Recorded "sequencer CreatePresentationDescriptor empty -> 80004003".
    if (m_active < 0) m_active = next_segment(-1);
    if (m_active < 0) return kPointer_;
    // Learn "Using the Sequencer Source": the descriptor of the first
    // segment (the one selected for playback: recorded "args DeleteTopology
    // (id1)" after it keeps id 1 known). Learn IMFMediaSource::
    // CreatePresentationDescriptor: a copy (shared stream descriptors, its
    // own selection), the context attribute with it.
    auto own = m_rt.table.find_as<MfPresentationDescriptorObject>(m_segments[static_cast<usize>(m_active)].pd);
    if (!own) return kShutdown_;
    auto streams = own->streams();
    for (auto& s : streams) m_rt.add_ref(m, s.sd);
    auto pd = std::make_shared<MfPresentationDescriptorObject>(m_rt, std::move(streams));
    for (const auto& it : own->attrs.items()) pd->attrs.set(m, it);
    out = m_rt.table.create(m, pd, MfIface::PresentationDescriptor);
    return out ? kOk_ : kOutOfMemory_;
}

void MfAggregateSourceObject::present(Marshaler& m, usize index) {
    // Learn MENewPresentation: the value is the next segment's descriptor
    // (recorded "event MENewPresentation -> 00000000 value=VT_UNKNOWN sd0=3
    // context=00000000 id=2").
    auto own = m_rt.table.find_as<MfPresentationDescriptorObject>(m_segments[index].pd);
    if (!own) return;
    auto streams = own->streams();
    for (auto& s : streams) m_rt.add_ref(m, s.sd);
    auto pd = std::make_shared<MfPresentationDescriptorObject>(m_rt, std::move(streams));
    for (const auto& it : own->attrs.items()) pd->attrs.set(m, it);
    const GuestAddr cell = m_rt.table.create(m, pd, MfIface::PresentationDescriptor);
    if (!cell) return;
    post(m, events_ref(), kMENewPresentation, kOk_, item_unknown(cell));
    (void)m_rt.release(m, cell);
    m_presented.push_back(m_segments[index].id);
}

std::vector<usize> MfAggregateSourceObject::pd_stream_indices(Marshaler& m, GuestAddr pd) {
    std::vector<usize> out;
    for (const auto& [selected, sd] : pd_streams(m_rt, m, pd)) {
        u32 id = 0;
        (void)sd_id(m_rt, m, sd, id);
        (void)m_rt.release(m, sd);
        if (!selected) continue;
        for (usize i = 0; i < m_streams.size(); ++i)
            if (m_streams[i].id == id) out.push_back(i);
    }
    return out;
}

void MfAggregateSourceObject::start_empty(Marshaler& m, const std::vector<usize>& streams, const Item& position, bool seek) {
    using namespace mfsrc;
    // The streams' member events are dropped from now on (a later Start of
    // a segment using them clears it).
    auto op = std::make_shared<Op>();
    op->kind = OpKind::Start;
    op->seek = seek;
    op->position = position;
    for (usize si : streams) {
        m_streams[si].cut = true;
        op->announce.emplace_back(si, 0);
    }
    std::vector<Held> keep;
    for (auto& h : m_held) {
        if (std::find(streams.begin(), streams.end(), h.stream) != streams.end()) (void)m_rt.release(m, h.event);
        else keep.push_back(h);
    }
    m_held.swap(keep);
    // The source's own start (MENewStream / MEUpdatedStream, MESourceStarted
    // or MESourceSeeked) in queue order behind any pending one, then the
    // streams' start and end and the segment's end: never ahead of the
    // source's start (Learn: MESourceStarted before MEStreamStarted; recorded
    // "Session sequencer": STARTED_SOURCE t2 before ENDED t2 in both bitnesses).
    for (usize si : streams) {
        op->after.push_back({si, seek ? kMeStreamSeeked : kMeStreamStarted, seek ? position : Item{}});
        op->after.push_back({si, kMeEndOfStream, Item{}});
    }
    op->after.push_back({std::nullopt, kMEEndOfPresentationSegment, Item{}});
    m_ops.push_back(op);
    complete_ops(m);
}

u32 MfAggregateSourceObject::skip_to(Marshaler& m, std::unique_lock<std::recursive_mutex>& lock, i32 target, i64 offset) {
    // Learn "Using the Sequencer Source", Skipping to a Segment: the active
    // segment is cancelled and the target plays from the offset. Recorded
    // (== Session sequencer skip): MENewPresentation of the target first
    // (before MESessionStarted), then the active segment's
    // MEEndOfPresentationSegment (even for the Last one, "skip next skip2"
    // from t3) and its MF_TOPOSTATUS_ENDED; every presentation the sequencer
    // prerolled before the skip is started and ends at once with no sample
    // ("skip far t2 audio grabber: samples=0"); then the target's.
    const u32 target_id = m_segments[static_cast<usize>(target)].id;
    const auto act = active_members();
    std::vector<usize> streams;
    for (usize si = 0; si < m_streams.size(); ++si)
        if (std::find(act.begin(), act.end(), m_streams[si].member) != act.end()) streams.push_back(si);
    std::vector<GuestAddr> stop;
    if (m_playing)
        for (usize mi : act) {
            m_rt.add_ref(m, m_members[mi].source);
            stop.push_back(m_members[mi].source);
        }
    for (usize mi : act) m_members[mi].ended = true;
    for (u32 id : m_presented) m_cancelled.push_back(id);
    m_presented.clear();
    m_playing = false;
    m_end_pending = false;
    leave_active(m);
    m_active = -1;
    for (usize i = 0; i < m_segments.size(); ++i)
        if (m_segments[i].id == target_id) m_active = static_cast<i32>(i);
    if (m_active < 0) return mfsession::kMF_E_SEQUENCER_UNKNOWN_SEGMENT_ID;
    m_segments[static_cast<usize>(m_active)].skip_offset = offset;
    m_next_presented = false;
    m_start_cancelled = true;
    present(m, static_cast<usize>(m_active));
    // The session's own start of the presentation it is playing, which then
    // ends: the presentation clock restarts at its segment's start plus the
    // offset (recorded "skip far t1 audio grabber order: ...,OnClockStart(5000000)").
    start_empty(m, streams, Item{}, false);
    lock.unlock();
    for (GuestAddr src : stop) {
        (void)vcall(m_rt, m, src, kStop, {});
        (void)m_rt.release(m, src);
    }
    return kOk_;
}

void MfAggregateSourceObject::leave_active(Marshaler& m) {
    // A deleted active segment goes once another one is selected.
    if (m_active < 0 || static_cast<usize>(m_active) >= m_segments.size()) return;
    if (!m_segments[static_cast<usize>(m_active)].deleted) return;
    drop_segment(m, m_segments[static_cast<usize>(m_active)]);
    m_segments.erase(m_segments.begin() + m_active);
    m_active = -1;
}

u32 MfAggregateSourceObject::start(Marshaler& m, GuestAddr pd, GuestAddr time_format, GuestAddr position) {
    if (is_shutdown()) return kShutdown_;
    if (position == 0) return kPointer_;  // as the members ("Start(NULL position) -> 80004003")
    Item pos;
    if (!MfAttributeStore::read_propvariant(m, position, pos)) return kPointer_;
    MfGuid format{};
    if (time_format && !MfAttributeStore::read_guid(m, time_format, format)) return kPointer_;
    Item member_pos = pos;
    std::optional<u32> present_after;
    std::vector<std::tuple<GuestAddr, u32, bool>> sel;
    {
        std::unique_lock<std::recursive_mutex> lock(m_mu);
        if (m_shutdown) return kShutdown_;
        // Recorded "empty sequencer Start(NULL pd, VT_EMPTY) -> 80070057".
        if (next_segment(-1) < 0 && m_active < 0) return kInvalidArg_;
        u32 target_id = 0;
        i64 skip_at = 0;
        GuestAddr sel_pd = pd;
        if (pd && !(format == mfsession::MF_TIME_FORMAT_SEGMENT_OFFSET)) {
            // A segment MENewPresentation announced is now started, in the
            // order announced; one a skip made stale plays nothing (recorded
            // "skip far skip1": SINK_SWITCHED t2, STARTED_SOURCE t2,
            // MEEndOfPresentationSegment, ENDED t2, "skip far t2 audio
            // grabber: samples=0"). The session starts a presentation with
            // its topology's descriptor, the segment's own (every
            // presentation of one segment shares it), so the announcements
            // are counted per segment id.
            i32 idx = -1;
            u32 id = 0;
            if (!failed(segment_of(m, pd, idx, id))) {
                if (auto it = std::find(m_cancelled.begin(), m_cancelled.end(), id); it != m_cancelled.end()) {
                    m_cancelled.erase(it);
                    start_empty(m, pd_stream_indices(m, pd), member_pos, member_pos.vt == kVtI8_);
                    return kOk_;
                }
                if (auto it = std::find(m_presented.begin(), m_presented.end(), id); it != m_presented.end()) m_presented.erase(it);
            }
        }
        if (format == mfsession::MF_TIME_FORMAT_SEGMENT_OFFSET) {
            // Learn "Skipping to a Segment": the value MFCreateSequencerSegmentOffset made.
            auto off = pos.vt == kVtUnknown_ ? m_rt.table.find_as<MfSegmentOffsetObject>(pos.punk) : nullptr;
            if (!off) return kInvalidArg_;
            target_id = off->id();
            member_pos = Item{};
            member_pos.vt = kVtI8_;
            const i64 at = off->offset();
            skip_at = at;
            std::memcpy(member_pos.raw.data(), &at, 8);
            sel_pd = 0;
        } else if (!(format == MfGuid{})) {
            return mfsession::kMF_E_UNSUPPORTED_TIME_FORMAT;
        } else if (pd) {
            i32 idx = -1;
            if (const u32 hr = segment_of(m, pd, idx, target_id); failed(hr)) return hr;
            if (idx < 0) return mfsession::kMF_E_INVALIDREQUEST;  // a segment deleted since
        } else {
            const i32 idx = m_active >= 0 ? m_active : next_segment(-1);
            target_id = m_segments[static_cast<usize>(idx)].id;
        }
        i32 target = -1;
        for (usize i = 0; i < m_segments.size(); ++i)
            if (m_segments[i].id == target_id) target = static_cast<i32>(i);
        if (target < 0) return mfsession::kMF_E_SEQUENCER_UNKNOWN_SEGMENT_ID;
        if (target != m_active && m_active >= 0 && format == mfsession::MF_TIME_FORMAT_SEGMENT_OFFSET)
            return skip_to(m, lock, target, skip_at);
        if (target != m_active) {
            leave_active(m);
            m_active = -1;
            for (usize i = 0; i < m_segments.size(); ++i)
                if (m_segments[i].id == target_id) m_active = static_cast<i32>(i);
            m_next_presented = false;
            m_end_pending = false;
        }
        Segment& seg = m_segments[static_cast<usize>(m_active)];
        if (seg.skip_offset) {
            // The switched-to presentation of a skip starts at the skip's
            // offset (recorded "skip far t3 audio grabber: samples=37
            // first=5000000"), whatever position the session passes.
            const i64 at = *seg.skip_offset;
            seg.skip_offset.reset();
            member_pos = Item{};
            member_pos.vt = kVtI8_;
            std::memcpy(member_pos.raw.data(), &at, 8);
        }
        for (usize mi : seg.members) m_members[mi].ended = false;
        for (auto& st : m_streams)
            if (std::find(seg.members.begin(), seg.members.end(), st.member) != seg.members.end()) st.cut = false;
        // Learn "Using the Sequencer Source": when a segment is selected for
        // playback the next one is prerolled and MENewPresentation raised
        // (recorded before the session's MF_TOPOSTATUS_STARTED_SOURCE: so
        // ahead of MESourceStarted); then the segments UpdateTopology changed
        // (recorded "MENewPresentation ... id=1", "MESequencerSourceTopologyUpdated").
        // Every Start after the source's first (the session's switch to a
        // queued segment, a skip's target) raises it after its
        // MESourceStarted instead (recorded "skip far skip2 ... STARTED_SOURCE
        // t1, MENewPresentation ... id=2"; "sequencer event ... STARTED_SOURCE
        // t1, MENewPresentation ... id=2" in the second playthrough).
        if (!m_next_presented) {
            if (const i32 n = next_segment(m_active); n >= 0) {
                if (m_started_once) {
                    present_after = m_segments[static_cast<usize>(n)].id;
                } else {
                    present(m, static_cast<usize>(n));
                }
                m_next_presented = true;
            }
        }
        const bool active_updated = seg.updated;
        std::vector<u32> stale;
        if (active_updated) stale.swap(m_presented);
        for (usize i = 0; i < m_segments.size(); ++i) {
            if (!m_segments[i].updated) continue;
            m_segments[i].updated = false;
            present(m, i);
            Item v;
            v.vt = kVtUi4_;
            v.u32v = m_segments[i].id;
            post(m, events_ref(), kMESequencerSourceTopologyUpdated, kOk_, v);
        }
        if (active_updated) {
            // An UpdateTopology of the started segment pending at this Start:
            // the segment is presented again and what the session started
            // (the old topology) and the preroll announced before it end
            // with nothing played (recorded "Session sequencer":
            // MESessionStarted, MEEndOfPresentationSegment, ENDED t1, the t2
            // preroll switched and ended, then the updated t1 from 0; "t1
            // audio grabber: samples=60", one playthrough).
            for (u32 id : stale) m_cancelled.push_back(id);
            m_next_presented = false;
            m_start_cancelled = true;
            std::vector<usize> streams;
            for (usize si = 0; si < m_streams.size(); ++si)
                if (std::find(seg.members.begin(), seg.members.end(), m_streams[si].member) != seg.members.end())
                    streams.push_back(si);
            for (usize mi : seg.members) m_members[mi].ended = true;
            start_empty(m, streams, member_pos, member_pos.vt == kVtI8_);
            return kOk_;
        }
        m_playing = true;
        // The selection: @p pd's (NULL or a segment offset: the segment's
        // own), by stream id, onto each member's descriptor.
        for (const auto& [selected, sd] : pd_streams(m_rt, m, sel_pd ? sel_pd : seg.pd)) {
            u32 id = 0;
            (void)sd_id(m_rt, m, sd, id);
            (void)m_rt.release(m, sd);
            for (const auto& st : m_streams)
                if (st.id == id) sel.emplace_back(m_members[st.member].pd, st.member_index, selected);
        }
    }
    for (const auto& [mpd, index, selected] : sel) (void)vcall(m_rt, m, mpd, selected ? kPdSelect : kPdDeselect, {index});
    auto op = std::make_shared<Op>();
    op->kind = OpKind::Start;
    op->present_after = present_after;
    // "fresh VT_I8 0 source events: ... MESourceSeeked[00000000 VT_I8 0]":
    // a position is a seek even from stopped.
    op->seek = member_pos.vt == kVtI8_;
    op->position = member_pos;
    // Start(member pd, GUID_NULL, the position) per member; the member pd is
    // the first argument, filled in by run_op.
    Tmp t(m_rt, 48);
    if (!t.at) return kOutOfMemory_;
    (void)MfAttributeStore::write_guid(m, t.at, MfGuid{});
    for (u32 b = 0; b < 24; b += 4) (void)m.write_u32(t.at + 16 + b, 0);
    (void)m.write_u16(t.at + 16, member_pos.vt);
    if (member_pos.vt == kVtI8_) {
        u64 v = 0;
        std::memcpy(&v, member_pos.raw.data(), 8);
        (void)m.write_u64(t.at + 24, v);
    } else if (member_pos.vt != kVtEmpty_) {
        (void)MfAttributeStore::write_propvariant(m_rt, m, t.at + 16, member_pos);
    }
    const u32 hr = run_op(m, op, kStart, {t.at, t.at + 16});
    if (member_pos.vt == kVtUnknown_ && member_pos.punk) (void)m_rt.release(m, member_pos.punk);  // write_propvariant's
    return hr;
}

u32 MfAggregateSourceObject::stop_or_pause(Marshaler& m, OpKind kind) {
    if (is_shutdown()) return kShutdown_;
    if (kind == OpKind::Stop) {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        m_playing = false;
    }
    auto op = std::make_shared<Op>();
    op->kind = kind;
    return run_op(m, op, kind == OpKind::Stop ? kStop : kPause, {});
}

u32 MfAggregateSourceObject::set_rate(Marshaler& m, bool thin, float rate) {
    if (is_shutdown()) return kShutdown_;
    auto op = std::make_shared<Op>();
    op->kind = OpKind::Rate;
    op->thin = thin;
    op->rate = rate;
    return run_op(m, op, kRcSetRate, {thin ? 1u : 0u});
}

u32 MfAggregateSourceObject::run_op(Marshaler& m, std::shared_ptr<Op> op, u32 slot, const std::vector<u64>& rest) {
    std::vector<std::pair<GuestAddr, GuestAddr>> targets;  // member source, its pd (Start)
    std::vector<usize> indices;                            // their member indices
    {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        if (m_shutdown) return kShutdown_;
        // The active segment's members (the aggregate: every member).
        for (usize i : active_members()) {
            op->waiting.insert(i);
            m_rt.add_ref(m, m_members[i].source);
            targets.emplace_back(m_members[i].source, m_members[i].pd);
            indices.push_back(i);
        }
        if (targets.empty()) return kInvalidArg_;
        m_ops.push_back(op);
    }
    std::vector<std::pair<usize, u32>> fails;
    for (usize i = 0; i < targets.size(); ++i) {
        const GuestAddr src = targets[i].first;
        u32 hr = 0;
        if (op->kind == OpKind::Start) {
            hr = vcall(m_rt, m, src, slot, {targets[i].second, rest[0], rest[1]});
        } else if (op->kind == OpKind::Rate) {
            GuestAddr rc = 0;
            hr = get_service(m_rt, m, src, mfsrc::MF_RATE_CONTROL_SERVICE, mfsrc::kIidIMFRateControl, rc);
            if (!failed(hr) && rc) {
                u32 bits = 0;
                std::memcpy(&bits, &op->rate, 4);
                std::vector<u64> a{rc, rest[0], bits};
                hr = m_rt.call(m, rc, slot, a.data(), a.size());
                (void)m_rt.release(m, rc);
            }
        } else {
            hr = vcall(m_rt, m, src, slot, {});
        }
        (void)m_rt.release(m, src);
        if (failed(hr)) fails.emplace_back(indices[i], hr);
    }
    std::lock_guard<std::recursive_mutex> lock(m_mu);
    if (!fails.empty() && fails.size() == targets.size()) {
        // Every member refused at once: the call's own failure, no event.
        auto it = std::find(m_ops.begin(), m_ops.end(), op);
        if (it != m_ops.end()) m_ops.erase(it);
        for (auto& [s, ms] : op->announce) (void)m_rt.release(m, ms);
        return fails.front().second;
    }
    // A member that refused at once completes its part with that failure
    // (the aggregate posts it as its own event's status, as an asynchronous
    // member failure: "fresh stream 1 deselected ... MESourceStarted[80070057]").
    const OpKind kind = op->kind;
    for (const auto& [i, hr] : fails) member_done(m, i, kind, hr);
    return kOk_;
}

u32 MfAggregateSourceObject::shutdown(Marshaler& m) {
    std::vector<Member> members;
    std::vector<Stream> streams;
    std::vector<Segment> segments;
    std::vector<GuestAddr> foreign;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        if (m_shutdown) return kShutdown_;
        m_shutdown = true;
        members = m_members;
        for (auto& mb : m_members) mb = Member{};
        streams.swap(m_streams);
        segments.swap(m_segments);
        m_active = -1;
        m_playing = false;
        drop_held(m);
        foreign.swap(m_foreign);
        m_presented.clear();
        m_cancelled.clear();
        for (auto& op : m_ops)
            for (auto& [s, ms] : op->announce) (void)m_rt.release(m, ms);
        m_ops.clear();
    }
    for (auto& seg : segments) drop_segment(m, seg);
    // "foreign references held after Shutdown: 0".
    for (GuestAddr f : foreign) (void)m_rt.release(m, f);
    if (auto q = events_ref()) (void)q->shutdown(m);
    for (auto& s : streams) {
        if (s.obj) s.obj->detach(m);
        if (s.cell) (void)m_rt.release(m, s.cell);
        if (s.sd) (void)m_rt.release(m, s.sd);
        if (s.member_stream) (void)m_rt.release(m, s.member_stream);
        if (s.stream_callback) (void)m_rt.release(m, s.stream_callback);
    }
    // The members are shut down with it ("a.m4a GetCharacteristics after
    // aggregate Shutdown -> c00d3e85").
    for (auto& mb : members) {
        if (mb.source) (void)vcall(m_rt, m, mb.source, kShutdownSlot, {});
        if (mb.pd) (void)m_rt.release(m, mb.pd);
        if (mb.source) (void)m_rt.release(m, mb.source);
    }
    return kOk_;
}

u32 MfAggregateSourceObject::rate_bound(Marshaler& m, u32 slot, u32 direction, bool thin, float& out) {
    std::vector<GuestAddr> srcs;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        if (m_shutdown) return kShutdown_;
        srcs = live_sources(m);
    }
    // The rates every member supports: the largest slowest rate and the
    // fastest rate nearest zero ("direct GetFastestRate(forward, unthinned)
    // -> 1000000", "(reverse) -> -1000000", "GetSlowestRate -> 0" over
    // members with those bounds).
    u32 hr = kOk_;
    bool first = true;
    Tmp t(m_rt, 8);
    for (GuestAddr s : srcs) {
        if (!failed(hr)) {
            GuestAddr rs = 0;
            hr = get_service(m_rt, m, s, mfsrc::MF_RATE_CONTROL_SERVICE, mfsrc::kIidIMFRateSupport, rs);
            if (!failed(hr) && rs) {
                (void)write_f32(m, t.at, 0);
                hr = vcall(m_rt, m, rs, slot, {direction, thin ? 1u : 0u, t.at});
                const float r = read_f32(m, t.at);
                if (!failed(hr)) {
                    if (first) out = r;
                    else if (slot == kRsSlowest) out = std::abs(r) > std::abs(out) ? r : out;
                    else out = std::abs(r) < std::abs(out) ? r : out;
                    first = false;
                }
                (void)m_rt.release(m, rs);
            }
        }
        (void)m_rt.release(m, s);
    }
    return hr;
}

u32 MfAggregateSourceObject::is_rate_supported(Marshaler& m, bool thin, float rate, float& nearest) {
    std::vector<GuestAddr> srcs;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        if (m_shutdown) return kShutdown_;
        srcs = live_sources(m);
    }
    // Supported when every member supports it ("direct IsRateSupported(2.0)
    // -> 00000000 2.000"); the first refusal gives its nearest rate.
    u32 hr = kOk_;
    nearest = rate;
    Tmp t(m_rt, 8);
    for (GuestAddr s : srcs) {
        if (!failed(hr)) {
            GuestAddr rs = 0;
            hr = get_service(m_rt, m, s, mfsrc::MF_RATE_CONTROL_SERVICE, mfsrc::kIidIMFRateSupport, rs);
            if (!failed(hr) && rs) {
                u32 bits = 0;
                std::memcpy(&bits, &rate, 4);
                (void)write_f32(m, t.at, rate);
                std::vector<u64> a{rs, thin ? 1u : 0u, bits, t.at};
                hr = m_rt.call(m, rs, kRsIsSupported, a.data(), a.size());
                if (failed(hr)) nearest = read_f32(m, t.at);
                (void)m_rt.release(m, rs);
            }
        }
        (void)m_rt.release(m, s);
    }
    return hr;
}

u32 MfAggregateSourceObject::stream_request(Marshaler& m, usize index, GuestAddr token) {
    GuestAddr ms = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        if (m_shutdown || index >= m_streams.size()) return kShutdown_;
        // A stream a skip or a cancelled preroll ended: its MEEndOfStream
        // (queued with the start) is the answer; nothing more is delivered.
        if (m_streams[index].cut) return kOk_;
        ms = m_streams[index].member_stream;
        if (ms) m_rt.add_ref(m, ms);
    }
    if (!ms) return kShutdown_;
    // The member stream's own answer ("direct stream 0 RequestSample after
    // Stop -> c00d3e9b"); its MEMediaSample comes back as the aggregate
    // stream's.
    const u32 hr = vcall(m_rt, m, ms, kRequestSample, {token});
    (void)m_rt.release(m, ms);
    return hr;
}

// ---------------------------------------------------------------- member events

u32 MfAggregateSourceObject::arm_member(Marshaler& m, usize i) {
    GuestAddr src = 0, cb = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        if (m_shutdown || i >= m_members.size()) return kShutdown_;
        src = m_members[i].source;
        cb = m_callback;
    }
    // The state is the member, so one callback serves every member.
    const u32 hr = vcall(m_rt, m, src, kBeginGetEvent, {cb, src});
    return hr == kMultipleBegin_ ? kOk_ : hr;  // "MFCreateAggregateSource(the same source twice) -> 00000000"
}

u32 MfAggregateSourceObject::arm_stream(Marshaler& m, usize s) {
    GuestAddr ms = 0, cb = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        if (m_shutdown || s >= m_streams.size() || !m_streams[s].member_stream) return kShutdown_;
        ms = m_streams[s].member_stream;
        if (!m_streams[s].stream_callback) {
            std::weak_ptr<MfAggregateSourceObject> weak = weak_from_this();
            m_streams[s].stream_callback =
                m_rt.table.create(m, std::make_shared<MfHostCallbackObject>([weak, s](Marshaler& wm, GuestAddr r) {
                                      if (auto self = weak.lock()) {
                                          const GuestAddr gen = result_state(self->m_rt, wm, r);
                                          self->on_stream_event(wm, s, gen, r);
                                      }
                                  }),
                                  MfIface::AsyncCallback);
        }
        cb = m_streams[s].stream_callback;
        if (!cb) return kOutOfMemory_;
        m_rt.add_ref(m, ms);
    }
    const u32 hr = vcall(m_rt, m, ms, kBeginGetEvent, {cb, ms});
    (void)m_rt.release(m, ms);
    return hr;
}

void MfAggregateSourceObject::on_member_event(Marshaler& m, GuestAddr result) {
    const GuestAddr src = result_state(m_rt, m, result);
    std::vector<usize> idx;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        if (m_shutdown) return;
        for (usize i = 0; i < m_members.size(); ++i)
            if (m_members[i].source == src) idx.push_back(i);
    }
    if (idx.empty()) return;
    const usize i = idx.front();
    Tmp t(m_rt, 64);
    if (!t.at) return;
    (void)m.write_ptr(t.at, 0);
    if (failed(vcall(m_rt, m, src, kEndGetEvent, {result, t.at}))) return;  // the member shut down
    const GuestAddr ev = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    if (!ev) {
        (void)arm_member(m, i);
        return;
    }
    (void)vcall(m_rt, m, ev, kEvGetType, {t.at + 8});
    (void)vcall(m_rt, m, ev, kEvGetStatus, {t.at + 12});
    const u32 type = m.read_u32(t.at + 8).value_or(0);
    const u32 status = m.read_u32(t.at + 12).value_or(0);
    for (u32 b = 0; b < 24; b += 4) (void)m.write_u32(t.at + 16 + b, 0);
    (void)vcall(m_rt, m, ev, kEvGetValue, {t.at + 16});
    Item value;
    (void)MfAttributeStore::read_propvariant(m, t.at + 16, value);
    const GuestAddr punk = value.vt == kVtUnknown_ ? value.punk : 0;  // GetValue's reference

    using namespace mfsrc;
    if ((type == kMeNewStream || type == kMeUpdatedStream) && punk) {
        // The member stream: its descriptor's id names the aggregate stream.
        GuestAddr sd = 0;
        u32 id = 0;
        if (!failed(out_call(m_rt, m, punk, kStreamGetSd, {}, sd)) && sd) {
            (void)sd_id(m_rt, m, sd, id);
            (void)m_rt.release(m, sd);
        }
        bool rearm = false;
        usize rearm_s = 0;
        GuestAddr old = 0;
        {
            std::lock_guard<std::recursive_mutex> lock(m_mu);
            for (usize s = 0; s < m_streams.size(); ++s) {
                Stream& st = m_streams[s];
                if (st.member != i || st.member_sd_id != id) continue;
                if (st.member_stream != punk) {
                    old = st.member_stream;
                    m_rt.add_ref(m, punk);
                    st.member_stream = punk;
                    rearm = true;
                    rearm_s = s;
                }
                for (auto& op : m_ops)
                    if (op->kind == OpKind::Start && op->waiting.count(i)) {
                        m_rt.add_ref(m, punk);
                        op->announce.emplace_back(s, punk);
                        break;
                    }
            }
        }
        if (old) (void)m_rt.release(m, old);
        if (rearm) (void)arm_stream(m, rearm_s);
    } else if (type == kMeSourceStarted || type == kMeSourceSeeked) {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        member_done(m, i, OpKind::Start, status);
    } else if (type == kMeSourceStopped) {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        member_done(m, i, OpKind::Stop, status);
    } else if (type == kMeSourcePaused) {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        member_done(m, i, OpKind::Pause, status);
    } else if (type == kMeSourceRateChanged) {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        member_done(m, i, OpKind::Rate, status);
    } else if (type == kMeEndOfPresentation) {
        // Learn MEEndOfPresentation: every stream of the presentation ended,
        // so the aggregate's comes after every member's.
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        const auto act = active_members();
        if (!m_shutdown && m_playing && std::find(act.begin(), act.end(), i) != act.end() && !m_members[i].ended) {
            m_members[i].ended = true;
            bool all = true;
            for (usize k : act) all = all && m_members[k].ended;
            if (all) {
                if (failed(status)) post(m, events_ref(), kMeEndOfPresentation, status, Item{});
                else segment_end(m);
            }
        }
    } else {
        // MEError and every other source event: the aggregate's own.
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        if (auto q = events_ref(); !m_shutdown && q) (void)q->queue_event(m, ev);
    }
    if (punk) (void)m_rt.release(m, punk);
    (void)m_rt.release(m, ev);
    (void)arm_member(m, i);
}

void MfAggregateSourceObject::on_stream_event(Marshaler& m, usize s, GuestAddr generator, GuestAddr result) {
    {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        if (m_shutdown || s >= m_streams.size()) return;
    }
    Tmp t(m_rt, 16);
    if (!t.at) return;
    (void)m.write_ptr(t.at, 0);
    if (failed(vcall(m_rt, m, generator, kEndGetEvent, {result, t.at}))) return;
    const GuestAddr ev = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    bool current = false;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        current = !m_shutdown && s < m_streams.size() && m_streams[s].member_stream == generator;
        if (current && ev && m_streams[s].cut) {
            // The segment was ended (DeleteTopology / ForceEndOfPresentation):
            // its member stream's remaining events are not the source's.
        } else if (current && ev) {
            bool pending = false;
            for (const auto& op : m_ops) pending = pending || op->kind != OpKind::Rate;
            if (pending) {
                // Held until the aggregate's own source event is out
                // (Learn: MESourceStarted before MEStreamStarted).
                m_rt.add_ref(m, ev);
                m_held.push_back({s, ev});
            } else {
                forward_stream_event(m, s, ev, 0);
            }
        }
    }
    if (ev) (void)m_rt.release(m, ev);
    if (current) (void)arm_stream(m, s);
}

void MfAggregateSourceObject::member_done(Marshaler& m, usize member, OpKind kind, u32 status) {
    for (auto& op : m_ops) {
        if (op->kind != kind || !op->waiting.count(member)) continue;
        op->waiting.erase(member);
        if (failed(status) && !failed(op->status)) op->status = status;
        break;
    }
    complete_ops(m);
}

std::shared_ptr<MfAggregateStreamObject> MfAggregateSourceObject::ensure_stream(Marshaler& m, usize s) {
    Stream& st = m_streams[s];
    if (st.obj) return st.obj;
    Tmp t(m_rt, 8);
    if (!t.at || failed(m_mgr.events().create_queue(m, t.at))) return nullptr;
    const GuestAddr qcell = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    auto q = m_rt.table.find_as<MfEventQueueObject>(qcell);
    if (!q) return nullptr;
    m_rt.add_ref(m, st.sd);
    (void)m_rt.table.add_ref(m_self);  // the stream's reference on its source while attached
    auto obj = std::make_shared<MfAggregateStreamObject>(m_rt, weak_from_this(), s, st.sd, q, qcell, m_self);
    st.cell = m_rt.table.create(m, obj, MfIface::MediaStream);
    if (!st.cell) {
        obj->on_final_release(m);
        return nullptr;
    }
    st.obj = obj;
    return obj;
}

void MfAggregateSourceObject::post(Marshaler& m, const std::shared_ptr<MfEventQueueObject>& q, u32 type, u32 status, const Item& value,
                                   const MfGuid& ext) {
    if (!q) return;
    const GuestAddr ev = m_mgr.events().new_event(m, type, ext, status, value);
    if (!ev) return;
    (void)q->queue_event(m, ev);
    (void)m_rt.release(m, ev);
}

void MfAggregateSourceObject::forward_stream_event(Marshaler& m, usize s, GuestAddr ev, u32 as_type) {
    if (s >= m_streams.size() || !m_streams[s].obj) return;
    const auto q = m_streams[s].obj->events_ref();
    if (!q) return;
    Tmp t(m_rt, 40);
    if (!t.at) return;
    (void)vcall(m_rt, m, ev, kEvGetType, {t.at});
    const u32 type = m.read_u32(t.at).value_or(0);
    if (as_type == 0 || as_type == type) {
        (void)q->queue_event(m, ev);  // the member's event as it is
        return;
    }
    (void)vcall(m_rt, m, ev, kEvGetStatus, {t.at + 4});
    for (u32 b = 0; b < 24; b += 4) (void)m.write_u32(t.at + 8 + b, 0);
    (void)vcall(m_rt, m, ev, kEvGetValue, {t.at + 8});
    Item value;
    (void)MfAttributeStore::read_propvariant(m, t.at + 8, value);
    const GuestAddr ne = m_mgr.events().new_event(m, as_type, MfGuid{}, m.read_u32(t.at + 4).value_or(0), value);
    if (value.vt == kVtUnknown_ && value.punk) (void)m_rt.release(m, value.punk);
    if (!ne) return;
    (void)vcall(m_rt, m, ev, kAttrCopyAll, {ne});
    (void)q->queue_event(m, ne);
    (void)m_rt.release(m, ne);
}

void MfAggregateSourceObject::drop_held(Marshaler& m) {
    for (auto& h : m_held) (void)m_rt.release(m, h.event);
    m_held.clear();
}

void MfAggregateSourceObject::complete_ops(Marshaler& m) {
    using namespace mfsrc;
    while (!m_ops.empty() && m_ops.front()->waiting.empty()) {
        std::shared_ptr<Op> op = m_ops.front();
        m_ops.pop_front();
        if (m_shutdown) {
            for (auto& [s, ms] : op->announce) (void)m_rt.release(m, ms);
            continue;
        }
        const auto q = events_ref();
        switch (op->kind) {
            case OpKind::Start: {
                std::sort(op->announce.begin(), op->announce.end(),
                          [](const auto& a, const auto& b) { return a.first < b.first; });
                if (failed(op->status)) {
                    // "fresh stream 1 deselected source events:
                    // MESourceStarted[80070057 VT_EMPTY]" and nothing else.
                    for (auto& [s, ms] : op->announce) (void)m_rt.release(m, ms);
                    drop_held(m);
                    op->after.clear();
                    post(m, q, kMeSourceStarted, op->status, Item{});
                    break;
                }
                // "MENewStream[... id=2],MENewStream[... id=3],MESourceSeeked
                // [00000000 VT_I8 0],MESourceCharacteristicsChanged" first;
                // "after restart: MEUpdatedStream ..., MESourceStarted[VT_EMPTY]".
                usize last = static_cast<usize>(-1);
                for (auto& [s, ms] : op->announce) {
                    if (s != last) {
                        last = s;
                        if (ensure_stream(m, s)) {
                            Stream& st = m_streams[s];
                            post(m, q, st.announced ? kMeUpdatedStream : kMeNewStream, kOk_, item_unknown(st.cell));
                            st.announced = true;
                        }
                    }
                    (void)m_rt.release(m, ms);
                }
                post(m, q, op->seek ? kMeSourceSeeked : kMeSourceStarted, kOk_, op->seek ? op->position : Item{});
                if (op->present_after)
                    for (usize i = 0; i < m_segments.size(); ++i)
                        if (m_segments[i].id == *op->present_after) present(m, i);
                if (!m_started_once) post(m, q, kMeSourceCharacteristicsChanged, kOk_, Item{});
                m_started_once = true;
                m_seek_now = op->seek;
                break;
            }
            case OpKind::Stop: post(m, q, kMeSourceStopped, op->status, Item{}); break;
            case OpKind::Pause: post(m, q, kMeSourcePaused, op->status, Item{}); break;
            case OpKind::Rate:
                // "direct GetRate after the rate event: thin=0 rate=2.000".
                if (!failed(op->status)) {
                    m_thin = op->thin;
                    m_rate = op->rate;
                }
                post(m, q, kMeSourceRateChanged, op->status, Item{});
                break;
        }
        if (op->kind == OpKind::Rate) continue;
        // The held stream events, as the aggregate's streams': a seek's
        // "MEStreamSeeked[00000000 VT_I8 0]", a start's MEStreamStarted.
        std::vector<Held> held;
        held.swap(m_held);
        for (auto& h : held) {
            u32 as = 0;
            if (op->kind == OpKind::Start) {
                Tmp t(m_rt, 8);
                (void)vcall(m_rt, m, h.event, kEvGetType, {t.at});
                const u32 type = m.read_u32(t.at).value_or(0);
                if (type == kMeStreamStarted || type == kMeStreamSeeked) as = m_seek_now ? kMeStreamSeeked : kMeStreamStarted;
            }
            forward_stream_event(m, h.stream, h.event, as);
            (void)m_rt.release(m, h.event);
        }
        for (const auto& a : op->after) {
            if (!a.stream) {
                post(m, q, a.type, kOk_, a.value);
                continue;
            }
            auto st = ensure_stream(m, *a.stream);
            if (st) post(m, st->events_ref(), a.type, kOk_, a.value);
        }
    }
}

// ---------------------------------------------------------------- segments

void MfAggregateSourceObject::segment_end(Marshaler& m) {
    if (m_shutdown || m_active < 0) return;
    Segment& seg = m_segments[static_cast<usize>(m_active)];
    // Learn "Sequencer Source Events": MEEndOfPresentationSegment when
    // another segment follows (recorded "sequencer event
    // MEEndOfPresentationSegment" then the switch to t2), MEEndOfPresentation
    // for the last one ("MEEndOfPresentation and MESessionEnded ... are not
    // sent unless the last segment has the SequencerTopologyFlags_Last
    // flag"; Learn "Deleting Topologies": a deleted active segment that is
    // the last one ends the presentation, recorded "sequencer offset event
    // MEEndOfPresentation" after DeleteTopology(id2)).
    if (const i32 n = next_segment(m_active); n >= 0) {
        if (!m_next_presented) {
            present(m, static_cast<usize>(n));
            m_next_presented = true;
        }
        m_playing = false;
        post(m, events_ref(), kMEEndOfPresentationSegment, kOk_, Item{});
    } else if ((seg.flags & mfsession::kSequencerTopologyFlags_Last) || seg.deleted) {
        m_playing = false;
        post(m, events_ref(), mfsrc::kMeEndOfPresentation, kOk_, Item{});
    } else {
        m_end_pending = true;  // the next AppendTopology continues the presentation
    }
}

void MfAggregateSourceObject::cut_active(Marshaler& m, std::unique_lock<std::recursive_mutex>& lock) {
    if (m_active < 0) return;
    std::vector<GuestAddr> srcs;
    const auto act = active_members();
    for (usize mi : act) {
        m_members[mi].ended = true;
        m_rt.add_ref(m, m_members[mi].source);
        srcs.push_back(m_members[mi].source);
    }
    // Its streams end (MEEndOfStream, so the session drains them) and their
    // member streams' later events are dropped.
    for (usize si = 0; si < m_streams.size(); ++si) {
        Stream& st = m_streams[si];
        if (std::find(act.begin(), act.end(), st.member) == act.end()) continue;
        st.cut = true;
        if (st.obj) post(m, st.obj->events_ref(), mfsrc::kMeEndOfStream, kOk_, Item{});
    }
    std::vector<Held> keep;
    for (auto& h : m_held) {
        if (std::find(act.begin(), act.end(), m_streams[h.stream].member) != act.end()) (void)m_rt.release(m, h.event);
        else keep.push_back(h);
    }
    m_held.swap(keep);
    segment_end(m);
    lock.unlock();
    for (GuestAddr src : srcs) {
        (void)vcall(m_rt, m, src, kStop, {});
        (void)m_rt.release(m, src);
    }
    lock.lock();
}

u32 MfAggregateSourceObject::segment_of(Marshaler& m, GuestAddr pd, i32& index, u32& id) {
    index = -1;
    id = 0;
    if (pd == 0) return kInvalidArg_;  // recorded "GetPresentationContext(NULL pd) -> 80070057"
    // The context attribute through IMFAttributes::GetUnknown (any
    // descriptor): recorded "GetPresentationContext(foreign pd) -> c00d36e6".
    Tmp t(m_rt, 40);
    if (!t.at) return kOutOfMemory_;
    (void)MfAttributeStore::write_guid(m, t.at, m_context_key);
    (void)MfAttributeStore::write_guid(m, t.at + 16, kIID_IUnknown);
    (void)m.write_ptr(t.at + 32, 0);
    if (const u32 hr = vcall(m_rt, m, pd, kAttrGetUnknown, {t.at, t.at + 16, t.at + 32}); failed(hr)) return hr;
    const GuestAddr ctx_cell = static_cast<GuestAddr>(m.read_ptr(t.at + 32).value_or(0));
    auto ctx = m_rt.table.find_as<MfSequencerContextObject>(ctx_cell);
    if (ctx_cell) (void)m_rt.release(m, ctx_cell);
    if (!ctx || ctx->owner() != this) return mfsession::kMF_E_ATTRIBUTENOTFOUND;
    id = ctx->id();
    for (usize i = 0; i < m_segments.size(); ++i)
        if (m_segments[i].id == id) index = static_cast<i32>(i);
    return kOk_;
}

u32 MfAggregateSourceObject::append_topology(Marshaler& m, GuestAddr topology, u32 flags, GuestAddr out_id) {
    if (topology == 0) return kInvalidArg_;  // recorded "AppendTopology(NULL) -> 80070057"
    std::lock_guard<std::recursive_mutex> lock(m_mu);
    if (m_shutdown) return kShutdown_;
    Segment seg;
    seg.id = m_next_id++;  // recorded ids 1, 2, 3; "AppendTopology(t1, 0, NULL id)" uses one (the next is 3)
    seg.flags = flags;
    if (const u32 hr = build_segment(m, seg, topology); failed(hr)) {
        drop_segment(m, seg);
        // Recorded "foreign AppendTopology(Last) -> 80004002 id=1": the id
        // is written for a refused foreign topology.
        if (hr == kNoInterface_ && out_id) (void)m.write_u32(out_id, seg.id);
        return hr;
    }
    m_segments.push_back(seg);
    const usize index = m_segments.size() - 1;
    // Learn "Adding Topologies": the preroll list is refreshed when a
    // topology is added; a playing segment with no successor yet gets its
    // MENewPresentation now, and one that already ended continues.
    if (m_active >= 0 && next_segment(m_active) == static_cast<i32>(index)) {
        if ((m_playing || m_end_pending) && !m_next_presented) {
            present(m, index);
            m_next_presented = true;
        }
        if (m_end_pending) {
            m_end_pending = false;
            m_playing = false;
            post(m, events_ref(), kMEEndOfPresentationSegment, kOk_, Item{});
        }
    }
    // Recorded "AppendTopology(t1, 0, NULL id) -> 00000000": the id is optional.
    if (out_id) (void)m.write_u32(out_id, seg.id);
    return kOk_;
}

u32 MfAggregateSourceObject::delete_topology(Marshaler& m, u32 id) {
    std::unique_lock<std::recursive_mutex> lock(m_mu);
    if (m_shutdown) return kShutdown_;
    i32 index = -1;
    for (usize i = 0; i < m_segments.size(); ++i)
        if (m_segments[i].id == id) index = static_cast<i32>(i);
    if (index < 0) return mfsession::kMF_E_SEQUENCER_UNKNOWN_SEGMENT_ID;  // "DeleteTopology(12345) -> c00d61ac"
    if (index == m_active) {
        // Kept while it is the active one (recorded "args DeleteTopology(id1)
        // again -> 00000000" and its descriptor still "id=1 topology=t1").
        Segment& seg = m_segments[static_cast<usize>(index)];
        if (seg.deleted) return kOk_;
        seg.deleted = true;
        if (m_playing) {
            // Learn "Deleting Topologies": playback of the active segment
            // stops; recorded "sequencer offset event MEExtendedType ->
            // 00000000 extended=... {26bfb9e6-...} value=VT_EMPTY" then its end.
            post(m, events_ref(), kMEExtendedType, kOk_, Item{}, kSegmentDeletedExtType_);
            cut_active(m, lock);
        }
        return kOk_;
    }
    const bool was_next = m_active >= 0 && next_segment(m_active) == index && m_next_presented;
    drop_segment(m, m_segments[static_cast<usize>(index)]);
    m_segments.erase(m_segments.begin() + index);
    if (m_active > index) --m_active;
    if (was_next) {
        // The preroll list follows the input list (Learn "Adding Topologies").
        m_next_presented = false;
        if (m_playing)
            if (const i32 n = next_segment(m_active); n >= 0) {
                present(m, static_cast<usize>(n));
                m_next_presented = true;
            }
    }
    return kOk_;
}

u32 MfAggregateSourceObject::update_topology(Marshaler& m, u32 id, GuestAddr topology) {
    std::lock_guard<std::recursive_mutex> lock(m_mu);
    if (m_shutdown) return kShutdown_;
    i32 index = -1;
    for (usize i = 0; i < m_segments.size(); ++i)
        if (m_segments[i].id == id) index = static_cast<i32>(i);
    // Recorded "UpdateTopology(12345, t1) -> 00000000" and "UpdateTopology
    // (id3, NULL) -> 00000000" (Windows keeps the NULL and faults on a later
    // use of that entry; the segment keeps its topology here).
    if (index < 0 || topology == 0) return kOk_;
    Segment& seg = m_segments[static_cast<usize>(index)];
    if (const u32 hr = build_segment(m, seg, topology); failed(hr)) return hr;
    // Learn MESequencerSourceTopologyUpdated: "raised ... when UpdateTopology
    // completes asynchronously", the value the segment id; recorded after
    // the start that follows ("MENewPresentation ... id=1",
    // "MESequencerSourceTopologyUpdated"), at once while playing.
    seg.updated = true;
    if (m_playing) {
        seg.updated = false;
        present(m, static_cast<usize>(index));
        Item v;
        v.vt = kVtUi4_;
        v.u32v = id;
        post(m, events_ref(), kMESequencerSourceTopologyUpdated, kOk_, v);
    }
    return kOk_;
}

u64 MfAggregateSourceObject::call_sequencer(u32 slot, Marshaler& m) {
    switch (slot) {
        case 3:  // AppendTopology(IMFTopology*, DWORD dwFlags, MFSequencerElementId* pdwId)
            return append_topology(m, m.arg_ptr(1), m.arg32(2), m.arg_ptr(3));
        case 4:  // DeleteTopology(MFSequencerElementId)
            return delete_topology(m, m.arg32(1));
        case 5: {  // GetPresentationContext(IMFPresentationDescriptor*, MFSequencerElementId*, IMFTopology**)
            const GuestAddr pid = m.arg_ptr(2), ptopo = m.arg_ptr(3);
            std::lock_guard<std::recursive_mutex> lock(m_mu);
            if (m_shutdown) return kShutdown_;
            i32 index = -1;
            u32 id = 0;
            if (const u32 hr = segment_of(m, m.arg_ptr(1), index, id); failed(hr)) return hr;  // outputs untouched
            // Learn: both outputs optional; a segment gone since is
            // MF_S_SEQUENCER_CONTEXT_CANCELED with no topology.
            if (pid) (void)m.write_u32(pid, id);
            GuestAddr t = index >= 0 ? m_segments[static_cast<usize>(index)].topology : 0;
            if (ptopo) {
                if (t) m_rt.add_ref(m, t);
                (void)m.write_ptr(ptopo, t);
            }
            return index >= 0 ? kOk_ : mfsession::kMF_S_SEQUENCER_CONTEXT_CANCELED;
        }
        case 6:  // UpdateTopology(MFSequencerElementId, IMFTopology*)
            return update_topology(m, m.arg32(1), m.arg_ptr(2));
        case 7: {  // UpdateTopologyFlags(MFSequencerElementId, DWORD)
            std::lock_guard<std::recursive_mutex> lock(m_mu);
            if (m_shutdown) return kShutdown_;
            for (auto& seg : m_segments)
                if (seg.id == m.arg32(1)) {
                    seg.flags = m.arg32(2);  // recorded "UpdateTopologyFlags(id1, 0xF0) -> 00000000"
                    return kOk_;
                }
            return mfsession::kMF_E_SEQUENCER_UNKNOWN_SEGMENT_ID;  // "UpdateTopologyFlags(12345, 0) -> c00d61ac"
        }
        default: return kNotImpl_;
    }
}

u64 MfAggregateSourceObject::call_topology_provider(Marshaler& m) {
    // GetMediaSourceTopology(IMFPresentationDescriptor*, IMFTopology**)
    const GuestAddr out = m.arg_ptr(2);
    std::lock_guard<std::recursive_mutex> lock(m_mu);
    if (m_shutdown) return kShutdown_;
    i32 index = -1;
    u32 id = 0;
    if (const u32 hr = segment_of(m, m.arg_ptr(1), index, id); failed(hr)) return hr;  // "(NULL pd) -> 80070057"
    if (out == 0) return kPointer_;
    // Not recorded: a segment deleted since has no source topology.
    if (index < 0) return mfsession::kMF_E_INVALIDREQUEST;
    const GuestAddr t = m_segments[static_cast<usize>(index)].copy;
    m_rt.add_ref(m, t);
    return m.write_ptr(out, t).is_ok() ? kOk_ : kPointer_;
}

u64 MfAggregateSourceObject::call_presentation_provider(Marshaler& m) {
    // ForceEndOfPresentation(IMFPresentationDescriptor*): Learn "Notifies the
    // source when playback has reached the end of a segment".
    std::unique_lock<std::recursive_mutex> lock(m_mu);
    if (m_shutdown) return kShutdown_;
    i32 index = -1;
    u32 id = 0;
    if (const u32 hr = segment_of(m, m.arg_ptr(1), index, id); failed(hr)) return hr;
    if (index >= 0 && index == m_active && m_playing) cut_active(m, lock);
    return kOk_;
}

// ---------------------------------------------------------------- creation

u32 mf_create_aggregate_source(MfPlatManager& mgr, Marshaler& m, GuestAddr collection, GuestAddr out) {
    MfRuntime& rt = mgr.runtime();
    if (collection == 0) {
        // "MFCreateAggregateSource(NULL, out): exception c0000005".
        (void)m.raise_access_violation(false, 0);
        return kOk_;
    }
    if (out == 0) return kInvalidArg_;  // "MFCreateAggregateSource(coll, NULL) -> 80070057"
    (void)m.write_ptr(out, 0);
    Tmp t(rt, 8);
    if (!t.at) return kOutOfMemory_;
    (void)m.write_u32(t.at, 0);
    if (const u32 hr = vcall(rt, m, collection, kCollCount, {t.at}); failed(hr)) return hr;
    const u32 n = m.read_u32(t.at).value_or(0);
    if (n == 0) return kInvalidArg_;  // Learn; "MFCreateAggregateSource(empty) -> 80070057"
    std::vector<GuestAddr> sources, identities;
    auto drop = [&] {
        for (GuestAddr s : sources) (void)rt.release(m, s);
    };
    for (u32 i = 0; i < n; ++i) {
        GuestAddr el = 0;
        if (const u32 hr = out_call(rt, m, collection, kCollGet, {i}, el); failed(hr) || !el) {
            drop();
            return failed(hr) ? hr : kInvalidArg_;
        }
        const GuestAddr src = qi(rt, m, el, mfsrc::kIidIMFMediaSource);
        (void)rt.release(m, el);
        if (!src) {
            drop();
            return kNoInterface_;  // "MFCreateAggregateSource(a media type) -> 80004002"
        }
        // The same source twice is one member (one subscription: "the same
        // source twice -> 00000000"), by COM identity.
        const GuestAddr id = qi(rt, m, src, kIID_IUnknown);
        if (id) (void)rt.release(m, id);
        if (std::find(identities.begin(), identities.end(), id) != identities.end()) {
            (void)rt.release(m, src);
            continue;
        }
        identities.push_back(id);
        sources.push_back(src);
    }
    auto obj = std::make_shared<MfAggregateSourceObject>(mgr, false);
    const GuestAddr cell = rt.table.create(m, obj, MfIface::MediaSourceEx);
    if (!cell) {
        drop();
        return kOutOfMemory_;
    }
    if (const u32 hr = obj->init(m, std::move(sources), cell); failed(hr)) {
        (void)rt.table.release(m, cell);
        return hr;
    }
    return m.write_ptr(out, cell).is_ok() ? kOk_ : kPointer_;
}

u32 mf_create_sequencer_source(MfPlatManager& mgr, Marshaler& m, GuestAddr reserved, GuestAddr out) {
    // Learn MFCreateSequencerSource: pReserved "must be NULL"; recorded
    // "MFCreateSequencerSource(reserved non-NULL) -> 00000000" (ignored) and
    // "(NULL, NULL) -> 80004003".
    (void)reserved;
    if (out == 0) return kPointer_;
    (void)m.write_ptr(out, 0);
    MfRuntime& rt = mgr.runtime();
    auto obj = std::make_shared<MfAggregateSourceObject>(mgr, true);
    const GuestAddr cell = rt.table.create(m, obj, MfIface::MediaSource);
    if (!cell) return kOutOfMemory_;
    if (const u32 hr = obj->init_sequencer(m, cell); failed(hr)) {
        (void)rt.table.release(m, cell);
        return hr;
    }
    // The out parameter is an IMFSequencerSource (mfidl.h); the creation
    // reference moves to it.
    const GuestAddr seq = rt.table.cell_for(m, obj, MfIface::SequencerSource);
    if (!seq) {
        (void)rt.table.release(m, cell);
        return kOutOfMemory_;
    }
    return m.write_ptr(out, seq).is_ok() ? kOk_ : kPointer_;
}

u32 mf_create_sequencer_segment_offset(MfPlatManager& mgr, Marshaler& m, u32 id, i64 offset, GuestAddr out) {
    // Recorded "MFCreateSequencerSegmentOffset(NULL) -> 80004003",
    // "(id2, 0.5 s) -> 00000000 VT_UNKNOWN", "segment offset object QI
    // IMFAttributes: no". The id is not checked here (the segment may be
    // appended later; Start checks it).
    if (out == 0) return kPointer_;
    MfRuntime& rt = mgr.runtime();
    const GuestAddr cell = rt.table.create(m, std::make_shared<MfSegmentOffsetObject>(id, offset), MfIface::Unknown);
    if (!cell) return kOutOfMemory_;
    Item v = item_unknown(cell);
    const u32 hr = MfAttributeStore::write_propvariant(rt, m, out, v);  // AddRefs for the PROPVARIANT
    (void)rt.release(m, cell);
    return hr;
}

}  // namespace vitreo::winapi::mf
