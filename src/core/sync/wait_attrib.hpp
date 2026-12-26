// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file wait_attrib.hpp
/// @brief VITREO_WAIT_ATTRIB=1: where guest threads spend their blocking
/// waits, and who ends them.
///
/// Every ntsync wait (WaitForSingleObject(Ex), WaitForMultipleObjects(Ex),
/// NtWaitForSingleObject / NtWaitForMultipleObjects, SignalObjectAndWait)
/// that lasts at least 0.5 ms is added to a bucket keyed by
///   waiting thread (its host name: the guest's SetThreadDescription /
///   THREADNAME name, which Vitreo copies onto the host thread)
///   x object kind (event, semaphore, mutex, timer, or the role a signal
///   scope gave it: thread, gpu-fence-event, swapchain-waitable)
///   x the thread that last set / released the object (or "timeout").
/// Once a second the thread that crosses the second prints one
/// `[wait-attrib]` line with the top five buckets in ms per second. Waits
/// that ended in a timeout (idle pools polling) are left out of that top
/// five unless the waiter is a focus thread.
///
/// Focus threads (VITREO_WAIT_ATTRIB_THREADS, a comma list of waiter-name
/// prefixes; default GameThread,RenderThread,RHIThread,RHISubmissionThread,
/// RHIInterruptThread) also get one `[wait-attrib] thread="<name>" ...` line
/// each window with their own top three, so the frame-critical threads stay
/// visible when idle threads dominate the global list.
///
/// Off by default; then every hook is one load of a relaxed atomic and a
/// predictable branch.

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace vitreo::ntsync::wait_attrib {

/// What an object is used for, beyond its NT type. Set by the signalling
/// side (RoleScope) or at creation.
enum class Role : std::uint8_t {
    None = 0,
    Thread,             ///< a thread object, signalled at thread exit
    GpuFenceEvent,      ///< an event a GPU fence sets (ID3D12Fence::SetEventOnCompletion, ...)
    SwapchainWaitable,  ///< IDXGISwapChain2 frame-latency waitable object
};

extern std::atomic<bool> g_on;

[[nodiscard]] inline bool on() noexcept { return g_on.load(std::memory_order_relaxed); }

/// Tests only: turn the collection on or off and drop what was collected.
void set_enabled_for_testing(bool enabled);

/// This thread's attribution id (registered on first use; its name is
/// re-read from the host thread at most once a second). 0 is "none".
[[nodiscard]] std::uint32_t self_id(std::uint32_t guest_tid = 0);

/// The role this thread's signals give an object (RoleScope), else None.
[[nodiscard]] Role current_role() noexcept;

/// Signals made on this thread while it lives tag their objects @p role.
class RoleScope {
public:
    explicit RoleScope(Role role) noexcept;
    ~RoleScope();
    RoleScope(const RoleScope&) = delete;
    RoleScope& operator=(const RoleScope&) = delete;

private:
    Role m_previous;
};

/// Object kind code: 0..3 are ObjType (Event, Mutex, Semaphore, Timer),
/// 16 + Role for a role.
[[nodiscard]] std::uint8_t kind_code(std::uint8_t obj_type, Role role) noexcept;

/// One finished wait: @p signaller 0 means the wait timed out.
void record(std::uint32_t waiter, std::uint8_t kind, std::uint32_t signaller,
            std::uint64_t waited_ns);

struct Entry {
    std::string waiter;
    std::string kind;
    std::string signaller;
    double ms{0};
    std::uint64_t count{0};
};

/// The buckets collected since the last print (or snapshot), largest
/// first, without clearing them.
[[nodiscard]] std::vector<Entry> snapshot();

/// The `[wait-attrib] ...` line for @p entries over @p seconds.
[[nodiscard]] std::string format_line(const std::vector<Entry>& entries, double seconds,
                                      std::size_t top = 5);

/// The focus list from a comma-separated text: entries trimmed of blanks,
/// empty ones dropped. nullptr or "" gives an empty list.
[[nodiscard]] std::vector<std::string> parse_thread_list(const char* text);

/// Whether @p waiter starts with one of @p focus ("RenderThread" matches
/// "RenderThread 0").
[[nodiscard]] bool is_focus(const std::string& waiter, const std::vector<std::string>& focus);

/// Every line one window prints: the global line (top five, timed-out waits
/// of non-focus waiters left out; total= still counts every bucket), then
/// for each focus waiter present in @p entries, largest first, a
/// `[wait-attrib] thread="<waiter>" ...` line with its top @p per_thread.
[[nodiscard]] std::vector<std::string> format_window(const std::vector<Entry>& entries,
                                                     double seconds,
                                                     const std::vector<std::string>& focus,
                                                     std::size_t per_thread = 3);

}  // namespace vitreo::ntsync::wait_attrib
