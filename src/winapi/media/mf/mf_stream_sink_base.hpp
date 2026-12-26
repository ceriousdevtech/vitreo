// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_stream_sink_base.hpp
/// @brief The common half of Vitreo's stream sinks (sample grabber, SAR, EVR;
/// M6): IMFStreamSink with its event queue, the IMFMediaTypeHandler,
/// IMFClockStateSink, IMFGetService and IMFAttributes on one object, request
/// accounting, the sample / marker queue rendered at presentation time
/// through the clock's IMFTimer, flush and shutdown.
///
/// Contract sources: Learn IMFStreamSink (GetMediaSink, GetIdentifier,
/// GetMediaTypeHandler, ProcessSample, PlaceMarker, Flush),
/// IMFMediaTypeHandler, IMFClockStateSink, "Media Sinks", "Stream Sink
/// Events" (MEStreamSinkStarted / Stopped / Paused / RateChanged /
/// RequestSample / Marker), IMFTimer; mfidl.h (vtables,
/// MFSTREAMSINK_MARKER_TYPE); and the winoracle recording
/// mf_m6_session_probe{64,32}.expected, == Grabber:
///  - Start from stopped posts `depth` MEStreamSinkRequestSample then
///    MEStreamSinkStarted; Start from paused posts depth - R (R: requests
///    posted minus samples received, never below 0); Start while running
///    none; Stop sets R to 0 ("<case> requests at ..." rows).
///  - A sample received lowers R; after it renders one request is posted
///    while R < depth; a sample dropped or flushed posts none.
///  - Samples render when clock time + render lead reaches their time
///    ("future sample on time (within 10 ms): yes"), late ones at once, on
///    the sink's serial work queue (an MTA guest thread).
///  - Markers wait behind the samples queued before them and post
///    MEStreamSinkMarker S_OK whose value is the context (VT_EMPTY for
///    NULL); any marker type is accepted ("PlaceMarker(99) -> 00000000").
///  - ProcessSample(NULL) E_POINTER; without a time
///    MF_E_NO_SAMPLE_TIMESTAMP; after Shutdown every IMFStreamSink method
///    MF_E_STREAMSINK_REMOVED.
///  - The handler's current type is the caller's object (same identity).
/// Per-sink choices (Policy) cover what the recording shows to differ from
/// Learn's general text for one sink (the grabber drops samples while not
/// running, and its Flush posts no marker event, where Learn's default is
/// MEStreamSinkMarker E_ABORT).
///
/// Threading: rendering runs on one serial work queue per stream sink with no
/// lock held across a guest call (derived on_sample / on_clock calls).

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_attribute_store.hpp"

#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mf {

