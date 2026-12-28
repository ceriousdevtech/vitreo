// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file wait_trace.hpp
/// @brief Who waited for what, how long, and who ended it: every blocking
/// wait of every thread for a few seconds, guest waits and Vitreo's own.
///
/// `echo 10 > /tmp/vitreo-wait-trace.<pid>` records the next 10 seconds of
/// process <pid> (any Vitreo process, whether it shows frames or not) and
/// writes /tmp/vitreo-wait-trace.<pid>.<n>.bin; tools/wait_chain.py turns
/// that into the chain of waits of each frame. The times in the files of two
/// processes are on one clock.
///
/// What is recorded (Event): waits of 5 us and more in address_wait (guest
/// events, semaphores, mutexes, threads, SRW locks, condition variables,
/// WaitOnAddress), Condition below (Vitreo's queues, fences and locks),
/// Sleep and yields, plus marks for presents, submissions, command buffer
/// commits, the GPU's run of each, and the time spent translating guest code.
/// Every event carries the thread's own CPU clock, so time a thread spent
/// blocked where nothing is recorded shows as wall time without CPU time
/// instead of vanishing. The file also holds each guest thread's start (module
/// and offset) and the names of the shared objects waited for.
///
/// Off, a hook is one relaxed load and a branch on a path that is about to
/// enter the kernel.

#include <vitreo/types.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

namespace vitreo::diagnostics::wait_trace {

/// Written to the file: append only.
enum class Kind : u8 {
    Address = 0,        ///< an address wait nobody named
    NtObject,           ///< object: ntsync id of the first object waited for
    SharedObject,       ///< a named or duplicated object
    CriticalSection,    ///< object: the section
    SrwLock,            ///< object: the lock
    ConditionVariable,  ///< object: the variable
    WaitOnAddress,      ///< object: the guest address
    Sleep,              ///< object: nanoseconds asked for
    Yield,              ///< a run of Sleep(0) / SwitchToThread calls
    HostLock,           ///< a lock of Vitreo's
    VkFence,            ///< vkWaitForFences; object: the first fence
    VkAcquire,          ///< vkAcquireNextImageKHR; object: the swapchain
    VkQueue,            ///< the Vulkan queue's own threads
    MetalQueue,         ///< the encode thread, or a thread waiting for room
    GpuDone,            ///< object: the submission waited for
    Drawable,           ///< the display returning a drawable
    D3d12Queue,         ///< the Direct3D 12 layer's threads: submission, close, replay
    // Marks: began == ended, except GpuRun.
    Present = 32,       ///< the guest's Present call
    Submit,             ///< vkQueueSubmit; object: its fence
    Commit,             ///< a Metal command buffer; object: its number
    GpuRun,             ///< began, ended: when the GPU ran that number
    Translate,          ///< guest code translated; object: blocks, woken: ticks of it
};

/// What ended a wait. Internal waits are often bounded and go on: this is how
/// the last part of one ended.
enum class End : u8 { Unknown = 0, Signalled, TimedOut };

/// Who ended a wait, and when: thread 0 is "nobody known".
struct Wake {
    u64 ticks{0};
    u32 thread{0};
};

/// One record of the file.
struct Event {
    u64 began{0};  ///< mach_absolute_time
    u64 ended{0};
    u64 object{0};
    u64 woken{0};   ///< when the waker acted, 0 when unknown
    u64 cpu_ns{0};  ///< this thread's CPU time so far
    u16 waker{0};   ///< its thread's number in the file, 0 when unknown
    u8 core{0};     ///< where this thread went on: the core's number and 1
    u8 reserved{0};
    Kind kind{Kind::Address};
    End end{End::Unknown};
    /// Microseconds of this thread's waits too short for an event of their
    /// own since its previous event.
    u16 short_waits_us{0};
};
static_assert(sizeof(Event) == 48);

inline std::atomic<bool> g_on{false};
[[nodiscard]] inline bool on() noexcept { return g_on.load(std::memory_order_relaxed); }

[[nodiscard]] u64 now() noexcept;

/// This thread ends the waits on @p key now.
void signalled(const void* key) noexcept;
void signalled(u64 key) noexcept;
/// The last signalled(@p key) since @p began, if any.
[[nodiscard]] Wake last_signal(u64 key, u64 began) noexcept;

/// A wait of this thread that has ended (below 5 us only their sum is kept).
void waited(Kind kind, u64 object, u64 began, Wake wake, End end = End::Unknown) noexcept;
/// One Sleep(0) or SwitchToThread that began at @p began: consecutive ones
/// are one event.
void yielded(u64 began) noexcept;
void mark(Kind kind, u64 object) noexcept;
/// The GPU ran command buffer @p number, in seconds of its own clock (host
/// uptime, MTLCommandBuffer.GPUStartTime).
void gpu_ran(u64 number, double start, double end) noexcept;

/// What the file calls @p object. Call it only while on().
void name(u64 object, std::string_view text) noexcept;
/// This thread runs guest code from @p start on: the file names it so.
void guest_thread(u64 start) noexcept;
/// How the file writes a guest address.
void set_symbolizer(std::function<std::string(u64)> name_of);

/// The guest calls Present on this thread: marks the frame.
void frame() noexcept;

/// Starts a recording when the marker file asks for one, and ends it: called
/// a few times a second by a thread of the process that does nothing else.
void poll() noexcept;

/// What this thread's waits are for while it lives; the innermost counts.
/// @p key: what signalled() names, when not the thing waited on.
class Reason {
public:
    explicit Reason(Kind kind, u64 object = 0, u64 key = 0) noexcept {
        if (on()) [[unlikely]] enter(kind, object, key);
    }
    ~Reason() {
        if (m_entered) [[unlikely]] leave();
    }
    Reason(const Reason&) = delete;
    Reason& operator=(const Reason&) = delete;

