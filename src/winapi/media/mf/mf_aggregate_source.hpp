// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_aggregate_source.hpp
/// @brief mf.dll's aggregate media source and sequencer source: one object,
/// as in Windows (the recorded aggregate answers IMFSequencerSource and is
/// segment 1 of itself). MFCreateAggregateSource makes it over a collection
/// of media sources; MFCreateSequencerSource makes it empty, and
/// AppendTopology adds segments. Members (the native sources) may be any mix
/// of Vitreo and guest-implemented sources, driven through their vtables.
///
/// Contract sources: Learn MFCreateAggregateSource (E_INVALIDARG for an
/// empty collection), MFCreateSequencerSource, IMFSequencerSource (each
/// method), IMFMediaSourceTopologyProvider, IMFMediaSourcePresentationProvider,
/// MFCreateSequencerSegmentOffset, "Using the Sequencer Source", "Sequencer
/// Source Events", MESequencerSourceTopologyUpdated, IMFMediaSource /
/// IMFMediaSourceEx / IMFMediaStream, "Writing a Custom Media Source" (event
/// order), "Media Source Events", IMFRateSupport / IMFRateControl ("Rate
/// Control"); everything Learn leaves open from
/// tests/oracle_data/mf_m6_session_probe{64,32}.expected "== Session
/// aggregate source", "== Session sequencer", "== Session sequencer without
/// update", "== Session sequencer arguments", "== Session aggregate as
/// sequencer" (each rule in the .cpp cites its rows):
///  - creation: NULL collection faults, NULL out / empty E_INVALIDARG, a
///    non-source E_NOINTERFACE, a member another aggregate subscribed to
///    (even a released one) MF_E_MULTIPLE_SUBSCRIBERS: the source holds
///    each member's event subscription with one callback, so the same
///    source twice is accepted (MF_S_MULTIPLE_BEGIN).
///  - members: one per native source (COM identity) over every segment;
///    their streams are numbered 2, 3, ... in member order (a member's own
///    descriptor order); each source stream descriptor is a new object (the
///    member's attributes copied) whose media type handler IS the member's.
///  - segments: ids 1, 2, ... in append order (the aggregate is segment 1,
///    its topology one source / output node pair per selected stream); each
///    has a presentation descriptor over its members' streams (MF_PD_DURATION
///    the longest member's) carrying a per-instance context attribute (an
///    IUnknown under a GUID of this source) that GetPresentationContext and
///    GetMediaSourceTopology read (MF_E_ATTRIBUTENOTFOUND for any other
///    descriptor); the source topology is a copy of the application's (same
///    TOPOID) whose source nodes name this source, its descriptors and
///    MF_TOPONODE_MEDIASTART 0, output nodes MF_TOPONODE_STREAMID 0;
///    AppendTopology stamps MF_TOPONODE_SEQUENCE_ELEMENTID on the
///    application's source nodes.
///  - events: Start(VT_I8) is MESourceSeeked / MEStreamSeeked even from
///    stopped, Start(VT_EMPTY) MESourceStarted (VT_EMPTY); the first
///    successful start adds MESourceCharacteristicsChanged; a member's
///    failed start is MESourceStarted(status) with no stream events;
///    MESourceRateChanged (VT_EMPTY) once every member changed rate, and
///    GetRate follows that event. A segment's start first posts
///    MENewPresentation for the next segment (once per activation), then
///    for each updated segment MENewPresentation and
///    MESequencerSourceTopologyUpdated (VT_UI4 id); a segment's end is
///    MEEndOfPresentationSegment when another segment follows, else
///    MEEndOfPresentation when it is the last one appended with
///    SequencerTopologyFlags_Last (otherwise the end waits for the next
///    AppendTopology). DeleteTopology of the playing segment posts
///    MEExtendedType {26bfb9e6-...} (VT_EMPTY), ends its streams and the
///    segment.
///
/// A SEGMENT_OFFSET Start into another segment (Learn "Skipping to a
/// Segment"), and a Start with an UpdateTopology of the started segment
/// pending, cancel what the session started and every presentation
/// announced before: those start and end at once with nothing played, and
/// the target plays (from the offset) as recorded in == Session sequencer
/// skip / == Session sequencer. An application-implemented IMFTopology is
/// refused E_NOINTERFACE as recorded.
///
/// IMarshal: the free-threaded marshaler aggregated through the table
/// (MfMarshalHooks), as Windows answers it on both.
///
/// Threading: member events arrive on work queue threads; one recursive
/// mutex orders every state change together with the events it posts. No
/// lock is held across a member call made from a guest call (Start, Stop,
/// Pause, SetRate, Shutdown, RequestSample).
///

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_object_table.hpp"

