// SPDX-License-Identifier: LGPL-2.1-only

/// @file evr_present_engine.hpp
/// @brief The mixer-driving half of evr.dll's default presenter:
/// IMFTopologyServiceLookupClient, media type negotiation with the mixer, the
/// ProcessOutput loop into the presenter's own Direct3D 9 surfaces and the
/// end-of-stream notification. EvrPresenterObject (evr_media_sink.cpp) owns
/// one and keeps the display-control state.
///
/// Contract sources: Learn "How to Write an EVR Presenter" (Service
/// Pointers: the clock is optional, the mixer and the event sink are
/// required, InitServicePointers while the clock runs MF_E_INVALIDREQUEST;
/// Configuring the Mixer: the mixer's IMFVideoDeviceID must be
/// IID_IDirect3DDevice9 or MF_E_INVALIDREQUEST; Negotiating Formats:
/// GetOutputAvailableType until it fails, SetOutputType TEST_ONLY then
/// set; Processing Output: ProcessInputNotify without a type
/// MF_E_TRANSFORM_TYPE_NOT_SET, ProcessOutput until
/// MF_E_TRANSFORM_NEED_MORE_INPUT, MF_E_TRANSFORM_STREAM_CHANGE
/// renegotiates; End of Stream: IMediaEventSink::Notify(EC_COMPLETE, S_OK,
/// 0) once the mixer is drained); IMFTopologyServiceLookup::LookupService,
/// IMFTransform, MFT_OUTPUT_DATA_BUFFER (mftransform.h), IMediaEventSink
/// (strmif.h), IDirect3DDevice9::CreateOffscreenPlainSurface (d3d9.h slot
/// 36), IDirect3DSurface9 LockRect 13 / UnlockRect 14; and the rows of
/// mf_m6_session_probe{64,32}.expected == EVR plugins ("plugins mixer
/// set type call" / "samples call": the default presenter lists every
/// output type, then SetOutputType(RGB32) test and set; one ProcessOutput
/// S_OK then NEED_MORE_INPUT per PROCESSINPUTNOTIFY).
/// InitServicePointers after the event sink (recorded "plugins mixer
/// initialize call: GetAttributes 00000000, QI(mixer)
/// IID_IMFVideoMixerControl2 inner 00000000" before the first
/// GetOutputAvailableType): the mixer's attribute store is kept for
/// VIDEO_ZOOM_RECT (Learn: the presenter's SetVideoPosition source
/// rectangle goes to the mixer as that attribute), IMFVideoMixerControl2 is
/// asked for and released (the mixing preferences stay the mixer's own).
/// A mixer without GetAttributes is not an error: frames then come out
/// unzoomed and the presenter crops them itself.
/// Scheduling (Learn "How to Write an EVR Presenter", Presenting Samples:
/// the presenter's scheduler presents each mixed sample at its time on the
/// clock, late ones at once): while the clock runs, frames out of the
/// mixer wait in the presenter's queue (kQueueDepth deep) and are shown by
/// an IMFTimer on the clock at their time; with the queue full the mixer
/// keeps its input, so the decoder's surfaces are held only by that input
/// and the one sample the stream sink keeps (recorded == EVR stream sink
/// holders on winoracle-gpu: four ProcessOutput calls ahead at the start,
/// then one ProcessOutput per presented frame, each followed by the next
/// ProcessInput; the stream sink pool at 2 of 4 free while playing and
/// paused). Paused, the queue is held; a flush or the clock stopping drops
/// it; EC_COMPLETE waits until the queue is presented (Learn "End of
/// Stream"). Frame steps take queued frames first.
/// Choices the rows do not fix: one render surface (each frame is read out
/// of it as it comes out of the mixer); a failed
/// negotiation returns the last GetOutputAvailableType failure; while the
/// clock is not running the presenter pulls one frame (Learn's preroll)
/// and then leaves samples in the mixer until the clock starts (only then
/// does the clock's start pull: recorded "plugins mixer start call:
/// ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING)" and no
/// ProcessOutput).
///
/// Threading: one mutex for the state; guest calls are made without it.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/evr/evr_mixer_transform.hpp"