    struct Value {
        Kind kind{Kind::Address};
        u64 object{0};
        u64 key{0};
        bool set{false};
    };
    [[nodiscard]] static Value current() noexcept;

private:
    void enter(Kind kind, u64 object, u64 key) noexcept;
    void leave() noexcept;
    Value m_outer{};
    bool m_entered{false};
};

/// Records the wait it spans, for the current Reason or else (@p kind, @p key).
class Span {
public:
    Span(Kind kind, u64 key) noexcept : m_kind(kind), m_key(key), m_on(on()) {
        if (m_on) [[unlikely]] m_began = now();
    }
    ~Span() {
        if (m_on) [[unlikely]] end();
    }
    Span(const Span&) = delete;
    Span& operator=(const Span&) = delete;

    void ended_by(End how) noexcept { m_end = how; }
    /// Keeps and returns @p result of an os_sync wait (-1 and errno).
    int waited_with(int result) noexcept {
        if (m_on) [[unlikely]] note(result);
        return result;
    }

private:
    void end() noexcept;
    void note(int result) noexcept;
    Kind m_kind;
    u64 m_key;
    u64 m_began{0};
    bool m_on;
    End m_end{End::Unknown};
};

/// This thread translates guest code while it lives: @p blocks of it. Runs of
/// them are one event, and one inside another is part of it.
class Translating {
public:
    explicit Translating(u32 blocks, bool really = true) noexcept : m_blocks(blocks) {
        if (really && on()) [[unlikely]] enter();
    }
    ~Translating() {
        if (m_entered) [[unlikely]] leave();
    }
    Translating(const Translating&) = delete;
    Translating& operator=(const Translating&) = delete;

private:
    void enter() noexcept;
    void leave() noexcept;
    u64 m_began{0};
    u32 m_blocks;
    bool m_entered{false};
};

/// A std::condition_variable(_any) whose waits and wakes are recorded.
template <class Base>
class Condition : public Base {
public:
    explicit Condition(Kind kind) : m_kind(kind) {}

    void notify_one() noexcept {
        if (on()) [[unlikely]] signalled(this);
        Base::notify_one();
    }
    void notify_all() noexcept {
        if (on()) [[unlikely]] signalled(this);
        Base::notify_all();
    }
    template <class Lock>
    void wait(Lock& lock) {
        Span span(m_kind, key());
        Base::wait(lock);
        span.ended_by(End::Signalled);
    }
    template <class Lock, class Ready>
    void wait(Lock& lock, Ready ready) {
        if (ready()) return;
        Span span(m_kind, key());
        Base::wait(lock, std::move(ready));
        span.ended_by(End::Signalled);
    }
    template <class Lock, class Rep, class Period>
    std::cv_status wait_for(Lock& lock, const std::chrono::duration<Rep, Period>& time) {
        Span span(m_kind, key());
        const std::cv_status status = Base::wait_for(lock, time);
        span.ended_by(status == std::cv_status::timeout ? End::TimedOut : End::Signalled);
        return status;
    }
    template <class Lock, class Rep, class Period, class Ready>
    bool wait_for(Lock& lock, const std::chrono::duration<Rep, Period>& time, Ready ready) {
        if (ready()) return true;
        Span span(m_kind, key());
        const bool now_ready = Base::wait_for(lock, time, std::move(ready));
        span.ended_by(now_ready ? End::Signalled : End::TimedOut);
        return now_ready;
    }

private:
    [[nodiscard]] u64 key() const noexcept { return reinterpret_cast<u64>(this); }
    Kind m_kind;
};

/// Tests only: record from now on; stop, and write the file to @p path.
void start_for_testing() noexcept;
[[nodiscard]] bool stop_for_testing(const char* path);

}  // namespace vitreo::diagnostics::wait_trace
