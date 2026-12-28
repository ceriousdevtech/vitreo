// SPDX-License-Identifier: LGPL-2.1-only

/// @file ntdll_registration_debug_slist_thread_start.cpp
/// @brief Extended ntdll export table, part 11 of 11: the debug-break exports,
///        the Rtl SList family, RtlRestoreContext and the thread start / exit
///        exports.
///
/// A contiguous slice of the table that make_ntdll_ext_exports builds
/// (see ntdll_registration.cpp). The slice boundaries follow the table's
/// registration order, which matters: ordinals come from the
/// running `ordinal++` counter and ModuleManager derives the service
/// veneers from entry order. Do not reorder entries or call the parts out
/// of order.

#include "winapi/system/ntdll/ldr_resource.hpp"
#include "winapi/system/ntdll/nt_debug_services.hpp"
#include "winapi/system/ntdll/nt_uuid_allocator.hpp"
#include "core/pe/os_version.hpp"
#include "winapi/system/ntdll/ntdll_registration_parts.hpp"
#include "winapi/system/ntdll/sync/slist.hpp"
#include "winapi/system/ntdll/thread/restore_context64.hpp"
#include "core/cpu/seh/seh32.hpp"
#include "winapi/core/export_table.hpp"
#include <cstdio>

namespace vitreo::winapi::inline ntdll {

namespace {

void ntdll_raise_breakpoint(Marshaler& m) {
        auto* cpu = m.cpu();
        if (cpu != nullptr) {
            // DbgBreakPoint and DbgUserBreakPoint execute INT3. Model the
            // resulting software exception through the same pending-raise
            // path used by other API thunks; the dispatcher simulates the
            // routine's return before entering VEH/SEH.
            cpu->pending_raise.active = true;
            cpu->pending_raise.from_helper = false;
            cpu->pending_raise.code = cpu::STATUS_BREAKPOINT;
            cpu->pending_raise.flags = 0;
            cpu->pending_raise.num_args = 0;
        }
        m.set_return(0);
}

// VOID RtlGetNtVersionNumbers(PULONG Major, PULONG Minor, PULONG Build):
// each pointer optional; the build carries 0xF0000000, the "free build"
// marker (os_version_sources_probe RtlGetNtVersionNumbers flags=f0000000).
void ntdll_RtlGetNtVersionNumbers(Marshaler& m) {
            const GuestAddr major = m.arg_ptr(0);
            const GuestAddr minor = m.arg_ptr(1);
            const GuestAddr build = m.arg_ptr(2);
            if (major != 0) (void)m.write_u32(major, pe::kOsMajorVersion);
            if (minor != 0) (void)m.write_u32(minor, pe::kOsMinorVersion);
            if (build != 0) (void)m.write_u32(build, pe::kOsBuildNumber | 0xF0000000u);
}

// Rtl*SList: the same lists as kernel32's (synchronization/slist.hpp).
// RtlInterlockedPush/Pop/Flush/PushList are __fastcall on x86, which this
// export path does not marshal; that bitness fails loudly.
bool ntdll_x86_fastcall_gap(Marshaler& m, const char* name) {
        if (m.cpu_is_64bit()) return false;
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ntdll!%s: x86 __fastcall entry\n", name);
        m.set_return(0);
        return true;
}

void ntdll_RtlInitializeSListHead(Marshaler& m) {
            if (m.arg_ptr(0) != 0) slist::initialize(m.memory(), m.arg_ptr(0), m.cpu_is_64bit());
}

void ntdll_RtlQueryDepthSList(Marshaler& m) {
            m.set_return(m.arg_ptr(0) == 0 ? 0 : slist::depth(m.memory(), m.arg_ptr(0), m.cpu_is_64bit()));
}

void ntdll_RtlFirstEntrySList(Marshaler& m) {
            m.set_return(m.arg_ptr(0) == 0 ? 0 : slist::first(m.memory(), m.arg_ptr(0), m.cpu_is_64bit()));
}

void ntdll_RtlInterlockedPushEntrySList(Marshaler& m) {
            if (ntdll_x86_fastcall_gap(m, "RtlInterlockedPushEntrySList")) return;
            if (m.arg_ptr(0) == 0 || m.arg_ptr(1) == 0) { m.set_return(0); return; }
            m.set_return(slist::push(m.memory(), m.arg_ptr(0), m.arg_ptr(1), true));
}

void ntdll_RtlInterlockedPopEntrySList(Marshaler& m) {
            if (ntdll_x86_fastcall_gap(m, "RtlInterlockedPopEntrySList")) return;
            m.set_return(m.arg_ptr(0) == 0 ? 0 : slist::pop(m.memory(), m.arg_ptr(0), true));
}

void ntdll_RtlInterlockedFlushSList(Marshaler& m) {
            if (ntdll_x86_fastcall_gap(m, "RtlInterlockedFlushSList")) return;
            m.set_return(m.arg_ptr(0) == 0 ? 0 : slist::flush(m.memory(), m.arg_ptr(0), true));
}

void ntdll_RtlInterlockedPushListSListEx(Marshaler& m) {
            if (m.arg_ptr(0) == 0 || m.arg_ptr(1) == 0 || m.arg_ptr(2) == 0) { m.set_return(0); return; }
            m.set_return(slist::push_list(m.memory(), m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2),
                                          static_cast<u32>(m.arg(3)), m.cpu_is_64bit()));
}

// RtlRestoreContext (Learn winnt.h): restore a CONTEXT, applying the
// STATUS_LONGJUMP / STATUS_UNWIND_CONSOLIDATE ExceptionRecord forms.
void ntdll_RtlRestoreContext(Marshaler& m, NtdllExtManager& mgr) {
    rtl_restore_context(m, mgr.module_manager());
}

// NTSTATUS NtAllocateUuids(PULARGE_INTEGER Time, PULONG Range,
//                          PULONG Sequence, PCHAR Seed)
// Not on Learn; every value is nt_allocate_uuids_probe.expected (see
// nt_uuid_allocator.hpp): RPC_NT_UUID_LOCAL_ONLY with a 10000-tick block
// one second behind the system time, the per-boot sequence and the
// machine-wide random node; a NULL output is STATUS_ACCESS_VIOLATION.
void ntdll_NtAllocateUuids(Marshaler& m) {
            constexpr u32 kStatusAccessViolation = 0xC0000005u;
            const GuestAddr time_ptr = m.arg_ptr(0);
            const GuestAddr range_ptr = m.arg_ptr(1);
            const GuestAddr sequence_ptr = m.arg_ptr(2);
            const GuestAddr seed_ptr = m.arg_ptr(3);
            if (time_ptr == 0 || range_ptr == 0 || sequence_ptr == 0 || seed_ptr == 0) {
                m.set_return(kStatusAccessViolation);
                return;
            }
            const ntdll::UuidAllocation a = ntdll::allocate_uuids();
            bool ok = m.write_u64(time_ptr, a.time).is_ok() &&
                      m.write_u32(range_ptr, a.range).is_ok() &&
                      m.write_u32(sequence_ptr, a.sequence).is_ok();
            for (usize i = 0; ok && i < a.seed.size(); ++i) {
                ok = m.write_u8(seed_ptr + static_cast<GuestAddr>(i), a.seed[i]).is_ok();
            }
            m.set_return(ok ? ntdll::kRpcNtUuidLocalOnly : kStatusAccessViolation);
}

// Name-only (ordinal 0) rows ahead of the first `ordinal++` entry. Keep these
// late additions at the tail so the service ordinals of the existing
// synthetic ntdll image remain stable.
constexpr ExportRow<NtdllExtManager> kDebugSlistExports[] = {
    row<NtdllExtManager, ntdll_raise_breakpoint>("DbgBreakPoint", 0, 0),
    row<NtdllExtManager, ntdll_raise_breakpoint>("DbgUserBreakPoint", 0, 0),
    row<NtdllExtManager, ntdll_RtlGetNtVersionNumbers>("RtlGetNtVersionNumbers", 0, 12),
    row<NtdllExtManager, ntdll_RtlInitializeSListHead>("RtlInitializeSListHead", 0, 4),
    row<NtdllExtManager, ntdll_RtlQueryDepthSList>("RtlQueryDepthSList", 0, 4),
    row<NtdllExtManager, ntdll_RtlFirstEntrySList>("RtlFirstEntrySList", 0, 4),
    row<NtdllExtManager, ntdll_RtlInterlockedPushEntrySList>("RtlInterlockedPushEntrySList", 0, 0),
    row<NtdllExtManager, ntdll_RtlInterlockedPopEntrySList>("RtlInterlockedPopEntrySList", 0, 0),
    row<NtdllExtManager, ntdll_RtlInterlockedFlushSList>("RtlInterlockedFlushSList", 0, 0),
    row<NtdllExtManager, ntdll_RtlInterlockedPushListSListEx>("RtlInterlockedPushListSListEx", 0, 16),
    row<NtdllExtManager, ntdll_RtlRestoreContext>("RtlRestoreContext", 0, 0),
};

// Name-only (ordinal 0), like the late additions above, so the ordinals
// already handed out stay put.
// NtQuerySecurityObject / NtSetSecurityObject (io/nt_security_object.cpp):
// name-only like NtAllocateUuids, appended after every ordinal.
constexpr ExportRow<NtdllExtManager> kSecurityObjectExports[] = {
    row<NtdllExtManager, ntdll::impl_NtQuerySecurityObject>("NtQuerySecurityObject", 0, 20),
    row<NtdllExtManager, ntdll::impl_NtQuerySecurityObject>("ZwQuerySecurityObject", 0, 20),
    row<NtdllExtManager, ntdll::impl_NtSetSecurityObject>("NtSetSecurityObject", 0, 12),
    row<NtdllExtManager, ntdll::impl_NtSetSecurityObject>("ZwSetSecurityObject", 0, 12),
};

// RtlCreateUserThread (thread/user_thread.cpp).
constexpr ExportRow<NtdllExtManager> kUserThreadExports[] = {
    row<NtdllExtManager, ntdll::impl_RtlCreateUserThread>("RtlCreateUserThread", 0, 40),
};

constexpr ExportRow<void> kUuidExports[] = {
    row<void, ntdll_NtAllocateUuids>("NtAllocateUuids", 0, 16),
};

// Every thread starts here (thread_lifecycle_probe SUSPENDED_START: the
// start context of a CREATE_SUSPENDED thread is RIP/EIP =
// RtlUserThreadStart with the routine in RCX/EAX and its parameter in
// RDX/EBX). It calls the routine and passes its result to
// RtlExitUserThread; neither returns.
void ntdll_RtlUserThreadStart(Marshaler& m, NtdllExtManager& mgr) {
            if (mgr.thread_manager() != nullptr) {
                mgr.thread_manager()->user_thread_start(m);
            }
}

// VOID RtlExitUserThread(NTSTATUS Status): ExitThread's native form.
void ntdll_RtlExitUserThread(Marshaler& m, NtdllExtManager& mgr) {
            if (mgr.thread_manager() != nullptr) {
                mgr.thread_manager()->exit_current_thread_noreturn(
                    m, static_cast<u32>(m.arg(0)));
            }
}

// The ordinals in the tables below are placeholders: each appended row takes
// the next value of the running `ordinal` counter, in row order, exactly as
// each `ordinal++` push did (number_appended_rows).
constexpr ExportRow<NtdllExtManager> kThreadStartExports[] = {
    row<NtdllExtManager, ntdll_RtlUserThreadStart>("RtlUserThreadStart", 0, 0),
    row<NtdllExtManager, ntdll_RtlExitUserThread>("RtlExitUserThread", 0, 4),
    // Debug-object and process-creation services Vitreo does not implement.
    // Windows publishes them, and a guest that derives service numbers from
    // the Zw* exports needs every name it resolves to be there; calling one
    // fails with STATUS_NOT_IMPLEMENTED. Stdcall bytes are the WoW64 stubs'
    // `ret n` on Windows.
    row<NtdllExtManager, ntdll::impl_NtCreateDebugObject>("NtCreateDebugObject", 0, 16),
};

constexpr ExportRow<NtdllExtManager> kResourceServiceExports[] = {
    // The native services a self-protecting image resolves by name and calls
    // before its own code runs (nt_debug_services.cpp).
    // The loader's resource services (ldr_resource.cpp).
    row<NtdllExtManager, ntdll::impl_LdrFindResource_U>("LdrFindResource_U", 0, 16),
    row<NtdllExtManager, ntdll::impl_LdrFindResourceDirectory_U>("LdrFindResourceDirectory_U", 0, 16),
    row<NtdllExtManager, ntdll::impl_LdrAccessResource>("LdrAccessResource", 0, 16),
    row<NtdllExtManager, ntdll::impl_NtOpenSection>("NtOpenSection", 0, 12),
    row<NtdllExtManager, ntdll::impl_NtSetInformationProcess>("NtSetInformationProcess", 0, 16),
    row<NtdllExtManager, ntdll::impl_NtRaiseHardError>("NtRaiseHardError", 0, 24),
    // NTSTATUS NtWaitForSingleObject(HANDLE, BOOLEAN Alertable,
    //                                PLARGE_INTEGER Timeout)
    row<NtdllExtManager, ntdll::impl_NtWaitForSingleObject>("NtWaitForSingleObject", 0, 12),
};

// Gives the entries appended since @p first the running ordinals, in order.
void number_appended_rows(DllExports& exports, usize first, u16& ordinal) {
    for (usize i = first; i < exports.entries.size(); ++i) {
        exports.entries[i].ordinal = ordinal++;
    }
}

}  // namespace

