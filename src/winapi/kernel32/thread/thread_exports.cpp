// SPDX-License-Identifier: LGPL-2.1-only

/// @file thread_exports.cpp
/// @brief kernel32 CreateThread / ExitThread / thread identity and suspend
/// exports (THREAD-001)

#include "winapi/kernel32/thread/thread_exports.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/system/ntdll/thread/thread_diag.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "ipc/ipc_gate.hpp"

#include <vitreo/common.hpp>

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// Thunk Registration
// =============================================================================

static void kernel32_CreateThread(Marshaler& m, ThreadManager& mgr) {
    // SECURITY_ATTRIBUTES: only bInheritHandle is observed
    // (thread_lifecycle_probe CREATE_INHERIT). Security descriptor is
    // not applied (capsule has no NT security).
    u32 handle_flags = 0;
    const GuestAddr sa = m.arg_ptr(0);
    if (sa != 0) {
        // BOOL bInheritHandle at offset 8 (x64) / 8 (x86 after nLength+pad)
        // winnt.h: DWORD nLength; LPVOID lpSecurityDescriptor; BOOL bInheritHandle
        // x64: nLength@0, pad@4, lpSD@8, bInherit@16
        // x86: nLength@0, lpSD@4, bInherit@8
        const GuestAddr inherit_off = m.cpu_is_64bit() ? sa + 16 : sa + 8;
        if (m.read_u32(inherit_off).value_or(0) != 0) {
            handle_flags = HandleFlags::Inherit;
        }
    }
    const usize stack_size = static_cast<usize>(m.arg(1));
    GuestAddr start = m.arg(2);          // lpStartAddress
    GuestAddr param = m.arg(3);          // lpParameter
    u32 flags       = static_cast<u32>(m.arg(4));  // dwCreationFlags
    GuestAddr tid_ptr = m.arg_ptr(5);    // lpThreadId (output)

    u32 tid_val = 0;
    Handle h = mgr.create_thread(
        stack_size, start, param, flags, &tid_val, 0, handle_flags);
    if (h == NULL_HANDLE) {  // last error set by create_thread
        m.set_return(0);
        return;
    }

    if (tid_ptr != 0) {
        (void)m.write_u32(tid_ptr, tid_val);
    }

    VITREO_TRACE(
        "[thread] CreateThread: addr=0x%llx param=0x%llx flags=0x%x tid=%u -> handle=0x%x\n",
        static_cast<unsigned long long>(start),
        static_cast<unsigned long long>(param), flags, tid_val, h);
    if (environment_flag_enabled("VITREO_WIN_DIAG") ||
        thread_diag_enabled()) {
        ipc::ipc_log(
            "CreateThread start=0x%llx param=0x%llx flags=0x%x tid=%u -> h=0x%x",
            static_cast<unsigned long long>(start),
            static_cast<unsigned long long>(param), flags, tid_val, h);
    }
    // Launch the thread function asynchronously on a real host thread
    // (unless CREATE_SUSPENDED).
    if (!(flags & CREATE_SUSPENDED)) {
        VITREO_TRACE("[thread] Launching thread tid=%u via run_async\n", tid_val);
        // Mark as launched so resume_thread won't re-launch
        auto* gt = mgr.get_thread(tid_val);
        if (gt) gt->launched = true;
        mgr.run_async(tid_val, start, param);
    } else if (flags & CREATE_SUSPENDED) {
        VITREO_TRACE("[thread] Thread tid=%u created SUSPENDED\n", tid_val);
    }

    m.set_return(static_cast<u64>(h));
}

static void kernel32_ExitThread(Marshaler& m, ThreadManager& mgr) {
    mgr.exit_current_thread_noreturn(m, static_cast<u32>(m.arg(0)));
}

