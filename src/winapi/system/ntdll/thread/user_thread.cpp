// SPDX-License-Identifier: LGPL-2.1-only
/// @file user_thread.cpp
/// @brief RtlCreateUserThread.
///
/// Not on Learn; measured by tools/oracle_probe/rtl_create_user_thread_probe.c
/// (x64 and x86 the same but for one row):
///  - the thread is a normal one: RtlUserThreadStart calls the routine, its
///    result is the exit code, the handle has THREAD_ALL_ACCESS, DLLs are
///    told. The last error is left alone;
///  - only CreateSuspended == TRUE (1) suspends; any other value runs it;
///  - MaximumStackSize / CommittedStackSize 0 come from the EXE header and
///    are rounded like NtCreateThreadEx's;
///  - the handle and the client id are optional, and untouched on failure;
///  - refused: a handle that is not one (STATUS_INVALID_HANDLE), not a
///    process (STATUS_OBJECT_TYPE_MISMATCH), without PROCESS_CREATE_THREAD
///    (STATUS_ACCESS_DENIED), more than 21 ZeroBits
///    (STATUS_INVALID_PARAMETER), a descriptor of another revision
///    (STATUS_UNKNOWN_REVISION). A null routine is not looked at.
///  - x86 only: a handle with nothing but PROCESS_CREATE_THREAD is refused
///    there (WoW64 reads the target with it); Vitreo grants it.
///  - a thread in another process is not done: STATUS_NOT_SUPPORTED, loudly.

#include "ipc/hwnd_registry.hpp"
#include "ipc/process_handle.hpp"
#include "winapi/advapi32/security/named_security.hpp"
#include "winapi/advapi32/security/object_security.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/nt_status.hpp"
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/system/ntdll/ntdll_internal.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"

#include <atomic>
#include <cstdio>

#include <unistd.h>

