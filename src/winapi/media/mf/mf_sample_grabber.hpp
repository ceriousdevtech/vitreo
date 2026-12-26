// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_sample_grabber.hpp
/// @brief mf.dll's sample grabber sink (MFCreateSampleGrabberSinkActivate):
/// the activate, the media sink (IMFMediaSink, IMFMediaEventGenerator,
/// IMFClockStateSink, IMFGetService, IMFRateSupport) and its one fixed stream
/// sink, rendering to a guest IMFSampleGrabberSinkCallback(2).
///
/// Contract sources: Learn MFCreateSampleGrabberSinkActivate,
/// IMFSampleGrabberSinkCallback / ...2, "Using the Sample Grabber Sink",
/// MF_SAMPLEGRABBERSINK_IGNORE_CLOCK, MF_SAMPLEGRABBERSINK_SAMPLE_TIME_OFFSET,
/// IMFMediaSink, IMFActivate, IMFRateSupport; mfidl.h (vtables); and the
/// winoracle recording mf_m6_session_probe{64,32}.expected sections
/// == Sink identity and == Grabber:
///  - Activate: IMFAttributes / IMFActivate, no keys of its own;
///    ActivateObject twice gives the same sink; ShutdownObject releases the
///    sink without shutting it down ("sink GetCharacteristics after activate
///    ShutdownObject -> 00000000") and later activations are MF_E_SHUTDOWN;
///    DetachObject E_NOTIMPL; NULL type / callback / out E_POINTER.
///  - Sink: FIXED_STREAMS, one stream sink (id 0); AddStreamSink /
///    RemoveStreamSink MF_E_STREAMSINKS_FIXED; GetPresentationClock unset
///    MF_E_NO_CLOCK; IMFRateSupport answers every rate (slowest 0, fastest
///    +-FLT_MAX, nearest = the rate); GetService answers only
///    MF_RATE_CONTROL_SERVICE / IMFRateSupport.
///  - SetPresentationClock: the callback's OnSetPresentationClock(clock or
///    NULL); the clock's state changes reach the callback's OnClock*.
///  - A sample renders through OnProcessSample(major, flags, time, duration,
///    contiguous bytes, size), or OnProcessSampleEx with a copy of the
///    sample's attributes when the callback answers ...Callback2; times are
///    passed unchanged; SAMPLE_TIME_OFFSET makes a sample render when clock
///    time + offset reaches it; IGNORE_CLOCK renders inside ProcessSample on
///    the caller's thread, still only while the clock runs.
///  - Shutdown: OnSetPresentationClock(NULL) when a clock is set, then
///    OnShutdown; with IGNORE_CLOCK it waits for a running callback first,
///    with the clock it does not. Afterwards MF_E_SHUTDOWN.
///

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mf/mf_stream_sink_base.hpp"

#include <condition_variable>
#include <memory>
#include <mutex>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mf {

class MfSampleGrabberSinkObject;

class MfSampleGrabberStreamSink final : public MfStreamSinkBase {
public:
    MfSampleGrabberStreamSink(MfPlatManager& mgr, Policy p, GuestAddr callback, bool v2)
        : MfStreamSinkBase(mgr, 0, p), m_callback(callback), m_v2(v2) {}
    /// Waits for an inline (IGNORE_CLOCK) callback in progress.
    void wait_inline_idle();

protected:
    void on_sample(Marshaler& m, GuestAddr sample, i64 time) override;
    void on_clock(Marshaler& m, ClockNote note, i64 system, i64 offset, float rate) override;

private:
    friend class MfSampleGrabberSinkObject;
    GuestAddr m_callback;  ///< borrowed from the media sink
    const bool m_v2;
    std::mutex m_cb_mutex;
    std::condition_variable m_cb_cv;
    u32 m_inline{0};
};

class MfSampleGrabberSinkObject final : public MfObject, public std::enable_shared_from_this<MfSampleGrabberSinkObject> {
public:
    static constexpr MfKind kKind = MfKind::SampleGrabber;
    explicit MfSampleGrabberSinkObject(MfPlatManager& mgr);
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || k == MfKind::MediaSink; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    /// Recorded answering IMarshal: the free-threaded marshaler (MfMarshalHooks).
    [[nodiscard]] bool answers_marshal() const override { return true; }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    /// Builds the stream sink for @p type and @p callback (AddRef'd here),
    /// with the activate's IGNORE_CLOCK / SAMPLE_TIME_OFFSET.
    [[nodiscard]] u32 init(Marshaler& m, GuestAddr self_cell, GuestAddr type, GuestAddr callback, bool ignore_clock,
                           i64 offset);
    [[nodiscard]] u32 shutdown(Marshaler& m);
    [[nodiscard]] u32 set_clock(Marshaler& m, GuestAddr clock);
    [[nodiscard]] bool is_shut_down() const;
    [[nodiscard]] std::shared_ptr<MfSampleGrabberStreamSink> stream() const { return m_stream; }

private:
    [[nodiscard]] u64 call_sink(u32 slot, Marshaler& m);
    [[nodiscard]] u64 call_rate(u32 slot, Marshaler& m);
    void notify_clock_set(Marshaler& m, GuestAddr clock);
    void clock_sink_add(Marshaler& m, GuestAddr clock, bool add);

    MfPlatManager& m_mgr;
    MfRuntime& m_rt;
    mutable std::mutex m_mutex;
    bool m_shutdown{false};
    GuestAddr m_self{0};              ///< the IMFMediaSink cell (no reference)
    GuestAddr m_callback{0};          ///< one reference
    std::shared_ptr<MfSampleGrabberStreamSink> m_stream;
    GuestAddr m_stream_cell{0};       ///< one reference
    std::shared_ptr<MfEventQueueObject> m_queue;
    GuestAddr m_queue_cell{0};        ///< one reference
    GuestAddr m_clock{0};             ///< one reference
    GuestAddr m_state_sink{0};        ///< this sink's IMFClockStateSink cell given to the clock (one reference)
    bool m_inline{false};
};

/// MFCreateSampleGrabberSinkActivate(IMFMediaType*, IMFSampleGrabberSinkCallback*, IMFActivate**).
[[nodiscard]] u32 mf_create_sample_grabber_sink_activate(MfPlatManager& mgr, Marshaler& m, GuestAddr type,
                                                         GuestAddr callback, GuestAddr out);

} // namespace vitreo::winapi::mf