class MfStreamSinkBase : public MfAttributeObject, public std::enable_shared_from_this<MfStreamSinkBase> {
public:
    static constexpr MfKind kKind = MfKind::StreamSink;
    enum class ClockNote : u32 { Start = 3, Stop = 4, Pause = 5, Restart = 6, Rate = 7 };
    enum class State : u8 { Stopped, Running, Paused };
    struct Policy {
        u32 request_depth{4};                ///< recorded grabber depth
        bool abort_markers_on_flush{true};   ///< Learn PlaceMarker remarks
        bool drop_unless_running{false};     ///< the grabber's recorded rule
        bool render_inline{false};           ///< MF_SAMPLEGRABBERSINK_IGNORE_CLOCK
        i64 render_lead{0};                  ///< MF_SAMPLEGRABBERSINK_SAMPLE_TIME_OFFSET
        /// MEStreamSinkStarted / Paused at the clock transition (the SAR
        /// posts them itself: recorded "events after start: none" with no
        /// sample given).
        bool post_started_paused{true};
        /// Markers wait for a running clock (the SAR: recorded
        /// "PlaceMarker(ENDOFSEGMENT) stopped" then "events after marker: none").
        bool markers_wait_running{false};
        /// Start from stopped posts depth minus the requests still
        /// outstanding (the SAR: recorded NotifyPreroll's two requests, then
        /// "events after start: requests=0").
        bool start_keeps_credits{false};
        /// A Start while running asks again for what is not outstanding
        /// (the SAR: a seek while playing flushes the queued samples and the
        /// session's recorded == SAR session "Start(0.2 s) running" plays
        /// to the end; the grabber's recorded "Start while running" posts
        /// none).
        bool start_while_running_tops_up{false};
        /// IsMediaTypeSupported writes NULL to the closest-type out
        /// parameter (the grabber: recorded "closest NULL"; the SAR leaves it:
        /// "closest unchanged").
        bool write_closest_null{true};
        /// A stream with no current type posts no MEStreamSinkStarted and
        /// no requests at a Start, and no request after a sample (the EVR:
        /// recorded == EVR "after clock start stream events: none", "after
        /// one sample stream events: none" for an untyped stream; Pause and
        /// Stop still post theirs: "after pause stream events:
        /// MEStreamSinkPaused").
        bool untyped_silent{false};
        /// MEStreamSinkStarted before the requests (the EVR: recorded
        /// == EVR plugins "started stream events: MEStreamSinkStarted,
        /// MEStreamSinkRequestSample+").
        bool started_before_requests{false};
        /// While the clock is not running the first sample since a Stop or
        /// a flush is rendered at once and the rest wait for the clock (the
        /// EVR: Learn "How to Write an EVR Presenter", the presenter
        /// presents a sample immediately unless started and processes one
        /// frame while not started, the prerolled frame; recorded == EVR
        /// quality values decoder session "qval 1: latency value 0 | clock
        /// 0", the mixer's first output made with the clock stopped). The
        /// early render posts no request: a Start from stopped asks for the
        /// full depth anyway.
        bool render_first_while_stopped{false};
        /// Scrubbing at rate 0 (the EVR: Learn "Scrubbing", "How to Write
        /// an EVR Presenter" Frame Stepping; recorded == EVR scrub session):
        /// each Start while the clock's rate is 0 asks for one sample,
        /// renders it at once and reports it through on_scrubbed(); no
        /// further sample is asked for or rendered until the next Start.
        bool scrub_at_rate_zero{false};
    };

    MfStreamSinkBase(MfPlatManager& mgr, u32 id, Policy policy);
    ~MfStreamSinkBase() override;

    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfAttributeObject::is_kind(k); }
    /// IMFStreamSink, IMFMediaEventGenerator, IMFMediaTypeHandler,
    /// IMFClockStateSink, IMFGetService, IMFAttributes (recorded "grabber
    /// stream sink QI yes").
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    /// Makes the event queue and the render queue; @p owner is the media
    /// sink's IMFMediaSink cell (no reference: the owner calls shutdown()
    /// before it goes). @p current: the handler's current type (AddRef'd
    /// here), 0 for none; @p types: the listed types (AddRef'd here).
    [[nodiscard]] u32 init(Marshaler& m, GuestAddr owner, GuestAddr current, std::vector<GuestAddr> types);

    // ---- host API (the vtable slots and MfStreamSinkDriver's fast path) -----
    [[nodiscard]] u32 id() const { return m_id; }
    [[nodiscard]] u32 is_type_supported(Marshaler& m, GuestAddr type, GuestAddr closest_out);
    [[nodiscard]] u32 type_count(u32& n) const;
    /// One reference in @p out.
    [[nodiscard]] u32 type_at(Marshaler& m, u32 i, GuestAddr& out);
    [[nodiscard]] u32 set_type(Marshaler& m, GuestAddr type);
    /// One reference in @p out.
    [[nodiscard]] u32 current_type(Marshaler& m, GuestAddr& out);
    [[nodiscard]] u32 major_type(Marshaler& m, MfGuid& out);
    /// ProcessSample (the vtable slot and MfStreamSinkDriver's fast path
    /// alike; a sink kind may hand samples elsewhere).
    [[nodiscard]] virtual u32 process_sample(Marshaler& m, GuestAddr sample);
    [[nodiscard]] u32 place_marker(Marshaler& m, u32 kind, const MfAttributeStore::Item& value,
                                   const MfAttributeStore::Item& context);
    /// IMFStreamSink::Flush (the vtable slot and the fast path alike).
    [[nodiscard]] virtual u32 flush(Marshaler& m);
    [[nodiscard]] virtual u32 get_service(Marshaler& m, const MfGuid& svc, const MfGuid& iid, GuestAddr out);
    [[nodiscard]] MfEventQueueObject* events() const { return m_queue.get(); }
    [[nodiscard]] bool is_shut_down() const;
    [[nodiscard]] State state() const;

    /// The clock the owner was given (IMFPresentationClock, AddRef'd here;
    /// 0 drops it). Rendering reads its time and sets its timers.
    void set_clock(Marshaler& m, GuestAddr clock);
    /// A frame step sent to the renderer's own presenter (the EVR's default
    /// presenter on its own feed: MFVP_MESSAGE_STEP, Learn "How to Write an
    /// EVR Presenter", Frame Stepping; recorded == EVRF frame step). Only
    /// while the clock runs (paused / stopped: ignored, a later Start plays
    /// on): the next @p frames - 1 samples are dropped and the last one is
    /// shown at once; at rate 0 it is reported as the scrub frame
    /// (on_scrubbed), at any other rate every later sample and marker is
    /// held (recorded "running step after step frame: same", no
    /// MESessionEnded within 15 s) until the clock stops or the sink is
    /// flushed.
    void frame_step(Marshaler& m, u32 frames);
    /// MFVP_MESSAGE_CANCELSTEP on the own feed: a step still owed is
    /// dropped; a hold after a completed step stays (recorded "running step
    /// CANCELSTEP frame: same").
    void cancel_frame_step();
    /// A clock state change (from the owner's IMFClockStateSink or this
    /// object's own): on_clock(), then the recorded events and requests.
    void clock_event(Marshaler& m, ClockNote note, i64 system, i64 offset, float rate);
    /// Drops every queued item, the clock and the types, shuts the event
    /// queue down (waiters released); calls after it are
    /// MF_E_STREAMSINK_REMOVED.
    void shutdown(Marshaler& m);
    /// True when no render work is queued or running (tests).
    [[nodiscard]] bool idle() const;

