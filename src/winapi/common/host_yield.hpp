#pragma once

/// @file host_yield.hpp
/// @brief The host yield behind SwitchToThread and Sleep(0).
///
/// Learn: Sleep(0) makes the thread "relinquish the remainder of its time
/// slice but remain ready", and SwitchToThread yields only to a thread that is
/// ready on the calling processor; neither changes the caller's priority, so
/// with nothing else ready the thread simply continues.
///
/// std::this_thread::yield() is not that on macOS: it is sched_yield, i.e.
/// swtch_pri(0), which DEPRESSES the caller to the lowest priority until it is
/// next scheduled. Any runnable thread on the processor, of any priority and
/// any process, then runs first. A game's render thread busy-waits on worker
/// tasks through SwitchToThread; with swtch_pri, 77% of its preemptions in a
/// System Trace came directly after its own yield, handing the core to an
/// unrelated browser process while the frame waited.
///
/// Mach thread_switch with SWITCH_OPTION_NONE and no handoff thread yields to
/// ready threads of equal or higher priority and keeps the caller's priority.

#include <vitreo/types.hpp>
#include <vitreo/wait_trace.hpp>

#include <thread>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_switch.h>
#endif

namespace vitreo::winapi {

/// Called with every yield. A thread that yields again and again is waiting for
/// another thread, and each of its rounds costs a core's full power: a game's
/// render thread spent a quarter of every frame that way, on a machine whose
/// clocks fall when it gets hot. From the ninth round in a row the core rests
/// between two looks: WFE stops it until the next event, at the latest one tick
/// of the event stream later (1.35 us measured). The thread stays ready and on
/// its core, so what it waits for is seen a few microseconds late at most.
/// Returns whether it rested.
inline bool host_rest_between_yields() noexcept {
#if defined(__APPLE__) && defined(__aarch64__)
    constexpr u64 kSameWaitTicks = 24 * 4;  // 4 us at the 24 MHz of every Apple core
    constexpr u32 kRoundsAtFullSpeed = 8;
    constexpr u32 kRoundsOfShortRests = 32;
    thread_local u64 last = 0;
    thread_local u32 rounds = 0;
    const u64 now = mach_absolute_time();
    rounds = now - last <= kSameWaitTicks ? rounds + 1 : 0;
    last = now;
    if (rounds < kRoundsAtFullSpeed) return false;
    // The first event is often pending already.
    const int events = rounds < kRoundsOfShortRests ? 2 : 4;
    for (int i = 0; i < events; ++i) asm volatile("wfe" ::: "memory");
    last = mach_absolute_time();
    return true;
#else
    return false;
#endif
}

inline void host_yield_timeslice() noexcept {
#if defined(__APPLE__)
    namespace trace = ::vitreo::diagnostics::wait_trace;
    const bool traced = trace::on();
    const u64 began = traced ? trace::now() : 0;
    (void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);
    (void)host_rest_between_yields();
    if (traced) [[unlikely]] trace::yielded(began);
#else
    std::this_thread::yield();
#endif
}

/// Learn (SwitchToThread): yield only to a thread already waiting for this
/// processor, and return at once when the processor's queue is empty.
/// thread_switch puts the caller behind every runnable thread on the machine,
/// so a render thread polling a completion flag gives its core away on every
/// call. Other guest threads are host threads of their own and already run on
/// the other cores. This hint does not enter the kernel. Returns whether the
/// core rested meanwhile.
inline bool host_yield_processor_hint() noexcept {
#if defined(__aarch64__)
    asm volatile("yield" ::: "memory");
    namespace trace = ::vitreo::diagnostics::wait_trace;
    if (trace::on()) [[unlikely]] {
        const u64 began = trace::now();
        const bool rested = host_rest_between_yields();
        trace::yielded(began);
        return rested;
    }
    return host_rest_between_yields();
#else
    host_yield_timeslice();
    return false;
#endif
}

}  // namespace vitreo::winapi