static void kernel32_GetExitCodeThread(Marshaler& m, ThreadManager& mgr) {
    Handle handle = static_cast<Handle>(m.arg(0));
    GuestAddr out_ptr = m.arg_ptr(1);
    if (const auto& external = mgr.external_exit_code_callback()) {
        if (const auto answer = external(handle)) {
            if (!answer->first) {
                m.set_return(0);
                return;
            }
            if (out_ptr) (void)m.write_u32(out_ptr, answer->second);
            m.set_return(1);
            return;
        }
    }
    auto result = mgr.get_exit_code(handle);
    if (result.is_ok()) {
        u32 code = result.value();
        // Check if thread is still running
        auto* gt = mgr.get_thread_by_handle(handle);
        if (gt && !gt->terminated) code = 259; // STILL_ACTIVE
        if (out_ptr) (void)m.write_u32(out_ptr, code);
        m.set_return(1); // TRUE
    } else {
        m.set_return(0); // FALSE
    }
}

static void kernel32_TerminateThread(Marshaler& m, ThreadManager& mgr) {
    Handle handle = static_cast<Handle>(m.arg(0));
    u32 exit_code = static_cast<u32>(m.arg(1));
    bool ok = mgr.terminate_thread(handle, exit_code);
    m.set_return(ok ? 1u : 0u);
}

static void kernel32_GetCurrentThread(Marshaler& m) {
    m.set_return(0xFFFFFFFFFFFFFFFEULL);
}

static void kernel32_GetCurrentThreadId(Marshaler& m, ThreadManager& mgr) {
    m.set_return(static_cast<u64>(mgr.get_current_thread_id()));
}

static void kernel32_ResumeThread(Marshaler& m, ThreadManager& mgr) {
    Handle handle = static_cast<Handle>(m.arg(0));
    u32 prev = mgr.resume_thread(handle);
    VITREO_TRACE("[thread] ResumeThread(0x%x) -> prev=%u\n", handle, prev);
    m.set_return(static_cast<u64>(prev));
}

static void kernel32_SuspendThread(Marshaler& m, ThreadManager& mgr) {
    Handle handle = static_cast<Handle>(m.arg(0));
    u32 prev = mgr.suspend_thread(handle);
    m.set_return(static_cast<u64>(prev));
}

namespace {
constexpr ExportRow<ThreadManager> kThreadExports[] = {
    // HANDLE CreateThread(lpSA, dwStackSize, lpStartAddress,
    //                     lpParameter, dwCreationFlags, lpThreadId)
    row<ThreadManager, kernel32_CreateThread>("CreateThread", 1, 24),
    // VOID ExitThread(DWORD dwExitCode) -- never returns to the caller.
    row<ThreadManager, kernel32_ExitThread>("ExitThread", 2, 4),
    // BOOL GetExitCodeThread(HANDLE hThread, LPDWORD lpExitCode)
    row<ThreadManager, kernel32_GetExitCodeThread>("GetExitCodeThread", 3, 8),
    // BOOL TerminateThread(HANDLE hThread, DWORD dwExitCode)
    row<ThreadManager, kernel32_TerminateThread>("TerminateThread", 4, 8),
    // HANDLE GetCurrentThread()
    row<ThreadManager, kernel32_GetCurrentThread>("GetCurrentThread", 5, 0),
    // DWORD GetCurrentThreadId()
    row<ThreadManager, kernel32_GetCurrentThreadId>("GetCurrentThreadId", 6, 0),
    // DWORD ResumeThread(HANDLE hThread)
    row<ThreadManager, kernel32_ResumeThread>("ResumeThread", 7, 4),
    // DWORD SuspendThread(HANDLE hThread)
    row<ThreadManager, kernel32_SuspendThread>("SuspendThread", 8, 4),
};
}  // namespace

DllExports create_thread_thunks(ThreadManager& mgr) {
    DllExports exports;
    exports.entries.reserve(8);

    append_rows(exports, kThreadExports, mgr);

    return exports;
}

} // namespace vitreo::winapi::kernel32
