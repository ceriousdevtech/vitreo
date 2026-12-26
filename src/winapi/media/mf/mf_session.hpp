// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_session.hpp
/// @brief mf.dll's Media Session: IMFMediaSession with its event generator,
/// IMFGetService, IMFRateSupport and IMFRateControl (MFCreateMediaSession),
/// and the presentation engine that streams one resolved topology: sources
/// through MfReaderSource, transforms through MftDriver, sinks through
/// MfSinkDriver / MfStreamSinkDriver.
///
/// Contract sources: Learn IMFMediaSession (every method page), "Media
/// Session", "Media Session Events" and each MESession* event page,
/// MFCreateMediaSession, MF_SESSION_* attributes, IMFRateSupport /
/// IMFRateControl, "How to Determine Supported Rates", "Implementing Rate
/// Control", "Stream Sink Events", "Presentation Clock"; mfidl.h for the
/// vtables, MFSESSION_SETTOPOLOGY_FLAGS, MFSESSION_GETFULLTOPOLOGY_FLAGS,
/// MFSESSIONCAP_*, MF_TOPOSTATUS; mferror.h; and the winoracle recordings
/// mf_session_probe{64,32} (== Session grabber / controls / shutdown) and
/// mf_m6_session_probe{64,32} (== Session queue / errors / rates /
/// rate components). The rules, each citing its rows, are in
/// mf_session.cpp (state machine, topology queue, events) and
/// mf_session_engine.cpp (streaming).
///
/// Threading (Learn "Media Session"): every operation and every source / sink
/// / transform event runs as a work item on the session's one serial work
/// queue, so they complete in call order; no lock is held across a guest
/// call. Shutdown is synchronous: it waits for the work item that is running,
/// then tears everything down on the caller.
///

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_object_table.hpp"

#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mf {

class MfPresentationClockObject;
class MfSessionPresentation;
class MfStreamSinkDriver;
class MfSinkDriver;

/// One resolved presentation being streamed (mf_session_engine.cpp). All
/// methods run on the session's serial queue.
class MfSessionPresentation : public std::enable_shared_from_this<MfSessionPresentation> {
public:
    enum class Note : u32 {
        SourcesStarted,   ///< every source posted MESourceStarted / MESourceSeeked (status: the first failure)
        SourcesEnded,     ///< every source posted MEEndOfPresentation (or MEEndOfPresentationSegment)
        Ended,            ///< every stream sink returned its end-of-segment marker
        Error,            ///< a component refused one sample; the presentation goes on (status)
        Failed,           ///< a component failed while streaming; the presentation stopped streaming (status)
        FormatChanged,    ///< an output node's type changed (MESessionStreamSinkFormatChanged)
        ScrubSampleComplete,  ///< a stream sink showed its scrub frame (MEStreamSinkScrubSampleComplete)
        SinksPaused,
        SinksStopped,
        /// after SourcesEnded, every output got its end-of-segment marker
        /// (everything upstream was handed to the sinks)
        SinksAtEnd,
    };
    enum class Quality : u32 { ProcessInput, ProcessOutput, Event };
    struct Hooks {
        /// Runs @p f on the session's serial queue (never inline); @p drop
        /// instead when the queue is gone (it releases what @p f would have).
        std::function<void(Marshaler&, std::function<void(Marshaler&)>, std::function<void(Marshaler&)>)> post;
        /// A note from the engine (on the serial queue).
        std::function<void(Marshaler&, Note, u32 status, GuestAddr node)> note;
        /// IMFQualityManager notifications (on the serial queue; empty when
        /// the session has no quality manager): NotifyProcessInput /
        /// NotifyProcessOutput with the node cell and the sample, and
        /// NotifyQualityEvent with the component and the event (borrowed).
        std::function<void(Marshaler&, Quality, GuestAddr node_or_object, GuestAddr sample_or_event)> quality;
        /// A source event the session hands to the application as it is
        /// (borrowed): MENewPresentation, MESequencerSourceTopologyUpdated
        /// and a source's MEExtendedType (Learn "Sequencer Source Events";
        /// recorded "sequencer event MENewPresentation").
        std::function<void(Marshaler&, GuestAddr event)> forward;
        /// The reader another presentation of this session already drives
        /// for the source with COM identity @p identity (a sequencer source
        /// is every segment's source), or null.
        std::function<std::shared_ptr<MfReaderSource>(Marshaler&, GuestAddr identity)> shared_source;
        /// The same for a stream sink (COM identity) and a media sink (its
        /// IMFMediaSink pointer): one event subscription per sink.
        std::function<std::shared_ptr<MfStreamSinkDriver>(Marshaler&, GuestAddr identity)> shared_stream_sink;
        std::function<std::shared_ptr<MfSinkDriver>(Marshaler&, GuestAddr media_sink)> shared_media_sink;
    };