namespace vitreo::winapi::inline ntdll {

namespace {

constexpr u32 kProcessCreateThread = 0x0002u;
constexpr u32 kStatusUnknownRevision = 0xC0000058u;
constexpr u32 kStatusInvalidSecurityDescr = 0xC0000079u;
constexpr u32 kMaximumZeroBits = 21;

void unimplemented(const char* what) {
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ntdll!RtlCreateUserThread: %s\n", what);
}

/// Whether `process` is this process and may get a thread. NTSTATUS.
[[nodiscard]] u32 check_target(const HandleTable& handles, u64 raw) {
    const Handle process = static_cast<Handle>(raw);
    if (process == 0xFFFFFFFFu) return nt_status::STATUS_SUCCESS;
    const HandleType type = handles.get_type(process);
    if (type == HandleType::Invalid) return nt_status::STATUS_INVALID_HANDLE;
    if (type != HandleType::Process) return nt_status::STATUS_OBJECT_TYPE_MISMATCH;
    if ((object_security::held_rights(handles, process) & kProcessCreateThread) == 0) {
        return nt_status::STATUS_ACCESS_DENIED;
    }
    const auto* target = handles.get_as<ipc::ProcessObject>(process, HandleType::Process);
    if (target != nullptr && target->pid == ::getpid()) return nt_status::STATUS_SUCCESS;
    static std::atomic_flag said = ATOMIC_FLAG_INIT;
    if (!said.test_and_set()) unimplemented("a thread in another process");
    return nt_status::STATUS_NOT_SUPPORTED;
}

/// Put the components `sd` has on the new thread. NTSTATUS.
[[nodiscard]] u32 set_descriptor(Marshaler& m, SecurityStubs& stubs, Handle thread, GuestAddr sd) {
    const auto control = m.read_u16(sd + 2);
    if (control.is_err()) return nt_status::STATUS_ACCESS_VIOLATION;
    const bool relative = (control.value() & 0x8000u) != 0;
    const auto has = [&](u32 index) {
        if (relative || !m.cpu_is_64bit()) return m.read_u32(sd + 4 + 4 * index).value_or(0) != 0;
        return m.read_u64(sd + 8 + 8 * index).value_or(0) != 0;
    };
    u32 info = 0;
    if (has(0)) info |= named_sd::kOwner;
    if (has(1)) info |= named_sd::kGroup;
    if ((control.value() & 0x0004u) != 0) info |= named_sd::kDacl;
    if ((control.value() & 0x0010u) != 0) info |= named_sd::kLabel;
    if (info == 0) return nt_status::STATUS_SUCCESS;
    const u32 error = object_security::set(m, stubs, thread, info, sd);
    if (error == 0) return nt_status::STATUS_SUCCESS;
    std::fprintf(stderr, "[vitreo] ntdll!RtlCreateUserThread: thread descriptor refused (%u)\n", error);
    return kStatusInvalidSecurityDescr;
}

}  // namespace

// NTSTATUS RtlCreateUserThread(HANDLE ProcessHandle,
//   PSECURITY_DESCRIPTOR ThreadSecurityDescriptor, BOOLEAN CreateSuspended,
//   ULONG ZeroBits, SIZE_T MaximumStackSize, SIZE_T CommittedStackSize,
//   PUSER_THREAD_START_ROUTINE StartAddress, PVOID Parameter,
//   PHANDLE ThreadHandle, PCLIENT_ID ClientId) -- stdcall 40.
void ntdll::impl_RtlCreateUserThread(Marshaler& m, NtdllExtManager& mgr) {
    const u64 process = m.arg(0);
    const GuestAddr descriptor = m.arg_ptr(1);
    const bool suspended = static_cast<u8>(m.arg(2)) == 1;
    const u32 zero_bits = m.arg32(3);
    const u64 reserve = m.arg(4);
    const u64 commit = m.arg(5);
    const GuestAddr start = m.arg_ptr(6);
    const GuestAddr parameter = m.arg_ptr(7);
    const GuestAddr handle_out = m.arg_ptr(8);
    const GuestAddr client_id_out = m.arg_ptr(9);
    ThreadManager* threads = mgr.thread_manager();
    HandleTable* handles = mgr.handle_table();
    if (threads == nullptr || handles == nullptr) {
        m.set_return(nt_status::STATUS_INVALID_HANDLE);
        return;
    }
    if (const u32 status = check_target(*handles, process); status != nt_status::STATUS_SUCCESS) {
        m.set_return(status);
        return;
    }
    if (zero_bits > kMaximumZeroBits) {
        m.set_return(nt_status::STATUS_INVALID_PARAMETER);
        return;
    }
    if (descriptor != 0) {
        const auto revision = m.read_u8(descriptor);
        if (revision.is_err() || revision.value() != 1) {
            m.set_return(revision.is_err() ? nt_status::STATUS_ACCESS_VIOLATION : kStatusUnknownRevision);
            return;
        }
    }

    u32 tid = 0;
    const Handle thread = threads->create_thread(0, start, parameter, suspended ? CREATE_SUSPENDED : 0,
                                                 &tid, 0, 0, ThreadStackSizes{reserve, commit});
    if (thread == INVALID_HANDLE || thread == NULL_HANDLE) {
        m.set_return(nt_status::STATUS_NO_MEMORY);
        return;
    }
    const auto refuse = [&](u32 status) {
        (void)threads->terminate_thread(thread, status);
        (void)handles->close(thread);
        m.set_return(status);
    };
    GuestThread* created = threads->get_thread(tid);
    if (zero_bits != 0 && created != nullptr && created->stack_base != 0 &&
        (created->stack_base >> (32 - zero_bits)) != 0) {
        unimplemented("a stack below the address ZeroBits asks for");
        refuse(nt_status::STATUS_NOT_SUPPORTED);
        return;
    }
    if (descriptor != 0) {
        SecurityStubs* stubs = mgr.file_manager() != nullptr ? mgr.file_manager()->security_stubs() : nullptr;
        const u32 status = stubs != nullptr ? set_descriptor(m, *stubs, thread, descriptor)
                                            : nt_status::STATUS_NOT_SUPPORTED;
        if (status != nt_status::STATUS_SUCCESS) {
            refuse(status);
            return;
        }
    }
    const auto put = [&](GuestAddr at, u64 value) {
        return (m.cpu_is_64bit() ? m.write_u64(at, value)
                                 : m.write_u32(at, static_cast<u32>(value))).is_ok();
    };
    const GuestAddr pointer = m.cpu_is_64bit() ? 8 : 4;
    if ((handle_out != 0 && !put(handle_out, thread)) ||
        (client_id_out != 0 && (!put(client_id_out, ipc::guest_process_id()) ||
                                !put(client_id_out + pointer, tid)))) {
        refuse(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }
    if (!suspended) {
        if (created != nullptr) created->launched = true;
        threads->run_async(tid, start, parameter);
    }
    // Without ThreadHandle nobody can close it: Windows closes it itself.
    if (handle_out == 0) (void)handles->close(thread);
    VITREO_TRACE("[ntdll] RtlCreateUserThread start=0x%llx suspended=%d -> tid=%u\n",
                 static_cast<unsigned long long>(start), suspended, tid);
    m.set_return(nt_status::STATUS_SUCCESS);
}

}  // namespace vitreo::winapi::ntdll