void append_debug_slist_thread_start_exports(NtdllExtManager& mgr,
                                             DllExports& exports, u16& ordinal) {
    append_rows(exports, kDebugSlistExports, mgr);

    // RtlUserThreadStart, RtlExitUserThread, NtCreateDebugObject.
    usize first = exports.entries.size();
    append_rows(exports, kThreadStartExports, mgr);
    number_appended_rows(exports, first, ordinal);
    add_unsupported_service(exports, ordinal, "NtDebugActiveProcess", 8);
    add_unsupported_service(exports, ordinal, "NtCreateUserProcess", 44);
    first = exports.entries.size();
    append_rows(exports, kResourceServiceExports, mgr);
    number_appended_rows(exports, first, ordinal);

    // NtAllocateUuids: name-only (ordinal 0), see kUuidExports.
    append_rows(exports, kUuidExports);
    append_rows(exports, kSecurityObjectExports, mgr);
    append_rows(exports, kUserThreadExports, mgr);
    // The Rtl counted-string family (rtl_strings.cpp): name-only entries at
    // the very end of the table, after every ordinal handed out above.
    append_rtl_string_exports(mgr, exports);
    // NT token services (ntdll_registration_tokens.cpp), name-only.
    append_token_service_exports(mgr, exports);
    append_namespace_service_exports(mgr, exports);
    append_rtl_security_exports(mgr, exports);
}

} // namespace vitreo::winapi::ntdll