    /// Builds the engine over the full topology @p full (one reference
    /// kept): one driver per source, transform, media sink and stream sink.
    [[nodiscard]] static u32 build(MfPlatManager& mgr, Marshaler& m, GuestAddr full, Hooks hooks,
                                   std::shared_ptr<MfSessionPresentation>& out);
    MfSessionPresentation(MfPlatManager& mgr, Hooks hooks);
    ~MfSessionPresentation();

    [[nodiscard]] GuestAddr topology() const { return m_full; }
    /// SetPresentationClock on every media sink (0 removes it).
    void set_clock(Marshaler& m, GuestAddr clock);
    /// The first media sink, in topology order, that exposes
    /// IMFPresentationTimeSource (one reference), or 0.
    [[nodiscard]] GuestAddr sink_time_source(Marshaler& m);
    /// IMFMediaSource::Start on every source at @p position (VT_EMPTY: the
    /// current position); Note::SourcesStarted follows.
    [[nodiscard]] u32 start(Marshaler& m, const MfAttributeStore::Item& position);
    /// IMFMediaSinkPreroll::NotifyPreroll(@p start) on every media sink with
    /// MEDIASINK_CAN_PREROLL (unless an output node of it has
    /// MF_TOPONODE_DISABLE_PREROLL), then @p done once each of their stream
    /// sinks posted MEStreamSinkPrerolled or reached its end (at once when
    /// none prerolls). A stop or release drops @p done.
    void preroll(Marshaler& m, i64 start, std::function<void(Marshaler&)> done);
    [[nodiscard]] u32 pause(Marshaler& m);
    [[nodiscard]] u32 stop(Marshaler& m);
    /// Start in the time format @p format (MF_TIME_FORMAT_SEGMENT_OFFSET) with
    /// @p position as given; the sinks' samples before @p trim_at are cut.
    [[nodiscard]] u32 start_format(Marshaler& m, const MfGuid& format, const MfAttributeStore::Item& position,
                                   i64 trim_at);
    /// Points every source's and stream sink's events at this presentation
    /// (the one becoming current takes over the drivers it shares with the
    /// one before it).
    void connect_sources(Marshaler& m);
    [[nodiscard]] std::shared_ptr<MfStreamSinkDriver> stream_sink_for(GuestAddr identity) const;
    [[nodiscard]] std::shared_ptr<MfSinkDriver> media_sink_for(GuestAddr media_sink) const;
    [[nodiscard]] bool shares_sink_with(const MfSessionPresentation& other) const;
    /// Moves @p other's unanswered sink requests on the stream sinks both
    /// play to this presentation.
    void take_demand_from(MfSessionPresentation& other);
    /// The reader of the source with COM identity @p identity, or null.
    [[nodiscard]] std::shared_ptr<MfReaderSource> reader_for(Marshaler& m, GuestAddr identity);
    /// Whether this presentation plays a source of @p other (the time line
    /// continues without a clock restart: the sequencer's next segment).
    [[nodiscard]] bool shares_source_with(const MfSessionPresentation& other) const;
    /// The sources ended with MEEndOfPresentationSegment (another segment follows).
    /// The presentation's source objects (no reference).
    [[nodiscard]] std::vector<GuestAddr> source_cells() const;
    [[nodiscard]] bool ended_by_segment() const;
    /// A source is a sequencer (answers IMFMediaSourcePresentationProvider).
    [[nodiscard]] bool sequenced() const { return m_sequenced; }
    /// IMFRateControl::SetRate on every source answering it.
    [[nodiscard]] u32 set_rate(Marshaler& m, bool thin, float rate);
    /// Each transform's IMFRateSupport asked and released (what pause() and
    /// stop() do; recorded "swq session paused call: GS GetService(
    /// MF_RATE_CONTROL_SERVICE,IID_IMFRateSupport)" for a Pause refused
    /// after the end, MF_E_SESSION_PAUSEWHILESTOPPED).
    void query_transform_rate_support(Marshaler& m);
    /// Sample times handed to the sinks get + @p offset (a queued topology
    /// continues the presentation time of the one before it).
    void set_time_offset(i64 offset) { m_offset = offset; }
    [[nodiscard]] i64 time_offset() const { return m_offset; }
    /// The latest time + duration handed to a sink (offset included).
    [[nodiscard]] i64 end_time() const { return m_end_time; }
    [[nodiscard]] bool sources_ended() const;
    /// The streaming state, one line per node (test diagnostics).
    [[nodiscard]] std::string debug_state() const;
    /// E_FAIL when a stream sink refuses its upstream node's output type.
    [[nodiscard]] u32 validate_types(Marshaler& m);
    /// The intersection of every component's rate support
    /// (mf_session_rates.cpp). @p direction 0 forward, 1 reverse.
    /// The session's quality control asks each transform for
    /// IMFQualityAdvise2 / IMFQualityAdvise once the rates are known
    /// (mf_transform_protocol.hpp); Vitreo never degrades quality.
    void query_quality(Marshaler& m);
    /// @p with_sinks false: the sources and transforms only (the sinks'
    /// share of the capabilities is sink_rate_pair's).
    [[nodiscard]] u32 rate_limit(Marshaler& m, u32 direction, bool thin, bool fastest, float& out, bool with_sinks = true);
    [[nodiscard]] bool sinks_support_rates() const { return m_sinks_rate; }
    /// The session's rate-capability query on its sinks (recorded == EVR
    /// rate probe / == EVR rate phases): each sink answering IMFRateSupport
    /// is asked GetFastestRate(MFRATE_FORWARD, TRUE), then
    /// GetFastestRate(MFRATE_REVERSE, TRUE). @p forward / @p reverse: every
    /// sink answered that direction.
    void sink_rate_pair(Marshaler& m, bool& forward, bool& reverse);
    /// IMFRateSupport::IsRateSupported over the components. @p
    /// sink_nearest false: the sinks are asked with a NULL pflNearestSupportedRate
    /// (the session's SetRate; recorded "IsRateSupported(thin=0,2,NULL)"),
    /// and not at all for rate 1.
    [[nodiscard]] u32 is_rate_supported(Marshaler& m, bool thin, float rate, bool sink_nearest = true);
    /// MFMEDIASOURCE_CHARACTERISTICS OR'd over the sources.
    [[nodiscard]] u32 source_characteristics() const { return m_source_chars; }
    /// IMFTopologyNodeAttributeEditor::UpdateNodeAttributes for one node of
    /// this presentation (by TOPOID): MF_TOPONODE_MEDIASTOP on a source node
    /// takes effect for the samples still to come; other keys are accepted
    /// and change nothing the session uses. False when no node has the id.
    bool update_node_attribute(u64 node_id, const MfAttributeStore::Item& item);
    /// Whether a node of this presentation has MF_TOPONODE_WORKQUEUE_ID @p id.
    [[nodiscard]] bool names_work_queue(u32 id) const;
    /// IMFGetService::GetService over the sinks, then the sources.
    [[nodiscard]] u32 get_service(Marshaler& m, const MfGuid& svc, const MfGuid& iid, GuestAddr out);
    /// IMFMediaSink::Shutdown on the sinks this session activated.
    void shutdown_activated_sinks(Marshaler& m);
    /// IMFMediaSink::Shutdown on every media sink of the topology (Close).
    void shutdown_sinks(Marshaler& m);
    /// Drops every driver and reference (the presentation is over).
    void release(Marshaler& m);
    /// Media sinks the session made from activates (shut down at Close).
    void add_activated_sink(Marshaler& m, GuestAddr media_sink);

private:
    friend struct MfSessionEngineAccess;
    struct Impl;
    MfPlatManager& m_mgr;
    Hooks m_hooks;
    bool m_sequenced{false};
    GuestAddr m_full{0};
    std::unique_ptr<Impl> m_impl;
    i64 m_offset{0};
    i64 m_end_time{0};
    u32 m_source_chars{0};
    bool m_sinks_rate{true};
};