#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline evr {

class EvrPresentEngine {
public:
    struct Hooks {
        /// A picture came out of the mixer (B, G, R, X, top-down) with its
        /// sample time: show it.
        /// @p zoomed: the mixer applied the source rectangle (VIDEO_ZOOM_RECT).
        std::function<void(EvrMixPicture&& pic, i64 time, bool zoomed)> frame;
        /// The mixer's output type was set (its frame size and pixel aspect
        /// ratio) or cleared (0x0).
        std::function<void(i32 w, i32 h, u32 par_n, u32 par_d)> typed;
        /// The presentation clock is running.
        std::function<bool()> running;
        /// The clock's rate is 0 (scrubbing; IMFClockStateSink::OnClockSetRate).
        std::function<bool()> scrubbing;
        /// The mixer gave a frame (its input is free again): the stream
        /// sinks hand on a sample they kept.
        std::function<void(Marshaler&)> taken;
    };
    /// Mixed frames the presenter schedules ahead of the clock.
    static constexpr usize kQueueDepth = 4;

    EvrPresentEngine(MfPlatManager& mgr, Hooks hooks);
    EvrPresentEngine(const EvrPresentEngine&) = delete;
    EvrPresentEngine& operator=(const EvrPresentEngine&) = delete;

    /// IMFTopologyServiceLookupClient::InitServicePointers(pLookup).
    [[nodiscard]] u32 init_services(Marshaler& m, GuestAddr lookup);
    /// IMFTopologyServiceLookupClient::ReleaseServicePointers.
    void release_services(Marshaler& m);
    /// MFVP_MESSAGE_INVALIDATEMEDIATYPE.
    [[nodiscard]] u32 renegotiate(Marshaler& m);
    /// MFVP_MESSAGE_PROCESSINPUTNOTIFY.
    [[nodiscard]] u32 process_input_notify(Marshaler& m);
    /// The clock started: pulls what the mixer holds.
    void clock_started(Marshaler& m);
    /// MFVP_MESSAGE_FLUSH: the scheduled frames are dropped.
    void flush(Marshaler& m);
    /// The clock stopped: the scheduled frames are dropped, a step is
    /// cancelled (Learn "Frame Stepping").
    void clock_stopped(Marshaler& m);
    /// The object whose lifetime the clock's timer callback holds (the
    /// presenter that owns this engine).
    void set_owner(std::weak_ptr<void> owner);
    /// Frames waiting in the schedule (tests).
    [[nodiscard]] usize scheduled() const;
    /// MFVP_MESSAGE_ENDOFSTREAM.
    [[nodiscard]] u32 end_of_stream(Marshaler& m);
    /// MFVP_MESSAGE_STEP (Learn "How to Write an EVR Presenter", Frame
    /// Stepping): skip @p frames - 1 frames and present the last one, then
    /// EC_SCRUB_TIME (when scrubbing) and EC_STEP_COMPLETE. The step waits
    /// for the clock when it is not running.
    [[nodiscard]] u32 step(Marshaler& m, u32 frames);
    /// MFVP_MESSAGE_CANCELSTEP, and the clock stopping: back to normal
    /// presentation, no event.
    void cancel_step(Marshaler& m);
    [[nodiscard]] bool has_mixer() const;
    /// IMFVideoDisplayControl::SetVideoPosition's source rectangle (left,
    /// top, right, bottom): VIDEO_ZOOM_RECT on the mixer's attributes.
    void set_zoom(Marshaler& m, const float (&r)[4]);