protected:
    /// Renders @p sample (borrowed for the call), on the render queue or,
    /// with render_inline, on the ProcessSample caller's thread.
    virtual void on_sample(Marshaler& m, GuestAddr sample, i64 time) = 0;
    /// A clock state change, before the events are posted.
    virtual void on_clock(Marshaler& m, ClockNote note, i64 system, i64 offset, float rate) {
        (void)m; (void)note; (void)system; (void)offset; (void)rate;
    }
    /// A marker of @p kind (MFSTREAMSINK_MARKER_TYPE) reached the head of
    /// the queue, before its MEStreamSinkMarker is posted.
    virtual void on_marker(Marshaler& m, u32 kind) { (void)m; (void)kind; }
    /// The scrub frame (scrub_at_rate_zero) at presentation time @p time
    /// was rendered: the sink posts MEStreamSinkScrubSampleComplete.
    virtual void on_scrubbed(Marshaler& m, i64 time) { (void)m; (void)time; }
    /// scrub_at_rate_zero applies now (default: always); false while the
    /// frames go to a renderer that steps them itself. Called without the
    /// sink's lock.
    [[nodiscard]] virtual bool scrubs_itself() const { return true; }
    /// The handler's IsMediaTypeSupported rule (default: some listed type's
    /// items are all in @p type, or, with nothing listed, the type init()
    /// was given: recorded "partial IsMediaTypeSupported(NV12 176x144) ->
    /// c00d36b4" after the current type itself became NV12).
    [[nodiscard]] virtual u32 supports(Marshaler& m, GuestAddr type);
    /// The SetCurrentMediaType rule (default: supports()).
    [[nodiscard]] virtual u32 accepts_current(Marshaler& m, GuestAddr type) { return supports(m, type); }
    /// Posts up to @p n MEStreamSinkRequestSample while fewer than the
    /// policy depth are outstanding; returns how many were posted.
    u32 post_requests(Marshaler& m, u32 n);
    void post(Marshaler& m, u32 type, u32 status, const MfAttributeStore::Item& value = {});
    /// An event with an extended type (MEExtendedType).
    void post_ext(Marshaler& m, u32 type, const MfGuid& ext, u32 status, const MfAttributeStore::Item& value);
    /// ProcessSample handed straight to @p deliver (the EVR with a hosted
    /// presenter gives samples to its mixer at once): the NULL / shut-down /
    /// sample-time checks of process_sample, one request spent, and after a
    /// sample @p deliver took, one request posted again. Returns @p deliver's
    /// answer. A marker placed after such samples is reached when the
    /// running clock passes the newest one's end (recorded == EVR end
    /// timing: MESessionEnded with the clock past the last sample's start,
    /// within one timer tick of its end; never while paused).
    /// @p deliver may answer kDeliverKept (S_FALSE): the renderer keeps the
    /// sample until its mixer accepts it; no request is posted then (the
    /// renderer posts one with post_requests once it is handed on), and
    /// ProcessSample answers S_OK.
    [[nodiscard]] u32 deliver_now(Marshaler& m, GuestAddr sample, const std::function<u32(i64 time)>& deliver);
    static constexpr u32 kDeliverKept = 1;
    /// The requests kept outstanding (default: the policy's depth). Called
    /// with the sink's lock held: an override must not take a lock that is
    /// held while calling into the sink.
    [[nodiscard]] virtual u32 request_depth() const { return m_policy.request_depth; }
    /// The clock's presentation time (IMFPresentationClock::GetTime);
    /// false without a clock or when it fails.
    [[nodiscard]] bool clock_time(Marshaler& m, i64& out);
    /// The clock's rate (IMFRateControl::GetRate); false without a clock.
    [[nodiscard]] bool clock_rate(Marshaler& m, float& out);
    MfPlatManager& m_mgr;
    Policy m_policy;

