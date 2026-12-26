// SPDX-License-Identifier: LGPL-2.1-only

/// @file kernel32_ext_registration_crt_thread.cpp
/// @brief Extended kernel32 export table, part 2 of 9: MSVC CRT startup stubs, SList/SRW, threads.
///
/// A contiguous slice of the table that create_kernel32_ext_thunks builds
/// (see kernel32_ext_registration.cpp). The slice boundaries follow the
/// table's registration order, which matters: a name registered
/// twice resolves last-wins, and thunk addresses are assigned in
/// registration order. Do not reorder entries or call the parts out of
/// order.

#include "winapi/kernel32/system/kuser_shared_data.hpp"
#include "winapi/kernel32/kernel32_ext_registration_parts.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/system/ntdll/thread/context64.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/kernel32/filesystem/file_search.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/sync/critical_section.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/kernel32/memory/virtual_query.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/cpu/state/xstate_context.hpp"
#include <vitreo/diagnostics.hpp>
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "ipc/ipc_gate.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include "core/pe/loader/teb_setup.hpp"
#include "platform/macos/elevation_authorization.hpp"
#include "windowing/resources/resource_walker.hpp"

#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/filesystem.hpp"
#include "capsule/vfs/win_path.hpp"
#include "winapi/kernel32/environment/environment.hpp"
#include "winapi/system/ntdll/thread/restore_context64.hpp"

#include <pthread.h>
#include "winapi/system/ntdll/sync/slist.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"

#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

