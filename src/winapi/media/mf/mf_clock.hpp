// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_clock.hpp
/// @brief mf.dll's presentation clock (MFCreatePresentationClock:
/// IMFPresentationClock, IMFRateControl, IMFTimer, IMFShutdown), the system
/// time source (MFCreateSystemTimeSource: IMFPresentationTimeSource,
/// IMFClockStateSink) and MFShutdownObject.
///
/// Contract sources: Learn IMFPresentationClock::*, IMFClock::*, IMFTimer::*,
/// IMFRateControl::*, IMFShutdown::*, "Presentation Clock", "Presentation
/// Time Sources", MFCreatePresentationClock, MFCreateSystemTimeSource,
/// MFShutdownObject; mfidl.h for the vtables, MFCLOCK_STATE,
/// MFCLOCK_PROPERTIES (48 bytes: u64, GUID, DWORD, u64 at 32, DWORD, DWORD)
/// and PRESENTATION_CURRENT_POSITION; and the winoracle recording
/// mf_m6_session_probe{64,32}.expected sections == Clock, == Clock timers,
/// == System time source, == Small exports:
///  - The clock's time is its time source's (GetTime / GetCorrelatedTime /
///    GetClockCharacteristics / GetProperties forwarded whatever the
///    clock's state); GetContinuityKey is 0; GetState is the clock's own.
///  - A transition calls the time source's IMFClockStateSink (QueryInterface
///    each time, synchronously, its refusal ignored), then the state sinks
///    in the order added, asynchronously, on one serial queue per clock.
///  - Start(CURRENT) from paused is OnClockRestart; any other Start is
///    OnClockStart with the offset as given (CURRENT included); Stop from
///    INVALID notifies; a repeated Stop / Pause is
///    MF_E_CLOCK_STATE_ALREADY_SET; Pause from STOPPED / INVALID is
///    MF_E_INVALIDREQUEST.
///  - AddClockStateSink tells the new sink the current state.
///  - SetRate accepts any rate without thinning (MF_E_THINNING_UNSUPPORTED).
///  - Timers are in presentation time; timers present when the clock starts
///    from STOPPED / INVALID, stops, or shuts down complete with
///    MF_E_TIMER_ORPHANED; SetTimer while STOPPED is MF_S_CLOCK_STOPPED.
///  - Shutdown sets the state to INVALID and ends the timers (SetTimer is
///    MF_E_SHUTDOWN afterwards); every other method keeps working.
///

#pragma once

#include <functional>

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_object_table.hpp"
#include "winapi/media/mfplat/mf_services.hpp"
#include "winapi/media/mfplat/mf_work_queues.hpp"

#include <atomic>
#include <memory>
#include <mutex>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mf {

/// MFCLOCK_STATE (mfidl.h).
enum class MfClockState : u32 { Invalid = 0, Running = 1, Stopped = 2, Paused = 3 };

/// MFCLOCK_PROPERTIES (mfidl.h).
struct MfClockProperties {
    u64 correlation_rate{0};
    MfGuid clock_id{};
    u32 flags{0};
    u64 frequency{0};
    u32 tolerance{0};
    u32 jitter{0};
    [[nodiscard]] bool write(Marshaler& m, GuestAddr at) const;
};

/// The system time source (MFCreateSystemTimeSource), and its underlying
/// clock when @p underlying is true (GetUnderlyingClock: IMFClock only).
class MfSystemTimeSourceObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::TimeSource;
    MfSystemTimeSourceObject(MfRuntime& rt, bool underlying) : m_rt(rt), m_underlying(underlying) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    /// Correlated time: (clock, system) in 100 ns units.
    void correlated(i64& clock, i64& system) const;
    [[nodiscard]] MfClockState state() const;

private:
    [[nodiscard]] u64 call_clock(u32 slot, Marshaler& m);
    [[nodiscard]] u32 on_state(u32 slot, Marshaler& m);
    [[nodiscard]] i64 now() const;
    [[nodiscard]] i64 time_at_locked(i64 system) const;

    MfRuntime& m_rt;
    const bool m_underlying;
    mutable std::mutex m_mutex;
    MfClockState m_state{MfClockState::Invalid};
    i64 m_offset{0};      // clock time at m_start_sys
    i64 m_start_sys{0};
    i64 m_paused{0};
    float m_rate{1.0f};
    GuestAddr m_under{0}; // underlying clock cell, one reference
};

