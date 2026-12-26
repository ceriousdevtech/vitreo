// SPDX-License-Identifier: LGPL-2.1-only

/// @file nt_thread_information.cpp
/// @brief NtQueryInformationThread(ThreadBasicInformation).
///
/// Every status, length and field below is from
/// tools/oracle_probe/thread_basic_info_probe{32,64}.expected.

#include "winapi/system/ntdll/nt_thread_information.hpp"

#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/system/ntdll/io/thread_io_pending.hpp"
#include "winapi/system/ntdll/nt_debug_services.hpp"
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/system/ntdll/ntdll_internal.hpp"

namespace vitreo::winapi::inline ntdll {

namespace {

constexpr u32 kSuccess = 0x00000000u;
constexpr u32 kStillActive = 0x00000103u;          // STATUS_PENDING
constexpr u32 kDatatypeMisalignment = 0x80000002u;
constexpr u32 kInfoLengthMismatch = 0xC0000004u;
constexpr u32 kAccessViolation = 0xC0000005u;
constexpr u32 kInvalidHandle = 0xC0000008u;
constexpr u32 kInvalidParameter = 0xC000000Du;
constexpr u32 kAccessDenied = 0xC0000022u;
constexpr u32 kObjectTypeMismatch = 0xC0000024u;

/// The relative base priority: SetThreadPriority's level, with the two
/// saturating levels reported as +/-16 ("priority set=15 base=16").
i32 base_priority(i32 level) noexcept {
    if (level == 15) return 16;
    if (level == -15) return -16;
    return level;
}

/// Learn "Scheduling Priorities": the base priority of a thread from its
/// process priority class and its thread priority level ("priority set=N
/// class=C dynamic=").
i32 scheduling_priority(u32 priority_class, i32 level) noexcept {
    i32 class_base = 8;                                    // NORMAL
    switch (priority_class) {
    case 0x00000040u: class_base = 4; break;               // IDLE
    case 0x00004000u: class_base = 6; break;               // BELOW_NORMAL
    case 0x00008000u: class_base = 10; break;              // ABOVE_NORMAL
    case 0x00000080u: class_base = 13; break;              // HIGH
    case 0x00000100u: class_base = 24; break;              // REALTIME
    default: break;
    }
    const bool realtime = class_base == 24;
    if (level == 15) return realtime ? 31 : 15;            // TIME_CRITICAL
    if (level == -15) return realtime ? 16 : 1;            // IDLE
    return class_base + level;
}

}  // namespace

// NTSTATUS NtQueryInformationThread(HANDLE ThreadHandle,
//     THREADINFOCLASS ThreadInformationClass, PVOID ThreadInformation,
//     ULONG ThreadInformationLength, PULONG ReturnLength)
// THREAD_BASIC_INFORMATION { NTSTATUS ExitStatus; PVOID TebBaseAddress;
//     CLIENT_ID ClientId; KAFFINITY AffinityMask; KPRIORITY Priority;
//     KPRIORITY BasePriority; }: 0x30 bytes native, 0x1C in a 32-bit caller.
void query_thread_basic_information(Marshaler& m, NtdllExtManager& mgr) {
    const Handle handle = static_cast<Handle>(m.arg(0));
    const GuestAddr buffer = m.arg_ptr(2);
    const u32 length = static_cast<u32>(m.arg(3));
    const GuestAddr returned = m.arg_ptr(4);
    const bool is64 = m.cpu_is_64bit();
    const u32 size = is64 ? 0x30u : 0x1Cu;

    // The handle, without touching anything: 0 or the status it fails with.
    ThreadManager::BasicSnapshot thread;
    const auto resolve = [&]() -> u32 {
        auto* threads = mgr.thread_manager();
        auto* handles = mgr.handle_table();
        if (threads == nullptr) return kInvalidHandle;
        if (handles != nullptr && handle != ThreadManager::get_current_thread()) {
            const HandleType type = handles->get_type(handle);
            // "process_handle" / "event_handle": an object of another type,
            // the process pseudo-handle included.
            if (handle == 0xFFFFFFFFu ||
                (type != HandleType::Invalid && type != HandleType::Thread)) {
                return kObjectTypeMismatch;
            }
        }
        const u32 error = threads->basic_snapshot(handle, thread);
        if (error == 0) return kSuccess;
        return error == error_codes::ERROR_ACCESS_DENIED ? kAccessDenied
                                                         : kInvalidHandle;
    };

    u32 handle_status = kSuccess;
    if (is64) {
        // Native order: length, the output probes, then the handle
        // ("len=", "null_buffer", "misaligned1", "bad_return_length",
        // "bad_handle_short"). Nothing is written on any failure.
        if (length != size) {
            m.set_return(kInfoLengthMismatch);
            return;
        }
        if (buffer == 0) {
            m.set_return(kAccessViolation);
            return;
        }
        if ((buffer & 3u) != 0) {
            m.set_return(kDatatypeMisalignment);
            return;
        }
        if (!m.memory().is_range_writable(buffer, size, true) ||
            (returned != 0 &&
             !m.memory().is_range_writable(returned, sizeof(u32), true))) {
            m.set_return(kAccessViolation);
            return;
        }
        handle_status = resolve();
        if (handle_status != kSuccess) {
            m.set_return(handle_status);
            return;
        }
    } else {
        // The WoW64 thunk: a NULL buffer is refused first; it then runs the
        // native query into its own buffer, so a wrong length still reports
        // the size when the query itself works ("len=4 ... return=1c",
        // "bad_handle_short ... return=bbbbbbbb"), the buffer needs no
        // alignment and an unwritable ReturnLength is ignored.
        if (buffer == 0) {
            m.set_return(kInvalidParameter);
            return;
        }
        handle_status = resolve();
        if (length != size) {
            if (handle_status == kSuccess && returned != 0) {
                (void)m.memory().write_u32(returned, size);
            }
            m.set_return(kInfoLengthMismatch);
            return;
        }
        if (handle_status == kAccessDenied) {
            // "other_synchronize_only": Windows reports the size and copies
            // its thunk buffer, which the refused query never filled. That
            // content is not defined; the caller's buffer is left alone.
            if (returned != 0) (void)m.memory().write_u32(returned, size);
            m.set_return(handle_status);
            return;
        }
        if (handle_status != kSuccess) {
            m.set_return(handle_status);
            return;
        }
        if (!m.memory().is_range_writable(buffer, size, false)) {
            m.set_return(kAccessViolation);
            return;
        }
    }

    // TebBaseAddress: the thread's TEB in the caller's own width. A thread
    // that has exited has none; the WoW64 thunk derives the 32-bit TEB from
    // the native one, so it reports 0x2000 there ("other_exited").
    GuestAddr teb = 0;
    if (!thread.terminated) {
        if (auto* modules = mgr.module_manager()) {
            u32 bitness = 0;
            teb = modules->find_thread_teb(thread.thread_id, bitness);
            if (teb != 0 && is64 && bitness == 32) {
                // A 32-bit process on its 64-bit side: TEB32 + 0xF70 holds
                // the thread's 64-bit TEB (core/pe/loader/wow64_side.hpp).
                teb = m.memory().read_u32(teb + 0xF70u).value_or(0);
            }
        }
    } else if (!is64) {
        teb = 0x2000u;
    }

    // ClientId.UniqueProcess: the calling thread's own TEB names the process.
    const GuestAddr self = current_teb(m);
    const u64 process_id = self == 0 ? 0
        : is64 ? m.memory().read_u64(self + 0x40u).value_or(0)
               : m.memory().read_u32(self + 0x20u).value_or(0);

    const u64 process_mask = process_affinity_mask(m);
    const u64 narrowed = thread.affinity & process_mask;
    const u64 affinity = narrowed != 0 ? narrowed : process_mask;

    const auto* processes = mgr.process_manager();
    const u32 priority_class =
        processes != nullptr ? processes->priority_class() : 0x20u;

    const u32 exit_status = thread.terminated ? thread.exit_code : kStillActive;
    const u32 priority =
        static_cast<u32>(scheduling_priority(priority_class, thread.priority));
    const u32 base = static_cast<u32>(base_priority(thread.priority));
    auto& memory = m.memory();
    if (is64) {
        (void)memory.write_u32(buffer + 0x00u, exit_status);
        (void)memory.write_u32(buffer + 0x04u, 0);
        (void)memory.write_u64(buffer + 0x08u, teb);
        (void)memory.write_u64(buffer + 0x10u, process_id);
        (void)memory.write_u64(buffer + 0x18u, thread.thread_id);
        (void)memory.write_u64(buffer + 0x20u, affinity);
        (void)memory.write_u32(buffer + 0x28u, priority);
        (void)memory.write_u32(buffer + 0x2Cu, base);
    } else {
        (void)memory.write_u32(buffer + 0x00u, exit_status);
        (void)memory.write_u32(buffer + 0x04u, static_cast<u32>(teb));
        (void)memory.write_u32(buffer + 0x08u, static_cast<u32>(process_id));
        (void)memory.write_u32(buffer + 0x0Cu, thread.thread_id);
        (void)memory.write_u32(buffer + 0x10u, static_cast<u32>(affinity));
        (void)memory.write_u32(buffer + 0x14u, priority);
        (void)memory.write_u32(buffer + 0x18u, base);
    }
    if (returned != 0) (void)memory.write_u32(returned, size);
    m.set_return(kSuccess);
}

u32 thread_io_pending_status(NtdllExtManager& mgr, u64 raw_handle, bool is_64bit,
                             u32& pending) {
    pending = 0;
    auto* threads = mgr.thread_manager();
    auto* handles = mgr.handle_table();
    if (threads == nullptr) return kInvalidHandle;
    // A HANDLE is pointer-sized: the pseudo-handles are -2 (thread) and -1
    // (process) in the caller's width; anything else above 32 bits is not one
    // of Vitreo's handles.
    if (!is_64bit) raw_handle &= 0xFFFFFFFFull;
    const u64 thread_pseudo = is_64bit ? ~u64{1} : 0xFFFFFFFEull;
    const u64 process_pseudo = is_64bit ? ~u64{0} : 0xFFFFFFFFull;
    const bool current = raw_handle == thread_pseudo;
    if (raw_handle == process_pseudo) return kObjectTypeMismatch;
    if (!current && raw_handle >= 0xFFFFFFFEull) return kInvalidHandle;
    const Handle handle = current ? ThreadManager::get_current_thread()
                                  : static_cast<Handle>(raw_handle);
    if (!current) {
        // "event": an object of another type.
        if (handles != nullptr) {
            const HandleType type = handles->get_type(handle);
            if (type != HandleType::Invalid && type != HandleType::Thread) {
                return kObjectTypeMismatch;
            }
        }
        // Another process's thread: its own process holds the count.
        if (const auto external = threads->external_io_pending(handle)) {
            pending = external->second;
            return external->first;
        }
    }
    // "open-limited": THREAD_QUERY_LIMITED_INFORMATION is not enough.
    const u32 error = threads->thread_handle_error(handle, ThreadManager::THREAD_QUERY_INFORMATION);
    if (error != 0) {
        return error == error_codes::ERROR_ACCESS_DENIED ? kAccessDenied : kInvalidHandle;
    }
    ThreadManager::BasicSnapshot thread;
    if (threads->basic_snapshot(handle, thread) != 0) return kInvalidHandle;
    // An exited thread has none ("pipe-sync-thread-exited").
    pending = !thread.terminated && io_pending_count(thread.thread_id) != 0 ? 1u : 0u;
    return kSuccess;
}

// NTSTATUS NtQueryInformationThread(ThreadHandle, ThreadIsIoPending = 16,
//     PULONG, ULONG, PULONG). Measured, both ABIs identical (the class is not
// thunked by WoW64): the length must be exactly 4 ("nt length=N"), then a
// NULL buffer is STATUS_ACCESS_VIOLATION and a misaligned one
// STATUS_DATATYPE_MISALIGNMENT, then the handle; ReturnLength is optional
// and gets 4. Nothing is written on any failure.
void query_thread_is_io_pending(Marshaler& m, NtdllExtManager& mgr) {
    const u64 handle = m.arg(0);
    const GuestAddr buffer = m.arg_ptr(2);
    const u32 length = static_cast<u32>(m.arg(3));
    const GuestAddr returned = m.arg_ptr(4);
    if (length != sizeof(u32)) {
        m.set_return(kInfoLengthMismatch);
        return;
    }
    if (buffer == 0) {
        m.set_return(kAccessViolation);
        return;
    }
    if ((buffer & 3u) != 0) {
        m.set_return(kDatatypeMisalignment);
        return;
    }
    if (!m.memory().is_range_writable(buffer, sizeof(u32), true) ||
        (returned != 0 && !m.memory().is_range_writable(returned, sizeof(u32), true))) {
        m.set_return(kAccessViolation);
        return;
    }
    u32 pending = 0;
    const u32 status = thread_io_pending_status(mgr, handle, m.cpu_is_64bit(), pending);
    if (status != kSuccess) {
        m.set_return(status);
        return;
    }
    (void)m.memory().write_u32(buffer, pending);
    if (returned != 0) (void)m.memory().write_u32(returned, sizeof(u32));
    m.set_return(kSuccess);
}

// NTSTATUS NtSetInformationThread(HANDLE ThreadHandle,
//     THREADINFOCLASS ThreadInformationClass, PVOID ThreadInformation,
//     ULONG ThreadInformationLength), class 4: a KAFFINITY.
// Every status is nt_debug_services_probe{32,64}.expected "setthread
// affinity".
void set_thread_affinity_information(Marshaler& m, NtdllExtManager& mgr) {
    const Handle handle = static_cast<Handle>(m.arg(0));
    const GuestAddr buffer = m.arg_ptr(2);
    const u32 length = static_cast<u32>(m.arg(3));
    const bool is64 = m.cpu_is_64bit();
    const u32 size = is64 ? 8u : 4u;

    // The WoW64 thunk refuses a NULL buffer before it looks at the length
    // ("setthread class=4 null=c000000d"); the native service checks the
    // length first and wants the KAFFINITY aligned.
    if (!is64 && buffer == 0) {
        m.set_return(kInvalidParameter);
        return;
    }
    if (length != size) {
        m.set_return(kInfoLengthMismatch);
        return;
    }
    if (buffer == 0) {
        m.set_return(kAccessViolation);
        return;
    }
    if (is64 && (buffer & 7u) != 0) {
        m.set_return(kDatatypeMisalignment);
        return;
    }
    const auto read = m.read_ptr(buffer);
    if (read.is_err()) {
        m.set_return(kAccessViolation);
        return;
    }
    // Bits naming no processor of the system are dropped. Natively what is
    // left must lie inside the process mask; the WoW64 thunk keeps the part
    // inside it ("lowest_plus_outside", "outside_process", "partly_inside").
    // An empty result is refused before the handle is looked at
    // ("zero_bad_handle").
    const u64 process_mask = process_affinity_mask(m);
    u64 mask = read.value() & system_affinity_mask(m);
    if (is64) {
        if ((mask & ~process_mask) != 0) mask = 0;
    } else {
        mask &= process_mask;
    }
    if (mask == 0) {
        m.set_return(kInvalidParameter);
        return;
    }
    auto* threads = mgr.thread_manager();
    auto* handles = mgr.handle_table();
    if (threads == nullptr) {
        m.set_return(kInvalidHandle);
        return;
    }
    if (handles != nullptr && handle != ThreadManager::get_current_thread()) {
        const HandleType type = handles->get_type(handle);
        if (handle == 0xFFFFFFFFu ||
            (type != HandleType::Invalid && type != HandleType::Thread)) {
            m.set_return(kObjectTypeMismatch);
            return;
        }
    }
    const u32 error = threads->set_thread_affinity_native(handle, mask);
    m.set_return(error == 0 ? kSuccess
                 : error == error_codes::ERROR_ACCESS_DENIED ? kAccessDenied
                                                             : kInvalidHandle);
}

}  // namespace vitreo::winapi::ntdll