    /// The presenter's own IDirect3DDeviceManager9 cell (created on first
    /// use, owned by the engine), 0 when out of memory.
    [[nodiscard]] GuestAddr manager_cell(Marshaler& m);
    /// Drops every guest reference (services, surfaces, device, manager).
    void release_all(Marshaler& m);

private:
    /// The clock's time by IMFClock::GetCorrelatedTime; false without one.
    [[nodiscard]] bool clock_time(Marshaler& m, i64& out);
    /// EC_PROCESSING_LATENCY to the EVR's IMediaEventSink for a frame
    /// mixed from @p t1 (T2 read now).
    void processing_latency(Marshaler& m, i64 t1);
    /// EC_SAMPLE_LATENCY: the clock's time @p now minus the frame's @p time.
    void sample_latency(Marshaler& m, i64 now, i64 time);
    /// One ProcessOutput pass (output_loop runs it, again while a nested
    /// call asked for one).
    [[nodiscard]] u32 output_pass(Marshaler& m);
    /// Presents the scheduled frames that are due; arms the timer for the
    /// next one. True when a frame left the queue.
    bool present_due(Marshaler& m);
    void arm_timer(Marshaler& m, i64 due);
    void cancel_timer(Marshaler& m);
    void on_timer(Marshaler& m, GuestAddr result);
    /// EC_COMPLETE once the end of the stream was signalled and the queue
    /// is presented.
    void check_complete(Marshaler& m);
    void drop_schedule(Marshaler& m);
    /// A pending step takes the scheduled frames first.
    void step_queued(Marshaler& m);

    struct Target {
        GuestAddr surface{0};  ///< IDirect3DSurface9, one reference
        GuestAddr sample{0};   ///< IMFSample over it, one reference
    };
    [[nodiscard]] u32 lookup(Marshaler& m, GuestAddr lk, const MfGuid& svc, const MfGuid& iid, GuestAddr& out);
    [[nodiscard]] u32 configure_mixer(Marshaler& m, GuestAddr mixer);
    void apply_zoom(Marshaler& m);
    [[nodiscard]] GuestAddr own_manager(Marshaler& m, bool& made);
    [[nodiscard]] u32 ensure_device(Marshaler& m, GuestAddr& device);
    [[nodiscard]] u32 make_target(Marshaler& m, i32 w, i32 h);
    [[nodiscard]] u32 output_loop(Marshaler& m);
    [[nodiscard]] u32 read_target(Marshaler& m, const Target& t, EvrMixPicture& pic, i64& time);
    void drop_target(Marshaler& m);

    MfPlatManager& m_mgr;
    MfRuntime& m_rt;
    Hooks m_hooks;
    mutable std::mutex m_mu;
    GuestAddr m_mixer{0}, m_event_sink{0}, m_clock{0};  ///< InitServicePointers, one reference each
    GuestAddr m_mixer_attrs{0};  ///< the mixer's GetAttributes store, one reference (0: none)
    float m_zoom[4]{0, 0, 1, 1};
    bool m_zoomed{false};   ///< VIDEO_ZOOM_RECT is set on m_mixer_attrs
    bool m_pending{false};  ///< PROCESSINPUTNOTIFY left samples in the mixer for the clock
    GuestAddr m_manager{0};                             ///< own IDirect3DDeviceManager9, one reference
    GuestAddr m_device{0};                              ///< IDirect3DDevice9, one reference
    Target m_target;
    i32 m_w{0}, m_h{0};
    bool m_typed{false};
    bool m_prerolled{false};
    /// Frame step state (Learn "Frame Stepping"): None, waiting for the clock
    /// to start, pending (frames counted as they come out of the mixer), or
    /// complete (the stepped frame is shown; frames wait in the mixer until
    /// CANCELSTEP).
    enum class Step { None, WaitingStart, Pending, Complete };
    Step m_step{Step::None};
    u32 m_steps{0};
    struct Scheduled {
        EvrMixPicture pic;
        i64 time{0};
        i64 duration{0};
        bool zoomed{false};
    };
    std::deque<Scheduled> m_queue;
    bool m_eos{false};          ///< MFVP_MESSAGE_ENDOFSTREAM, EC_COMPLETE owed
    bool m_looping{false};      ///< output_loop is running
    bool m_loop_again{false};   ///< a nested call asked for another pass
    std::weak_ptr<void> m_owner;
    GuestAddr m_timer_cb{0};    ///< host IMFAsyncCallback, one reference
    GuestAddr m_timer_key{0};   ///< IMFTimer key, one reference (0: none)
    i64 m_timer_due{0};
    bool m_timer_arming{false};
    bool m_timer_fired_early{false};
    void complete_step(Marshaler& m, i64 time);
};

}  // namespace vitreo::winapi::evr