class MfMediaSessionObject final : public MfObject, public std::enable_shared_from_this<MfMediaSessionObject> {
public:
    static constexpr MfKind kKind = MfKind::MediaSession;
    explicit MfMediaSessionObject(MfPlatManager& mgr);
    ~MfMediaSessionObject() override;

    /// MFCreateMediaSession(pConfiguration, ppMediaSession). @p pmp_proxy:
    /// the session MFCreatePMPMediaSession gives without
    /// MFPMPSESSION_IN_PROCESS (its smaller interface list).
    [[nodiscard]] static u32 create(MfPlatManager& mgr, Marshaler& m, GuestAddr config, GuestAddr out,
                                    bool pmp_proxy = false);

    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    /// Recorded answering IMarshal ("session QI yes: ...IMarshal"), except
    /// the PMP proxy ("config pmp 0 QI no: ...IMarshal").
    [[nodiscard]] bool answers_marshal() const override { return !m_pmp_proxy; }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    // ---- host forms (tests and the vtable slots) ---------------------------
    [[nodiscard]] u32 set_topology(Marshaler& m, u32 flags, GuestAddr topology);
    [[nodiscard]] u32 clear_topologies(Marshaler& m);
    [[nodiscard]] u32 start(Marshaler& m, const MfGuid& format, const MfAttributeStore::Item& position);
    [[nodiscard]] u32 pause(Marshaler& m);
    [[nodiscard]] u32 stop(Marshaler& m);
    [[nodiscard]] u32 close(Marshaler& m);
    [[nodiscard]] u32 shutdown(Marshaler& m);
    [[nodiscard]] u32 capabilities(u32& out) const;
    /// One reference in @p out.
    [[nodiscard]] u32 full_topology(Marshaler& m, u32 flags, u64 id, GuestAddr& out);
    [[nodiscard]] u32 set_rate(Marshaler& m, bool thin, float rate);
    [[nodiscard]] u32 get_rate(bool& thin, float& rate) const;
    [[nodiscard]] u32 rate_limit(Marshaler& m, u32 direction, bool thin, bool fastest, float& out);
    [[nodiscard]] u32 is_rate_supported(Marshaler& m, bool thin, float rate, float* nearest);
    [[nodiscard]] u32 get_service(Marshaler& m, const MfGuid& svc, const MfGuid& iid, GuestAddr out);
    /// IMFTopologyNodeAttributeEditor::UpdateNodeAttributes (mf_session_services.hpp).
    [[nodiscard]] u32 update_node_attributes(Marshaler& m, u64 topo_id, u32 count, GuestAddr updates);
    /// For the work queue services: MF_E_SHUTDOWN after Shutdown, else S_OK
    /// with @p has_topology telling whether a topology is set, and
    /// @p names_queue whether one of its nodes names topology work queue @p id
    /// (MF_TOPONODE_WORKQUEUE_ID).
    [[nodiscard]] u32 topology_state(u32 id, bool& has_topology, bool& names_queue);
    [[nodiscard]] GuestAddr clock_cell() const { return m_clock_cell; }
    /// The current presentation's streaming state (test diagnostics).
    [[nodiscard]] std::string debug_state() const {
        std::lock_guard<std::recursive_mutex> exec(m_exec);
        return m_current && m_current->pres ? m_current->pres->debug_state() : "no presentation";
    }
    /// True when no operation is queued or waiting (tests).
    [[nodiscard]] bool idle() const;

private:
    enum class State : u8 { Stopped, Starting, Started, Paused, Closing, Closed, ShutDown };
    struct Entry {
        GuestAddr partial{0};   ///< the caller's topology, one reference
        u64 id{0};              ///< its TOPOID
        u32 flags{0};
        GuestAddr full{0};      ///< resolved topology, one reference (0 until resolved)
        u32 resolve_hr{0};
        bool resolved{false};
        bool clocked{false};    ///< its media sinks have the presentation clock
        bool sinks_shut{false};
        std::optional<u64> project_stop;  ///< MF_TOPOLOGY_PROJECTSTOP under MF_SESSION_GLOBAL_TIME
        std::vector<GuestAddr> activated;  ///< media sinks made from activates, one reference each
        std::shared_ptr<MfSessionPresentation> pres;
    };
    using Op = std::function<void(Marshaler&)>;