namespace {

using K32 = Kernel32ExtManager;

// =====================================================================
// MSVC CRT startup stubs
// =====================================================================

// IsValidCodePage (1 arg)
void kernel32_IsValidCodePage(Marshaler& m, Kernel32ExtManager& mgr) {
        if (m.arg(0) == 0) { m.set_return(0); return; }
        mgr.impl_IsValidCodePage(m); }

// USHORT QueryDepthSList(PSLIST_HEADER ListHead)
// https://learn.microsoft.com/en-us/windows/win32/api/interlockedapi/nf-interlockedapi-querydepthslist
// Depth is a 16-bit field in SLIST_HEADER (offset 4 on x86, low 16 bits on x64).
void kernel32_QueryDepthSList(Marshaler& m) {
            const GuestAddr head = m.arg_ptr(0);
            if (head == 0) {
                m.set_return(0);
                return;
            }
            m.set_return(slist::depth(m.memory(), head, m.cpu_is_64bit()));
        }

// SetThreadPriority (2 args)
void kernel32_SetThreadPriority(Marshaler& m, Kernel32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
        mgr.impl_SetThreadPriority(m); }

// SetThreadAffinityMask (2 args)
void kernel32_SetThreadAffinityMask(Marshaler& m, Kernel32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
        mgr.impl_SetThreadAffinityMask(m); }

// HANDLE FindFirstFileNameW(LPCWSTR lpFileName, DWORD dwFlags,
//                           LPDWORD StringLength, PWSTR LinkName)
// BOOL   FindNextFileNameW(HANDLE hFindStream, LPDWORD StringLength,
//                          PWSTR LinkName)
//
// Learn: https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-findfirstfilenamew
// Enumerates every hard link to a file. That requires an index the volume
// has to maintain; on volumes without one Windows reports
// ERROR_INVALID_FUNCTION. Vitreo's VFS keeps no reverse link index, and
// reporting only the queried name would silently under-report links --
// the documented "this volume cannot do it" answer is the right one.
void kernel32_FindFirstFileNameW(Marshaler& m) {
            constexpr u64 INVALID_HANDLE = ~0ull;
            (void)m.arg(0);
            set_last_error(error_codes::ERROR_INVALID_FUNCTION);
            m.set_return(INVALID_HANDLE);
        }

void kernel32_FindNextFileNameW(Marshaler& m) {
            (void)m.arg(0);
            set_last_error(error_codes::ERROR_INVALID_FUNCTION);
            m.set_return(0);
        }

// GetProcessAffinityMask (3 args)
void kernel32_GetProcessAffinityMask(Marshaler& m, Kernel32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
        mgr.impl_GetProcessAffinityMask(m); }

// ---- XSTATE / processor group ----
//
// The XState context family (Learn winbase.h: InitializeContext(2),
// GetEnabledXStateFeatures, LocateXStateFeature, Get/SetXStateFeaturesMask,
// CopyContext). The CONTEXT_EX layout, flag validation and masks are
// measured (tools/oracle_probe/xstate_context_probe, _groups_probe) and live
// in core/cpu/state/xstate_context; the processor-dependent part is Vitreo's
// own CPUID (the XCR0 XGETBV reports), never the host's.

const cpu::XStateConfig& xstate_config(const Marshaler& m) {
    return cpu::guest_xstate_config(m.cpu_is_64bit());
}

cpu::ContextArch process_arch(const Marshaler& m) {
    return m.cpu_is_64bit() ? cpu::ContextArch::X64 : cpu::ContextArch::X86;
}

/// FALSE with the Win32 error for a failed XState call; a record that is not
/// guest memory takes the access violation Windows' own code would take.
void fail_xstate(Marshaler& m, cpu::XStateStatus status, GuestAddr address) {
    switch (status) {
        case cpu::XStateStatus::InvalidParameter:
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            break;
        case cpu::XStateStatus::NotSupported:
            set_last_error(error_codes::ERROR_NOT_SUPPORTED);
            break;
        case cpu::XStateStatus::InsufficientBuffer:
            set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
            break;
        case cpu::XStateStatus::MoreData:
            set_last_error(error_codes::ERROR_MORE_DATA);
            break;
        case cpu::XStateStatus::Fault:
            if (!m.raise_access_violation(false, address)) {
                set_last_error(error_codes::ERROR_NOACCESS);
            }
            break;
        case cpu::XStateStatus::Ok:
            break;
    }
    m.set_return(0u);
}

// DWORD64 GetEnabledXStateFeatures(void)
void kernel32_GetEnabledXStateFeatures(Marshaler& m) {
    m.set_return_i64(xstate_config(m).enabled);  // DWORD64: EDX:EAX on x86
}

// BOOL InitializeContext(PVOID Buffer, DWORD ContextFlags, PCONTEXT* Context,
//                        PDWORD ContextLength)
// BOOL InitializeContext2(..., ULONG64 XStateCompactionMask)
void initialize_context_common(Marshaler& m, const u64* compaction_mask) {
    const GuestAddr buffer = m.arg_ptr(0);
    const u32 flags = static_cast<u32>(m.arg(1));
    const GuestAddr context_out = m.arg_ptr(2);
    const GuestAddr length_ptr = m.arg_ptr(3);
    const auto length = m.read_u32(length_ptr);
    if (!length.is_ok()) {
        // Measured: a NULL ContextLength faults inside kernelbase.
        fail_xstate(m, cpu::XStateStatus::Fault, length_ptr);
        return;
    }
    const auto r = cpu::initialize_context(m.memory(), buffer, flags, length.value(),
                                           compaction_mask, xstate_config(m));
    if (r.status == cpu::XStateStatus::Ok ||
        r.status == cpu::XStateStatus::InsufficientBuffer) {
        (void)m.write_u32(length_ptr, r.required);
    }
    if (r.status != cpu::XStateStatus::Ok) {
        fail_xstate(m, r.status, buffer);
        return;
    }
    if (context_out != 0) {
        const bool ok = m.cpu_is_64bit()
                            ? m.write_u64(context_out, r.context).is_ok()
                            : m.write_u32(context_out, static_cast<u32>(r.context)).is_ok();
        if (!ok) {
            fail_xstate(m, cpu::XStateStatus::Fault, context_out);
            return;
        }
    }
    m.set_return(1u);
}

void kernel32_InitializeContext(Marshaler& m) { initialize_context_common(m, nullptr); }

void kernel32_InitializeContext2(Marshaler& m) {
    // The ULONG64 is the fifth argument: a stack qword on x64, two stack
    // dwords (low first) on x86.
    const u64 mask = m.cpu_is_64bit() ? m.arg(4) : (m.arg(5) << 32) | (m.arg(4) & 0xFFFFFFFFu);
    initialize_context_common(m, &mask);
}

// PVOID LocateXStateFeature(PCONTEXT Context, DWORD FeatureId, PDWORD Length)
// Measured: NULL for a feature the record does not hold, *Length untouched
// and no last error; the legacy areas are the CONTEXT's own FXSAVE image.
void kernel32_LocateXStateFeature(Marshaler& m) {
    const GuestAddr context = m.arg_ptr(0);
    const u32 feature = static_cast<u32>(m.arg(1));
    const GuestAddr length_out = m.arg_ptr(2);
    u32 length = 0;
    const GuestAddr found = cpu::locate_xstate_feature(
        m.memory(), context, process_arch(m), feature, length, xstate_config(m));
    if (found != 0 && length_out != 0) (void)m.write_u32(length_out, length);
    m.set_return(static_cast<u64>(found));
}

// BOOL GetXStateFeaturesMask(PCONTEXT Context, PDWORD64 FeatureMask)
void kernel32_GetXStateFeaturesMask(Marshaler& m) {
    const GuestAddr context = m.arg_ptr(0);
    const GuestAddr mask_out = m.arg_ptr(1);
    u64 mask = 0;
    const auto s = cpu::get_xstate_features_mask(m.memory(), context, process_arch(m),
                                                 mask, xstate_config(m));
    if (s != cpu::XStateStatus::Ok) {
        fail_xstate(m, s, context);
        return;
    }
    if (!m.write_u64(mask_out, mask).is_ok()) {
        fail_xstate(m, cpu::XStateStatus::Fault, mask_out);
        return;
    }
    m.set_return(1u);
}

// BOOL SetXStateFeaturesMask(PCONTEXT Context, DWORD64 FeatureMask)
void kernel32_SetXStateFeaturesMask(Marshaler& m) {
    const GuestAddr context = m.arg_ptr(0);
    const u64 mask = m.cpu_is_64bit() ? m.arg(1) : (m.arg(2) << 32) | (m.arg(1) & 0xFFFFFFFFu);
    const auto s = cpu::set_xstate_features_mask(m.memory(), context, process_arch(m),
                                                 mask, xstate_config(m));
    if (s != cpu::XStateStatus::Ok) {
        fail_xstate(m, s, context);
        return;
    }
    m.set_return(1u);
}

// BOOL CopyContext(PCONTEXT Destination, DWORD ContextFlags, PCONTEXT Source)
void kernel32_CopyContext(Marshaler& m) {
    const GuestAddr destination = m.arg_ptr(0);
    const u32 flags = static_cast<u32>(m.arg(1));
    const GuestAddr source = m.arg_ptr(2);
    const auto s = cpu::copy_context(m.memory(), destination, flags, source,
                                     process_arch(m), xstate_config(m));
    if (s != cpu::XStateStatus::Ok) {
        fail_xstate(m, s, destination);
        return;
    }
    m.set_return(1u);
}

// BOOL GetProcessGroupAffinity(HANDLE, PUSHORT GroupCount, PUSHORT Array)
void kernel32_GetProcessGroupAffinity(Marshaler& m) {
            const GuestAddr count_ptr = m.arg_ptr(1);
            const GuestAddr array_ptr = m.arg_ptr(2);
            if (m.arg(0) == 0 || count_ptr == 0) {
                set_last_error(error_codes::ERROR_INVALID_PARAMETER);
                m.set_return(0);
                return;
            }
            const auto have = m.read_u16(count_ptr);
            const u16 capacity = have.is_ok() ? have.value() : 0;
            // One processor group, number 0. Windows reports
            // ERROR_INSUFFICIENT_BUFFER and the REQUIRED count when the array
            // is too small, so a caller that sizes then retries works.
            (void)m.write_u16(count_ptr, 1);
            if (capacity < 1 || array_ptr == 0) {
                set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
                m.set_return(0);
                return;
            }
            (void)m.write_u16(array_ptr, 0);
            m.set_return(1u);
        }

// SetProcessAffinityMask (2 args)
void kernel32_SetProcessAffinityMask(Marshaler& m, Kernel32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_PARAMETER); m.set_return(0); return; }
        mgr.impl_SetProcessAffinityMask(m); }