private:
    struct Entry {
        bool marker{false};
        u32 kind{0};                    ///< marker type
        GuestAddr sample{0};            ///< one reference
        i64 time{0};
        MfAttributeStore::Item context; ///< marker context (VT_UNKNOWN AddRef'd)
    };
    [[nodiscard]] u64 call_stream(u32 slot, Marshaler& m);
    [[nodiscard]] u64 call_handler(u32 slot, Marshaler& m);
    [[nodiscard]] u64 call_clock_sink(u32 slot, Marshaler& m);
    void schedule_pump(Marshaler& m);
    void pump(Marshaler& m);
    void render(Marshaler& m, GuestAddr sample, i64 time);
    void request_after_render(Marshaler& m);
    void arm_timer(Marshaler& m, i64 due);
    void cancel_timer(Marshaler& m);
    /// Releases the queued items (under no lock).
    void drop_entries(Marshaler& m, std::deque<Entry> entries, bool abort_markers);

    const u32 m_id;
    mutable std::mutex m_mutex;
    State m_state{State::Stopped};
    bool m_shutdown{false};
    GuestAddr m_owner{0};
    std::shared_ptr<MfEventQueueObject> m_queue;
    GuestAddr m_queue_cell{0};      ///< one reference
    u32 m_work_queue{0};
    GuestAddr m_current{0};         ///< one reference
    GuestAddr m_template{0};        ///< init()'s type, one reference
    std::vector<GuestAddr> m_types; ///< one reference each
    GuestAddr m_clock{0};           ///< one reference
    i64 m_credits{0};               ///< R: requests posted minus samples received
    std::deque<Entry> m_entries;
    bool m_pump_queued{false};
    bool m_rendering{false};
    bool m_first_rendered{false};   ///< a sample rendered since the last Stop / flush (render_first_while_stopped)
    float m_rate{1.0f};             ///< the clock's rate (OnClockSetRate)
    bool m_scrub_owed{false};       ///< scrub_at_rate_zero: a Start's frame is still to render
    bool m_shown_unreported{false}; ///< a frame shown since the last Start / flush with the clock not running at rate 0 yet
    i64 m_shown_time{0};            ///< its presentation time
    u32 m_step_left{0};             ///< frame_step: samples still to step (the last one is shown)
    bool m_step_hold{false};        ///< frame_step completed at a rate other than 0: everything is held
    GuestAddr m_timer_key{0};       ///< IMFTimer key (one reference), 0 when none
    bool m_timer_arming{false};     ///< a SetTimer call is in flight
    bool m_timer_fired_early{false};///< its timer fired before SetTimer returned
    GuestAddr m_timer_cb{0};        ///< host IMFAsyncCallback (one reference)
    /// deliver_now: the newest handed-on sample's start and end (start +
    /// duration); a marker behind it waits for the clock to pass it.
    bool m_handed{false};
    i64 m_handed_start{0};
    i64 m_handed_end{0};
};

} // namespace vitreo::winapi::mf