    [[nodiscard]] u32 init(Marshaler& m, GuestAddr self, GuestAddr config);
    /// The configuration attributes (== Session config).
    [[nodiscard]] u32 configure(Marshaler& m, GuestAddr config);
    /// Load through the configured topology loader (the in-box one unless
    /// MF_SESSION_TOPOLOADER named a class that could be created).
    [[nodiscard]] u32 load(Marshaler& m, GuestAddr partial, GuestAddr& full);
    /// MF_LOW_LATENCY on the full topology, its transform nodes and their MFTs.
    void apply_low_latency(Marshaler& m, GuestAddr full);
    /// The engine hooks of a presentation over @p weak_pres.
    [[nodiscard]] MfSessionPresentation::Hooks hooks(std::shared_ptr<std::weak_ptr<MfSessionPresentation>> weak_pres);
    void notify_quality(Marshaler& m, MfSessionPresentation::Quality q, GuestAddr a, GuestAddr b);
    /// Queues @p op behind the running and waiting operations.
    [[nodiscard]] u32 enqueue(Marshaler& m, Op op);
    /// Runs @p f on the serial queue now (events, continuations).
    void post(Marshaler& m, std::function<void(Marshaler&)> f, std::function<void(Marshaler&)> drop = {});
    [[nodiscard]] bool is_shut_down_locked_free() const;
    void run_next(Marshaler& m);
    void op_done(Marshaler& m);
    void event(Marshaler& m, u32 type, u32 status, const MfAttributeStore::Item& value = {},
               const std::vector<MfAttributeStore::Item>& attrs = {});
    void topology_status(Marshaler& m, const Entry& e, u32 status, u32 hr = 0);
    void update_caps(Marshaler& m);
    /// One rate-capability evaluation on the sinks (sink_rate_pair): the
    /// capabilities' RATE_FORWARD / RATE_REVERSE from it and m_base_rate_caps.
    void evaluate_sink_rates(Marshaler& m);
    [[nodiscard]] u32 compute_caps(Marshaler& m) const;