#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mf {

class MfAggregateStreamObject;

/// An aggregate stream descriptor: its own id and attributes, the member
/// stream descriptor's media type handler (recorded "direct aggregate
/// handler vs member handler: same").
class MfAggregateStreamDescriptorObject final : public MfAttributeObject {
public:
    static constexpr MfKind kKind = MfKind::AggregateStreamDescriptor;
    /// Takes one reference on @p handler.
    MfAggregateStreamDescriptorObject(MfRuntime& rt, u32 id, GuestAddr handler)
        : MfAttributeObject(rt), m_id(id), m_handler(handler) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfAttributeObject::is_kind(k); }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;
    [[nodiscard]] u32 id() const { return m_id; }

protected:
    [[nodiscard]] MfIface attribute_cell() const override { return MfIface::StreamDescriptor; }

private:
    u32 m_id;
    GuestAddr m_handler;
};

class MfAggregateSourceObject final : public MfObject, public std::enable_shared_from_this<MfAggregateSourceObject> {
public:
    static constexpr MfKind kKind = MfKind::AggregateSource;
    /// @p sequencer: made by MFCreateSequencerSource (no IMFMediaSourceEx:
    /// recorded "sequencer QI no: IMFMediaSourceEx").
    MfAggregateSourceObject(MfPlatManager& mgr, bool sequencer);
    ~MfAggregateSourceObject() override;

    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    /// Recorded answering IMarshal: the free-threaded marshaler (MfMarshalHooks).
    [[nodiscard]] bool answers_marshal() const override { return true; }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    /// MFCreateAggregateSource's work after the argument checks: @p sources
    /// are IMFMediaSource pointers (one reference each, taken over).
    [[nodiscard]] u32 init(Marshaler& m, std::vector<GuestAddr> sources, GuestAddr self_cell);
    /// MFCreateSequencerSource's work: no members, no segments.
    [[nodiscard]] u32 init_sequencer(Marshaler& m, GuestAddr self_cell);

    // ---- the source's streams call back here
    [[nodiscard]] u32 stream_request(Marshaler& m, usize index, GuestAddr token);
    [[nodiscard]] GuestAddr self_cell() const { return m_self; }
    [[nodiscard]] bool is_shutdown() const;
    /// The last Start played nothing of the segment it started: a skip, or
    /// an UpdateTopology of that segment pending at the Start (the
    /// presentation the session started ends at once). Reading clears it.
    [[nodiscard]] bool take_start_cancelled();

private:
    enum class OpKind : u8 { Start, Stop, Pause, Rate };
    struct Op {
        OpKind kind{OpKind::Start};
        std::set<usize> waiting;  ///< members whose completion is due
        u32 status{0};            ///< the first member failure
        bool seek{false};         ///< Start with a VT_I8 position
        MfAttributeStore::Item position;
        bool thin{false};
        float rate{1.0f};
        /// MENewStream / MEUpdatedStream of the members (source stream
        /// index, member stream with one reference).
        std::vector<std::pair<usize, GuestAddr>> announce;
        /// The segment whose MENewPresentation follows this Start's
        /// MESourceStarted / MESourceSeeked.
        std::optional<u32> present_after;
        /// Events this operation raises after its own completion events (a
        /// cancelled start's stream starts and ends and its segment end), so
        /// they keep their place behind any operation still pending.
        struct After {
            std::optional<usize> stream;  ///< that stream's queue; the source's without
            u32 type{0};
            MfAttributeStore::Item value;
        };
        std::vector<After> after;
    };
    struct Member {
        GuestAddr source{0};  ///< IMFMediaSource, one reference
        GuestAddr identity{0};  ///< its IUnknown (no reference)
        GuestAddr pd{0};      ///< its presentation descriptor, one reference
        bool ended{false};
    };
    struct Stream {
        u32 id{0};
        usize member{0};
        u32 member_sd_id{0};
        u32 member_index{0};  ///< index in the member's presentation descriptor
        bool member_selected{false};  ///< selected in the member's own descriptor
        GuestAddr sd{0};  ///< the source stream descriptor, one reference
        std::shared_ptr<MfAggregateStreamObject> obj;
        GuestAddr cell{0};             ///< the source stream, the source's reference
        bool announced{false};         ///< MENewStream posted
        bool cut{false};               ///< the segment was ended: member stream events are dropped
        GuestAddr member_stream{0};    ///< one reference
        GuestAddr stream_callback{0};  ///< one reference
    };
    struct Held {
        usize stream{0};
        GuestAddr event{0};  ///< one reference
    };
    struct Segment {
        u32 id{0};
        u32 flags{0};
        GuestAddr topology{0};  ///< the application's (or the aggregate's own), one reference
        GuestAddr copy{0};      ///< the source topology, one reference
        GuestAddr pd{0};        ///< the segment's presentation descriptor, one reference
        std::vector<usize> members;
        bool deleted{false};  ///< DeleteTopology of the active segment (removed once it is left)
        bool updated{false};  ///< UpdateTopology: re-presented at the next start
        /// A SEGMENT_OFFSET Start skipped to this segment while another was
        /// active: its next Start begins at this offset (the session starts
        /// the switched-to presentation at 0).
        std::optional<i64> skip_offset;
    };