// ProcessIdToSessionId (2 args)
void kernel32_ProcessIdToSessionId(Marshaler& m, Kernel32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_PARAMETER); m.set_return(0); return; }
        mgr.impl_ProcessIdToSessionId(m); }

// Rows in registration order (it matters: see the file comment).
constexpr ExportRow<K32> kCrtThreadExports[] = {
    // MSVC CRT startup stubs
    row<K32, &K32::impl_EncodePointer>("EncodePointer", 0, 4),
    row<K32, &K32::impl_DecodePointer>("DecodePointer", 0, 4),
    row<K32, kernel32_IsValidCodePage>("IsValidCodePage", 0, 4),
    row<K32, &K32::impl_GetCPInfo>("GetCPInfo", 0, 8),
    row<K32, &K32::impl_GetStringTypeW>("GetStringTypeW", 0, 16),
    row<K32, &K32::impl_LCMapStringW>("LCMapStringW", 0, 24),
    row<K32, &K32::impl_RtlUnwind>("RtlUnwind", 0, 16),
    row<K32, &K32::impl_RaiseException>("RaiseException", 0, 16),
    row<K32, &K32::impl_InitializeSListHead>("InitializeSListHead", 0, 4),
    row<K32, &K32::impl_InterlockedPushEntrySList>("InterlockedPushEntrySList", 0, 8),
    row<K32, kernel32_QueryDepthSList>("QueryDepthSList", 0, 4),
    row<K32, &K32::impl_InitializeSRWLock>("InitializeSRWLock", 0, 4),
    row<K32, &K32::impl_TryAcquireSRWLockExclusive>("TryAcquireSRWLockExclusive", 0, 4),
    row<K32, &K32::impl_InitOnceBeginInitialize>("InitOnceBeginInitialize", 0, 16),
    row<K32, &K32::impl_InitOnceComplete>("InitOnceComplete", 0, 12),
    // CreateEventA -- now handled by SyncManager (real event creation)
    row<K32, &K32::impl_WaitForSingleObjectEx>("WaitForSingleObjectEx", 0, 12),
    row<K32, &K32::impl_SwitchToThread>("SwitchToThread", 0, 0),
    row<K32, kernel32_SetThreadPriority>("SetThreadPriority", 0, 8),
    row<K32, kernel32_SetThreadAffinityMask>("SetThreadAffinityMask", 0, 8),
    row<K32, &K32::impl_SetThreadIdealProcessor>("SetThreadIdealProcessor", 0, 8),  // stdcall
    row<K32, &K32::impl_OpenThread>("OpenThread", 0, 12),
    row<K32, &K32::impl_GetCurrentProcessorNumber>("GetCurrentProcessorNumber", 0, 0),
    // VOID GetCurrentThreadStackLimits(PULONG_PTR LowLimit,
    //                                  PULONG_PTR HighLimit)  (2 args)
    row<K32, &K32::impl_GetCurrentThreadStackLimits>("GetCurrentThreadStackLimits", 0, 8),
    // BOOL SetThreadStackGuarantee(PULONG StackSizeInBytes)  (1 arg)
    row<K32, &K32::impl_SetThreadStackGuarantee>("SetThreadStackGuarantee", 0, 4),
    row<K32, kernel32_FindFirstFileNameW>("FindFirstFileNameW", 0, 16),
    row<K32, kernel32_FindNextFileNameW>("FindNextFileNameW", 0, 12),
    // BOOL GetCurrentProcessorNumberEx(PPROCESSOR_NUMBER ProcNumber)
    //
    // Learn: https://learn.microsoft.com/en-us/windows/win32/api/processtopologyapi/nf-processtopologyapi-getcurrentprocessornumberex
    // PROCESSOR_NUMBER { WORD Group; BYTE Number; BYTE Reserved; }. Vitreo
    // presents a single processor group; Number is the host CPU the thread
    // is currently scheduled on (same as GetCurrentProcessorNumber).
    row<K32, &K32::impl_GetCurrentProcessorNumberEx>("GetCurrentProcessorNumberEx", 0, 4),
    row<K32, &K32::impl_GetThreadPriority>("GetThreadPriority", 0, 4),
    row<K32, kernel32_GetProcessAffinityMask>("GetProcessAffinityMask", 0, 12),
    // XSTATE / processor group
    row<K32, kernel32_GetEnabledXStateFeatures>("GetEnabledXStateFeatures", 0, 0),
    row<K32, kernel32_LocateXStateFeature>("LocateXStateFeature", 0, 12),
    row<K32, kernel32_InitializeContext>("InitializeContext", 0, 16),
    row<K32, kernel32_InitializeContext2>("InitializeContext2", 0, 24),
    row<K32, kernel32_GetXStateFeaturesMask>("GetXStateFeaturesMask", 0, 8),
    row<K32, kernel32_SetXStateFeaturesMask>("SetXStateFeaturesMask", 0, 12),
    row<K32, kernel32_CopyContext>("CopyContext", 0, 12),
    row<K32, kernel32_GetProcessGroupAffinity>("GetProcessGroupAffinity", 0, 12),
    row<K32, kernel32_SetProcessAffinityMask>("SetProcessAffinityMask", 0, 8),
    row<K32, kernel32_ProcessIdToSessionId>("ProcessIdToSessionId", 0, 8),
    row<K32, &K32::impl_OutputDebugStringA>("OutputDebugStringA", 0, 4),
    row<K32, &K32::impl_OutputDebugStringW>("OutputDebugStringW", 0, 4),
    row<K32, &K32::impl_DebugBreak>("DebugBreak", 0, 0),
};

}  // namespace

void append_crt_thread_exports(Kernel32ExtManager& mgr, DllExports& exports) {
    append_rows(exports, kCrtThreadExports, mgr);
}

} // namespace vitreo::winapi::kernel32