class MfPresentationClockObject final : public MfObject, public std::enable_shared_from_this<MfPresentationClockObject> {
public:
    static constexpr MfKind kKind = MfKind::Clock;
    explicit MfPresentationClockObject(MfPlatManager& mgr);
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    /// Recorded answering IMarshal: the free-threaded marshaler (MfMarshalHooks).
    [[nodiscard]] bool answers_marshal() const override { return true; }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    // Host API for the session (the vtable methods' rules).
    [[nodiscard]] u32 host_set_time_source(Marshaler& m, GuestAddr ts);
    [[nodiscard]] u32 host_start(Marshaler& m, i64 offset);
    [[nodiscard]] u32 host_pause(Marshaler& m);
    [[nodiscard]] u32 host_stop(Marshaler& m);
    [[nodiscard]] u32 host_set_rate(Marshaler& m, bool thin, float rate);
    /// The rate IMFRateControl::GetRate reports.
    [[nodiscard]] float host_rate() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_rate;
    }
    /// GetTime; MF_E_CLOCK_NO_TIME_SOURCE without a time source.
    [[nodiscard]] u32 host_time(Marshaler& m, i64& out);
    [[nodiscard]] u32 state() const;
    [[nodiscard]] u32 host_add_sink(Marshaler& m, GuestAddr sink);
    [[nodiscard]] u32 host_remove_sink(Marshaler& m, GuestAddr sink);
    void host_shutdown(Marshaler& m);
    /// Re-evaluates the timers now (tests stepping a virtual time source).
    void host_retime(Marshaler& m);
    /// The serial queue (locked by the creator) the notifications run on.
    void adopt_queue(u32 queue) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_queue = queue;
    }
    /// True when no state-sink notification is queued or running.
    [[nodiscard]] bool host_notifications_idle() const { return m_pending.load() == 0; }
    /// Waits (bounded) until every state-sink notification queued so far
    /// has run; returns at once on a work-queue thread (the notifications'
    /// own queue may be the caller).
    void host_wait_notifications() const;
    /// Runs @p work after every state-sink notification queued so far (on
    /// the notifications' serial queue; on this thread without one).
    void host_after_notifications(Marshaler& m, std::function<void(Marshaler&)> work);

private:
    struct Timer {
        GuestAddr result{0};  // IMFAsyncResult (callback, state); also the key; one reference
        i64 due{0};           // presentation time
    };
    enum class Note : u32 { Start = 3, Stop = 4, Pause = 5, Restart = 6, Rate = 7 };

    [[nodiscard]] u64 call_clock(u32 slot, Marshaler& m);
    [[nodiscard]] u64 call_rate(u32 slot, Marshaler& m);
    [[nodiscard]] u64 call_timer(u32 slot, Marshaler& m);
    [[nodiscard]] u64 call_shutdown(u32 slot, Marshaler& m);
    /// IMFClock slot @p slot forwarded to the time source (clock calls).
    [[nodiscard]] u32 forward(Marshaler& m, u32 slot, const std::vector<u64>& args);
    /// Calls the time source's IMFClockStateSink (synchronously), then
    /// queues the notification of @p sinks (each one reference, dropped by
    /// the queued work).
    void notify(Marshaler& m, Note note, i64 system, i64 offset, float rate, bool to_time_source,
                std::vector<GuestAddr> sinks);
    void call_sink(Marshaler& m, GuestAddr sink, Note note, i64 system, i64 offset, float rate);
    /// The sinks, one reference each, in the order added.
    [[nodiscard]] std::vector<GuestAddr> snapshot_sinks(Marshaler& m);
    /// Completes every timer with MF_E_TIMER_ORPHANED.
    void orphan_timers(Marshaler& m);
    void fire_due(Marshaler& m);
    void reschedule(Marshaler& m);
    void deliver(Marshaler& m, GuestAddr result, u32 status);
    [[nodiscard]] u32 transition(Marshaler& m, MfClockState to, i64 offset);

    MfPlatManager& m_mgr;
    MfRuntime& m_rt;
    mutable std::mutex m_mutex;
    std::recursive_mutex m_sink_mutex;  // sink list changes vs snapshots (AddRef / Release only)
    MfClockState m_state{MfClockState::Invalid};
    GuestAddr m_ts{0};                 // one reference
    std::vector<GuestAddr> m_sinks;    // one reference each, add order
    float m_rate{1.0f};
    i64 m_last_offset{0};
    bool m_shutdown{false};
    u32 m_queue{0};                    // serial queue for the sink notifications
    std::vector<Timer> m_timers;
    MfWorkKey m_wake{0};
    GuestAddr m_wake_cb{0};            // host IMFAsyncCallback for the timer wake, one reference
    std::atomic<u32> m_pending{0};
};

/// MFCreatePresentationClock(IMFPresentationClock**).
[[nodiscard]] u32 mf_create_presentation_clock(MfPlatManager& mgr, Marshaler& m, GuestAddr out);
/// MFCreateSystemTimeSource(IMFPresentationTimeSource**).
[[nodiscard]] u32 mf_create_system_time_source(MfPlatManager& mgr, Marshaler& m, GuestAddr out);
/// MFShutdownObject(IUnknown*).
[[nodiscard]] u32 mf_shutdown_object(MfPlatManager& mgr, Marshaler& m, GuestAddr punk);

} // namespace vitreo::winapi::mf