    [[nodiscard]] u64 call_source(u32 slot, Marshaler& m);
    [[nodiscard]] u64 call_service(Marshaler& m);
    [[nodiscard]] u64 call_rate_support(u32 slot, Marshaler& m);
    [[nodiscard]] u64 call_rate_control(u32 slot, Marshaler& m);
    [[nodiscard]] u64 call_sequencer(u32 slot, Marshaler& m);
    [[nodiscard]] u64 call_topology_provider(Marshaler& m);
    [[nodiscard]] u64 call_presentation_provider(Marshaler& m);

    [[nodiscard]] u32 characteristics(Marshaler& m, u32& out);
    [[nodiscard]] u32 create_presentation_descriptor(Marshaler& m, GuestAddr& out);
    [[nodiscard]] u32 start(Marshaler& m, GuestAddr pd, GuestAddr time_format, GuestAddr position);
    /// Stop (slot 10) / Pause (11) on every active member.
    [[nodiscard]] u32 stop_or_pause(Marshaler& m, OpKind kind);
    [[nodiscard]] u32 set_rate(Marshaler& m, bool thin, float rate);
    [[nodiscard]] u32 shutdown(Marshaler& m);
    [[nodiscard]] u32 rate_bound(Marshaler& m, u32 slot, u32 direction, bool thin, float& out);
    [[nodiscard]] u32 is_rate_supported(Marshaler& m, bool thin, float rate, float& nearest);
    /// Runs @p op's member calls (outside the lock); the op's completion
    /// follows from the members' events.
    [[nodiscard]] u32 run_op(Marshaler& m, std::shared_ptr<Op> op, u32 slot, const std::vector<u64>& rest);