    // Topology work (mf_session.cpp).
    void op_set_topology(Marshaler& m, std::shared_ptr<Entry> e);
    /// A copy of the caller's topology with the output nodes' activates
    /// bound (one reference in @p bound; the caller's own topology for a
    /// guest one).
    [[nodiscard]] u32 bind(Marshaler& m, Entry& e, GuestAddr& bound);
    [[nodiscard]] u32 resolve(Marshaler& m, Entry& e);
    void make_current(Marshaler& m, std::shared_ptr<Entry> e, bool switched, std::optional<i64> at_output = std::nullopt);
    void op_start(Marshaler& m, MfGuid format, MfAttributeStore::Item position);
    void op_pause(Marshaler& m);
    void op_stop(Marshaler& m);
    void op_close(Marshaler& m);
    /// Close after the clock stopped: the sinks shut down, MESessionClosed.
    void close_rest(Marshaler& m);
    void op_rate(Marshaler& m, bool thin, float rate);
    void on_note(Marshaler& m, const std::weak_ptr<MfSessionPresentation>& from, MfSessionPresentation::Note note,
                 u32 status, GuestAddr node);
    [[nodiscard]] std::vector<std::shared_ptr<Entry>> presentations() const;
    /// @p e plays a sink another live or retired presentation used.
    [[nodiscard]] bool reuses_sinks(const Entry& e) const;
    /// The sequencer segment id the entry's topology plays (0: none).
    [[nodiscard]] u32 segment_of(Marshaler& m, const Entry& e) const;
    /// True when the source of @p e cancelled what this Start began (a
    /// sequencer skip or an update of the started segment).
    [[nodiscard]] bool start_cancels(const Entry& e) const;
    void advance(Marshaler& m, std::optional<i64> at_output = std::nullopt);
    void compute_rate_caps(Marshaler& m);
    void shutdown_sinks(Marshaler& m);
    void drop_entry(Marshaler& m, Entry& e, bool shutdown_sinks);
    void teardown(Marshaler& m);

