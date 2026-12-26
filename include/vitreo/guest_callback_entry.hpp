#pragma once

/// @file guest_callback_entry.hpp
/// @brief What the system code that calls a guest callback does with an
///        exception nothing in the callback handles.
///
/// The WinAPI layer, which makes the calls, names the policy; the execution
/// loop, which dispatches the exception, applies it. Neither can include the
/// other's headers. Measured on Windows, x86 and x64, by
/// tools/oracle_probe/seh_callback_unhandled_probe
/// (tests/oracle_data/seh_callback_unhandled_probe{,.x64}.expected).

#include "vitreo/types.hpp"

namespace vitreo {

enum class CallbackExceptionPolicy : u8 {
    /// No system frame sits between the callback and its caller: the walk
    /// goes on into the caller's registrations, one of which may take it;
    /// with none, the thread-start frame runs the top-level filter, unwinds
    /// every frame above it with STATUS_UNWIND and the process ends with the
    /// code. A thread's start routine, a window procedure DispatchMessage or
    /// SendMessage calls, a user APC, an EnumWindows callback.
    PassToCaller,
    /// A system frame below the callback takes it: no filter, the
    /// callback's frames are unwound with STATUS_UNWIND, nothing of the
    /// caller's is called, and the system call returns its failure. A
    /// TIMERPROC DispatchMessage calls (DispatchMessage returns 0), DllMain
    /// (FALSE: LoadLibrary fails with ERROR_DLL_INIT_FAILED).
    Swallow,
    /// The kernel's user-callback boundary: the top-level filter runs,
    /// nothing is unwound, the caller's frames are not searched, and the
    /// process ends with STATUS_FATAL_USER_CALLBACK_EXCEPTION. A window
    /// procedure CreateWindowEx calls with WM_CREATE.
    FatalUserCallback,
};

namespace detail {
inline thread_local CallbackExceptionPolicy t_next_callback_exception_policy =
    CallbackExceptionPolicy::PassToCaller;
} // namespace detail

/// The policy of every guest callback this thread's system code enters while
/// the scope lives. A callback takes it at entry; system calls made from
/// inside the callback start again from PassToCaller.
class CallbackExceptionPolicyScope {
public:
    explicit CallbackExceptionPolicyScope(CallbackExceptionPolicy policy) noexcept
        : m_previous(detail::t_next_callback_exception_policy) {
        detail::t_next_callback_exception_policy = policy;
    }
    ~CallbackExceptionPolicyScope() {
        detail::t_next_callback_exception_policy = m_previous;
    }
    CallbackExceptionPolicyScope(const CallbackExceptionPolicyScope&) = delete;
    CallbackExceptionPolicyScope& operator=(const CallbackExceptionPolicyScope&) = delete;

private:
    CallbackExceptionPolicy m_previous;
};

/// The policy a guest callback entered now runs under.
[[nodiscard]] inline CallbackExceptionPolicy
next_callback_exception_policy() noexcept {
    return detail::t_next_callback_exception_policy;
}

} // namespace vitreo