    // ---- sequencer
    [[nodiscard]] u32 append_topology(Marshaler& m, GuestAddr topology, u32 flags, GuestAddr out_id);
    [[nodiscard]] u32 delete_topology(Marshaler& m, u32 id);
    [[nodiscard]] u32 update_topology(Marshaler& m, u32 id, GuestAddr topology);
    /// The segment index of @p pd's context (lock held): MF_E_ATTRIBUTENOTFOUND
    /// without one of this source, E_INVALIDARG for NULL, @p canceled when
    /// the segment is gone.
    [[nodiscard]] u32 segment_of(Marshaler& m, GuestAddr pd, i32& index, u32& id);
    /// The member of @p source (COM identity), added when new (lock held).
    [[nodiscard]] u32 member_of(Marshaler& m, GuestAddr source, usize& out);
    /// Fills @p seg's members, presentation descriptor and source topology
    /// from @p topology (a Vitreo IMFTopology; lock held).
    [[nodiscard]] u32 build_segment(Marshaler& m, Segment& seg, GuestAddr topology);
    /// The aggregate's own topology: a source / output node pair per
    /// selected member stream (recorded "aggregate context topology").
    [[nodiscard]] u32 aggregate_topology(Marshaler& m, GuestAddr& out);
    [[nodiscard]] u32 make_segment_pd(Marshaler& m, Segment& seg, const std::set<std::pair<usize, u32>>* used);
    [[nodiscard]] u32 make_copy(Marshaler& m, Segment& seg);
    void drop_segment(Marshaler& m, Segment& seg);
    [[nodiscard]] i32 next_segment(i32 after) const;
    [[nodiscard]] std::vector<usize> active_members() const;
    /// The sources of every listed segment's members, one reference each (lock held).
    [[nodiscard]] std::vector<GuestAddr> live_sources(Marshaler& m);
    /// MENewPresentation for segment @p index (a copy of its descriptor).
    void present(Marshaler& m, usize index);
    /// The active segment ended (every member's MEEndOfPresentation, or cut).
    void segment_end(Marshaler& m);
    /// Ends the playing segment now: MEEndOfStream on its streams, its
    /// members stopped, then segment_end (lock held on entry, released for
    /// the member calls).
    void cut_active(Marshaler& m, std::unique_lock<std::recursive_mutex>& lock);
    /// Learn "Using the Sequencer Source", Skipping to a Segment: a
    /// SEGMENT_OFFSET Start into segment @p target while another one is
    /// active (lock held on entry, released on return).
    [[nodiscard]] u32 skip_to(Marshaler& m, std::unique_lock<std::recursive_mutex>& lock, i32 target, i64 offset);
    /// A Start that plays nothing: the source's start events for streams
    /// @p streams, then their MEEndOfStream and MEEndOfPresentationSegment
    /// (a skipped segment, a cancelled preroll). Lock held.
    void start_empty(Marshaler& m, const std::vector<usize>& streams, const MfAttributeStore::Item& position, bool seek);
    /// The aggregate stream indices @p pd selects (lock held).
    [[nodiscard]] std::vector<usize> pd_stream_indices(Marshaler& m, GuestAddr pd);
    void leave_active(Marshaler& m);

    /// BeginGetEvent on member @p i's source with the source's callback.
    [[nodiscard]] u32 arm_member(Marshaler& m, usize i);
    void on_member_event(Marshaler& m, GuestAddr result);
    [[nodiscard]] u32 arm_stream(Marshaler& m, usize s);
    void on_stream_event(Marshaler& m, usize s, GuestAddr generator, GuestAddr result);
    /// A member finished its part of the first pending op of @p kind.
    void member_done(Marshaler& m, usize member, OpKind kind, u32 status);
    /// Completes every finished op at the front (lock held).
    void complete_ops(Marshaler& m);
    /// The aggregate's event queue (null after the final release), kept
    /// alive by the caller across a delivery.
    [[nodiscard]] std::shared_ptr<MfEventQueueObject> events_ref() const {
        std::lock_guard<std::mutex> lock(m_queue_mu);
        return m_queue;
    }
    void post(Marshaler& m, const std::shared_ptr<MfEventQueueObject>& q, u32 type, u32 status, const MfAttributeStore::Item& value,
              const MfGuid& ext = MfGuid{});
    /// Stream event @p ev (borrowed) for source stream @p s: re-queued as
    /// is, or as @p as_type with its value and attributes when that differs.
    void forward_stream_event(Marshaler& m, usize s, GuestAddr ev, u32 as_type);
    [[nodiscard]] std::shared_ptr<MfAggregateStreamObject> ensure_stream(Marshaler& m, usize s);
    void drop_held(Marshaler& m);

    MfPlatManager& m_mgr;
    MfRuntime& m_rt;
    const bool m_sequencer;
    mutable std::recursive_mutex m_mu;
    GuestAddr m_self{0};  ///< the primary cell (no reference)
    bool m_shutdown{false};
    bool m_started_once{false};
    std::shared_ptr<MfEventQueueObject> m_queue;  ///< guarded by m_queue_mu
    mutable std::mutex m_queue_mu;
    GuestAddr m_queue_cell{0};
    GuestAddr m_callback{0};  ///< one callback for every member's source events
    GuestAddr m_source_attrs{0};
    MfGuid m_context_key{};   ///< the per-instance context attribute key
    std::vector<Member> m_members;
    std::vector<Stream> m_streams;
    std::vector<Segment> m_segments;
    i32 m_active{-1};          ///< index into m_segments
    u32 m_next_id{1};
    bool m_playing{false};     ///< the active segment was started and has not ended or stopped
    bool m_next_presented{false};  ///< MENewPresentation for the active segment's successor went out
    bool m_end_pending{false};     ///< the active segment ended with no successor and no Last flag
    std::deque<std::shared_ptr<Op>> m_ops;
    std::vector<GuestAddr> m_foreign;  ///< refused application topologies, held until Shutdown (recorded)
    /// Segment ids MENewPresentation announced and not started yet (one
    /// entry per announcement); a skip moves them to m_cancelled.
    std::vector<u32> m_presented;
    std::vector<u32> m_cancelled;
    bool m_start_cancelled{false};
    std::vector<Held> m_held;  ///< stream events while a Start / Stop / Pause is pending
    bool m_seek_now{false};    ///< the last completed Start had a position
    bool m_thin{false};
    float m_rate{1.0f};
};