    MfPlatManager& m_mgr;
    MfRuntime& m_rt;
    GuestAddr m_self{0};                         ///< primary cell, no reference
    mutable std::mutex m_mutex;
    mutable std::recursive_mutex m_exec;         ///< held while a work item runs
    std::shared_ptr<MfEventQueueObject> m_queue;
    GuestAddr m_queue_cell{0};                   ///< one reference
    u32 m_work_queue{0};
    std::shared_ptr<MfPresentationClockObject> m_clock;
    GuestAddr m_clock_cell{0};                   ///< one reference
    GuestAddr m_time_source{0};                  ///< one reference
    State m_state{State::Stopped};
    bool m_shutdown{false};
    bool m_closed{false};
    /// Sink events forwarded while a rate change is applied wait for its
    /// MESessionRateChanged (recorded == SAR session: "RateChanged 2.000",
    /// then the SAR's "MEExtendedType", "MEStreamSinkFormatInvalidated").
    std::mutex m_forward_mutex;
    bool m_defer_forward{false};
    std::vector<GuestAddr> m_deferred_forward;  ///< one reference each
    bool m_busy{false};
    std::deque<Op> m_ops;
    u32 m_pending{0};                            ///< work items posted and not yet run
    std::shared_ptr<Entry> m_current;            ///< the presentation being played
    std::shared_ptr<MfObject> m_editor, m_wq_services, m_local_mft;  ///< the session's services (created on first use)
    std::deque<std::shared_ptr<Entry>> m_queued; ///< topologies after it
    std::vector<std::shared_ptr<Entry>> m_retired; ///< ended or cleared ones (their sinks shut down at Close)
    bool m_started_once{false};                  ///< the current presentation's sources started once
    u32 m_rate_caps{0};
    u32 m_base_rate_caps{0};  ///< the sources' and transforms' share (compute_rate_caps)
    bool m_ever_started{false};
    bool m_ended{false};                         ///< the last presentation ended
    /// The current presentation failed (Note::Failed) while started: the
    /// session's Stop and Close then answer as recorded in mf_m7_probe
    /// "player grabbers ... RGB32" (see op_stop / op_close).
    bool m_failed{false};
    // Configuration (MFCreateMediaSession's attributes).
    GuestAddr m_loader{0};        ///< IMFTopoLoader from MF_SESSION_TOPOLOADER, one reference (0: in-box)
    GuestAddr m_qm{0};            ///< IMFQualityManager from MF_SESSION_QUALITY_MANAGER, one reference (0: none)
    MfGuid m_cpm_clsid{};         ///< MF_SESSION_CONTENT_PROTECTION_MANAGER (clear content never uses it)
    bool m_global_time{false};    ///< MF_SESSION_GLOBAL_TIME
    bool m_low_latency{false};    ///< MF_LOW_LATENCY
    bool m_pmp_proxy{false};
    /// A SEGMENT_OFFSET Start skipped away from this presentation's segment:
    /// the presentations after it continue from its start time, not its end
    /// (recorded "skip far skip1 ... NotifyPresentationTime start=0").
    std::shared_ptr<MfSessionPresentation> m_skipped;
    i64 m_skip_base{0};
    /// The skip's Start operation lasts until the skipped presentation and
    /// every one queued before it ended (recorded: the application's
    /// SetTopology of the target, made inside MENewPresentation, gives its
    /// MESessionTopologySet only after "MF_TOPOSTATUS_ENDED t2" of the
    /// cancelled preroll); the session then waits, started, for that
    /// topology instead of ending.
    u32 m_skip_hold{0};
    bool m_waiting_next{false};
    /// From a cancelling Start to the target's switch: a SetTopology made
    /// while a presentation still plays waits for its end (recorded
    /// "sequencer event ... MF_TOPOSTATUS_ENDED t2, MEEndOfPresentationSegment,
    /// MESessionTopologySet t1": the updated segment's topology after the
    /// cancelled preroll).
    bool m_cancel_seq{false};
    std::shared_ptr<Entry> m_deferred;
    /// The skip's offset: the target's presentation starts (and its sinks'
    /// samples are trimmed) there (recorded "skip far t3 audio grabber:
    /// samples=37 first=5000000").
    i64 m_skip_pos{0};
    std::optional<i64> m_next_start;
    bool m_time_source_set{false};  ///< the clock got its time source (first Start)
    GuestAddr m_last_full{0};     ///< the last loader output (pCurrentTopo of the next Load), one reference
    u32 m_caps{0};
    bool m_thin{false};
    float m_rate{1.0f};
    bool m_scrub_ended{false};  ///< the presentation ended at rate 0 (MEEndOfPresentation only)
    bool m_eop_forwarded{false};  ///< MEEndOfPresentation already forwarded at the sources' end
    std::function<void(Marshaler&, u32)> m_on_sources;   ///< continuation after Note::SourcesStarted
};

/// MFCreateMediaSession(IMFAttributes* pConfiguration, IMFMediaSession**).
[[nodiscard]] u32 mf_create_media_session(MfPlatManager& mgr, Marshaler& m, GuestAddr config, GuestAddr out);
/// MFCreatePMPMediaSession(DWORD dwCreationFlags, IMFAttributes*, IMFMediaSession**, IMFActivate** ppEnablerActivate).
[[nodiscard]] u32 mf_create_pmp_media_session(MfPlatManager& mgr, Marshaler& m, u32 flags, GuestAddr config,
                                              GuestAddr out, GuestAddr enabler_out);

} // namespace vitreo::winapi::mf