/// The context object a segment's presentation descriptor carries (IUnknown
/// only): its source and segment id.
class MfSequencerContextObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::SequencerContext;
    MfSequencerContextObject(const MfAggregateSourceObject* owner, u32 id) : m_owner(owner), m_id(id) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid&) const override { return std::nullopt; }
    [[nodiscard]] u64 call(MfIface, u32, Marshaler&) override { return 0x80004001u; }
    [[nodiscard]] const MfAggregateSourceObject* owner() const { return m_owner; }
    [[nodiscard]] u32 id() const { return m_id; }

private:
    const MfAggregateSourceObject* m_owner;  ///< identity only, never dereferenced
    u32 m_id;
};

/// MFCreateSequencerSegmentOffset's object (IUnknown only: recorded
/// "segment offset object QI IMFAttributes: no").
class MfSegmentOffsetObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::SegmentOffset;
    MfSegmentOffsetObject(u32 id, i64 offset) : m_id(id), m_offset(offset) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid&) const override { return std::nullopt; }
    [[nodiscard]] u64 call(MfIface, u32, Marshaler&) override { return 0x80004001u; }
    [[nodiscard]] u32 id() const { return m_id; }
    [[nodiscard]] i64 offset() const { return m_offset; }

private:
    u32 m_id;
    i64 m_offset;
};

/// One aggregate stream: the member stream under the aggregate's stream
/// descriptor and source.
class MfAggregateStreamObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::AggregateStream;
    MfAggregateStreamObject(MfRuntime& rt, std::weak_ptr<MfAggregateSourceObject> owner, usize index, GuestAddr sd,
                            std::shared_ptr<MfEventQueueObject> queue, GuestAddr queue_cell, GuestAddr source_cell);
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;
    [[nodiscard]] MfEventQueueObject* events() const { return events_ref().get(); }
    /// The event queue, kept alive across a QueueEvent whose host listener
    /// may release the last reference on this stream (null after it).
    [[nodiscard]] std::shared_ptr<MfEventQueueObject> events_ref() const {
        std::lock_guard<std::mutex> lock(m_queue_mu);
        return m_queue;
    }
    /// The aggregate shut down: the queue shuts down, the source reference
    /// goes (recorded "direct stream 0 GetMediaSource after Shutdown ->
    /// c00d3e85").
    void detach(Marshaler& m);

private:
    MfRuntime& m_rt;
    std::weak_ptr<MfAggregateSourceObject> m_owner;
    usize m_index;
    GuestAddr m_sd;  ///< one reference
    std::shared_ptr<MfEventQueueObject> m_queue;  ///< guarded by m_queue_mu
    mutable std::mutex m_queue_mu;
    GuestAddr m_queue_cell;   ///< one reference
    GuestAddr m_source_cell;  ///< one reference while attached
    mutable std::mutex m_mutex;
    bool m_detached{false};
};

/// MFCreateAggregateSource(pSourceCollection, ppAggSource).
[[nodiscard]] u32 mf_create_aggregate_source(MfPlatManager& mgr, Marshaler& m, GuestAddr collection, GuestAddr out);
/// MFCreateSequencerSource(pReserved, ppSequencerSource).
[[nodiscard]] u32 mf_create_sequencer_source(MfPlatManager& mgr, Marshaler& m, GuestAddr reserved, GuestAddr out);
/// MFCreateSequencerSegmentOffset(dwId, hnsOffset, pvarSegmentOffset).
[[nodiscard]] u32 mf_create_sequencer_segment_offset(MfPlatManager& mgr, Marshaler& m, u32 id, i64 offset, GuestAddr out);

}  // namespace vitreo::winapi::mf
