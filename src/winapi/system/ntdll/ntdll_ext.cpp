/// @file ntdll_ext.cpp
/// @brief ntdll.dll extended function stubs (WIN32-086)

#include "winapi/system/ntdll/nt_system_process_information.hpp"
#include "winapi/system/ntdll/object/object_namespace.hpp"
#include "winapi/system/ntdll/nt_event.hpp"
#include "winapi/system/ntdll/nt_system_basic_info.hpp"
#include <algorithm>
#include <optional>
#include "winapi/kernel32/system/virtual_firmware.hpp"
#include "winapi/kernel32/system/kuser_shared_data.hpp"
#include "winapi/system/ntdll/nt_query_virtual_memory.hpp"
#include "core/pe/os_version.hpp"
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/system/ntdll/ntdll_internal.hpp"
#include "winapi/system/ntdll/ntdll.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/error/nt_status_to_dos.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/object/object_attributes.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/system/ntdll/vm/section_no_change_contract.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/common/host_yield.hpp"
#include "winapi/system/ntdll/nt_timeout.hpp"
#include "winapi/common/write_sha1_debug.hpp"
#include "capsule/vfs/filesystem.hpp"
#include "ipc/hwnd_registry.hpp"
#include "ipc/ipc_gate.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <cwctype>
#include <cstring>
#include <iterator>
#include <vector>
#include <cerrno>
#include <unistd.h>
#include <sys/time.h>

namespace vitreo::winapi::inline ntdll {

void impl_RtlCaptureStackBackTrace(Marshaler& m) {
    const u32 frames_to_skip = static_cast<u32>(m.arg(0));
    const u32 requested = std::min<u32>(static_cast<u32>(m.arg(1)), 0xffffu);
    const GuestAddr back_trace = m.arg_ptr(2);
    const GuestAddr hash_ptr = m.arg_ptr(3);
    auto* cpu = m.cpu();
    u32 captured = 0;
    u32 visited = 0;
    u32 hash = 0;

    auto record = [&](u64 return_address) {
        if (return_address == 0) return false;
        if (visited++ < frames_to_skip) return true;
        if (captured >= requested || back_trace == 0) return false;
        const GuestAddr slot = back_trace +
            static_cast<GuestAddr>(captured) *
                (cpu->is_64bit() ? sizeof(u64) : sizeof(u32));
        auto write = cpu->is_64bit()
            ? m.write_u64(slot, return_address)
            : m.write_u32(slot, static_cast<u32>(return_address));
        if (!write.is_ok()) return false;
        hash += static_cast<u32>(return_address);
        ++captured;
        return captured < requested;
    };

    if (cpu != nullptr && requested != 0 && back_trace != 0) {
        const bool is_64bit = cpu->is_64bit();
        const GuestAddr stack = static_cast<GuestAddr>(cpu->sp());
        const u64 caller = is_64bit
            ? m.read_u64(stack).value_or(0)
            : m.read_u32(stack).value_or(0);
        bool keep_walking = record(caller);
        u64 frame = cpu->gpr.rbp;
        const u64 alignment = is_64bit ? alignof(u64) : alignof(u32);
        while (keep_walking && frame >= 0x10000) {
            const auto previous = m.read_ptr(static_cast<GuestAddr>(frame));
            const auto return_address = m.read_ptr(
                static_cast<GuestAddr>(frame +
                    (is_64bit ? sizeof(u64) : sizeof(u32))));
            if (!previous.is_ok() || !return_address.is_ok()) break;
            keep_walking = record(return_address.value());
            const u64 next = previous.value();
            if (next <= frame || next - frame > 16 * 1024 * 1024 ||
                (next & (alignment - 1)) != 0) {
                break;
            }
            frame = next;
        }
    }
    if (hash_ptr != 0) (void)m.write_u32(hash_ptr, hash);
    VITREO_TRACE(
        "[ntdll] RtlCaptureStackBackTrace skip=%u requested=%u -> %u hash=0x%08x\n",
        frames_to_skip, requested, captured, hash);
    m.set_return(captured);
}


// =============================================================================
// RtlNtStatusToDosError
// =============================================================================

u32 NtdllExtManager::nt_status_to_dos_error(u32 status) const {
    return rtl_nt_status_to_dos_error(status);
}

// =============================================================================
// RtlGetVersion
// =============================================================================

NtdllExtManager::VersionInfo NtdllExtManager::get_version() const {
    return VersionInfo{pe::kOsMajorVersion, pe::kOsMinorVersion, pe::kOsBuildNumber, pe::kOsPlatformId};
}

// =============================================================================
// NtQueryVirtualMemory
// =============================================================================

u32 NtdllExtManager::query_virtual_memory(u64 address, MemoryBasicInfo& info) const {
    // Addresses above 0xFFFF0000 are treated as free,
    // everything else is a committed private region.
    constexpr u64 HIGH_ADDR_THRESHOLD = 0xFFFF0000ULL;

    if (address >= HIGH_ADDR_THRESHOLD) {
        info.base_address = address & ~0xFFFULL;  // page-align
        info.region_size  = 0x1000;
        info.state        = 0x10000;  // MEM_FREE
        info.protect      = 0x01;     // PAGE_NOACCESS
        info.type         = 0;
    } else {
        info.base_address = address & ~0xFFFULL;  // page-align
        info.region_size  = 0x1000;
        info.state        = 0x1000;   // MEM_COMMIT
        info.protect      = 0x04;     // PAGE_READWRITE
        info.type         = 0x20000;  // MEM_PRIVATE
    }

    return nt_status::STATUS_SUCCESS;
}



// =============================================================================
// NtDelayExecution
// =============================================================================

u32 NtdllExtManager::nt_delay_execution(bool alertable, i64 delay_100ns) const {
    // NTSTATUS NtDelayExecution(BOOLEAN Alertable, PLARGE_INTEGER DelayInterval)
    // DelayInterval follows the NT timeout convention (nt_timeout.hpp): a
    // negative interval, or an absolute system time that tracks clock
    // changes. Every status below is nt_alert_wait_probe.expected
    // "-- delay_execution".
    const nt_timeout::Deadline deadline = nt_timeout::Deadline::from_value(delay_100ns);
    SyncManager* sync = m_sync_manager;
    // An alertable delay delivers queued user APCs and returns
    // STATUS_USER_APC, at once when one is already queued
    // (delay_alertable_queued_apc, delay_zero_alertable_queued_apc). A
    // non-alertable delay leaves them queued (delay_nonalertable_queued_apc).
    u64 apc_generation = (alertable && sync != nullptr) ? sync->apc_generation() : 0;
    auto deliver = [&] {
        return alertable && sync != nullptr && sync->try_drain_alertable_apcs();
    };
    if (deliver()) return nt_status::STATUS_USER_APC;

    if (deadline.is_zero()) {
        // A zero delay yields the rest of the quantum: STATUS_SUCCESS when
        // another thread ran, STATUS_NO_YIELD_PERFORMED when none was ready
        // (delay_zero). The host cannot report whether its yield switched;
        // as SwitchToThread does, "another live guest thread exists" stands
        // in for "another thread was ready".
        const u32 self = ThreadManager::get_current_thread_id_static();
        const bool others = m_thread_manager != nullptr &&
                            m_thread_manager->any_live_thread_except(self);
        host_yield_timeslice();
        return others ? nt_status::STATUS_SUCCESS
                      : nt_status::STATUS_NO_YIELD_PERFORMED;
    }

    // An alert-by-thread-id does not end a delay and stays pending for the
    // next NtWaitForAlertByThreadId (delay_alertable_then_alert_by_tid): the
    // two are separate, and nothing here consumes the alert.
    for (;;) {
        const i64 slice_ns = deadline.next_slice_ns();
        if (slice_ns == 0) return nt_status::STATUS_SUCCESS;
        if (alertable && sync != nullptr) {
            // Woken early by note_apc_queued (any thread's APC); deliver ours.
            constexpr u32 kParkCapMs = 3'600'000u;
            const u32 ms = slice_ns < 0
                ? kParkCapMs
                : static_cast<u32>(std::min<u64>(
                      (static_cast<u64>(slice_ns) + 999'999u) / 1'000'000u, kParkCapMs));
            if (sync->alertable_sleep(ms, apc_generation) && deliver()) {
                return nt_status::STATUS_USER_APC;
            }
            continue;
        }
        // Non-alertable: sleep the slice precisely. nanosleep returns early
        // on EINTR (SIGCHLD); NtDelayExecution does not, so the loop resumes.
        constexpr i64 kHourNs = 3'600'000'000'000LL;
        const i64 ns = slice_ns < 0 ? kHourNs : std::min(slice_ns, kHourNs);
        timespec ts{};
        ts.tv_sec = static_cast<time_t>(ns / 1'000'000'000LL);
        ts.tv_nsec = static_cast<long>(ns % 1'000'000'000LL);
        (void)::nanosleep(&ts, nullptr);
    }
}

u32 NtdllExtManager::nt_wait_for_single_object(
    Handle handle, bool alertable, const nt_timeout::Deadline& deadline) const {
    // NTSTATUS NtWaitForSingleObject(HANDLE Handle, BOOLEAN Alertable,
    //                                PLARGE_INTEGER Timeout)
    // Every status below is nt_wait_single_probe.expected (x64 and WoW64
    // agree). SyncManager does the wait itself: it acquires what a wait
    // acquires (an auto-reset event, a semaphore count, mutex ownership)
    // and rejects a handle without SYNCHRONIZE access.
    SyncManager* sync = m_sync_manager;
    if (sync == nullptr) return nt_status::STATUS_INVALID_HANDLE;

    // An alertable wait runs a queued user APC and returns STATUS_USER_APC,
    // even when the object is already signaled ("alertable, apc queued,
    // signaled"); a non-alertable wait leaves the APC queued.
    if (alertable && sync->try_drain_alertable_apcs()) {
        return nt_status::STATUS_USER_APC;
    }
    // A native service leaves the thread's last error alone, and SyncManager
    // reports why a wait failed through it.
    const u32 caller_error = get_last_error();
    const u64 apc_object =
        alertable ? sync->apc_wait_object_for_current_thread() : 0;
    for (;;) {
        // A zero or past time-out still tests the object once ("auto
        // signaled, zero timeout" acquires it). An absolute time-out parks
        // in slices so a clock change is noticed (nt_timeout.hpp).
        const u32 slice_ms = deadline.next_slice_ms();
        const u32 result =
            alertable
                ? sync->wait_for_multiple_objects(1, &handle, false, slice_ms,
                                                  apc_object)
                : sync->wait_for_single_object(handle, slice_ms);
        if (result == WAIT_OBJECT_0 + 1 && alertable) {
            if (sync->try_drain_alertable_apcs()) {
                set_last_error(caller_error);
                return nt_status::STATUS_USER_APC;
            }
            continue;
        }
        if (result == WAIT_TIMEOUT && !deadline.expired()) continue;
        const u32 failure = get_last_error();
        set_last_error(caller_error);
        switch (result) {
        case WAIT_OBJECT_0:
            return nt_status::STATUS_SUCCESS;
        case WAIT_ABANDONED:
            return nt_status::STATUS_ABANDONED_WAIT_0;
        case WAIT_TIMEOUT:
            return nt_status::STATUS_TIMEOUT;
        default:
            break;
        }
        // An invalid or NULL handle is STATUS_INVALID_HANDLE; one opened
        // without SYNCHRONIZE is STATUS_ACCESS_DENIED.
        if (failure == error_codes::ERROR_ACCESS_DENIED) {
            return nt_status::STATUS_ACCESS_DENIED;
        }
        const HandleType type = m_handles != nullptr
                                    ? m_handles->get_type(handle)
                                    : HandleType::Invalid;
        if (type == HandleType::Invalid) {
            return nt_status::STATUS_INVALID_HANDLE;
        }
        // A live handle SyncManager cannot wait on. Windows waits on a file
        // (signaled while no I/O is in flight: "file handle" is
        // STATUS_SUCCESS) and refuses a key or section opened without
        // SYNCHRONIZE (STATUS_ACCESS_DENIED); SyncManager models neither.
        static std::atomic<u32> reported_types{0};
        const u32 bit = 1u << (static_cast<u32>(type) & 31u);
        if ((reported_types.fetch_or(bit) & bit) == 0) {
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED ntdll!NtWaitForSingleObject: "
                         "%s handle\n",
                         handle_type_to_string(type));
        }
        return nt_status::STATUS_NOT_IMPLEMENTED;
    }
}

// =============================================================================
// SetEndOfFile (via NtSetInformationFile semantics)
// =============================================================================

u32 NtdllExtManager::nt_set_end_of_file(Handle handle) {
    if (!has_file_support()) {
        return nt_status::STATUS_NOT_IMPLEMENTED;
    }

    auto type = m_handles->get_type(handle);
    if (type == HandleType::Invalid) {
        return nt_status::STATUS_INVALID_HANDLE;
    }

    const auto mapped_handle = vfs_handle_for(handle);
    if (!mapped_handle.has_value()) {
        return nt_status::STATUS_INVALID_HANDLE;
    }
    const capsule::FileHandle vfs_handle = *mapped_handle;

    // Get current file pointer position
    auto pos_result = m_vfs->seek(vfs_handle, 0, capsule::SeekOrigin::Current);
    if (pos_result.is_err()) {
        return nt_status::STATUS_ACCESS_DENIED;
    }

    u64 current_pos = pos_result.value();

    // Truncate/extend to current position
    auto trunc_result = m_vfs->truncate(vfs_handle, current_pos);
    if (trunc_result.is_err()) {
        return nt_status::STATUS_ACCESS_DENIED;
    }

    VITREO_TRACE("[ntdll] SetEndOfFile: handle=0x%x -> size=%llu\n",
                handle, static_cast<unsigned long long>(current_pos));
    return nt_status::STATUS_SUCCESS;
}



// =============================================================================
// Rtl Memory Operations
// =============================================================================

void NtdllExtManager::rtl_copy_memory(void* dst, const void* src, usize length) {
    std::memcpy(dst, src, length);
}

void NtdllExtManager::rtl_zero_memory(void* dst, usize length) {
    std::memset(dst, 0, length);
}

void NtdllExtManager::rtl_move_memory(void* dst, const void* src, usize length) {
    std::memmove(dst, src, length);
}

void NtdllExtManager::rtl_fill_memory(void* dst, usize length, u8 fill) {
    std::memset(dst, fill, length);
}

// =============================================================================
// Thunk Implementations
// =============================================================================

void ntdll::impl_RtlNtStatusToDosError(Marshaler& m, NtdllExtManager& mgr) {
    const u32 status = static_cast<u32>(m.arg(0));

    const u32 dos_error = mgr.nt_status_to_dos_error(status);
    // Every status, success included, becomes the thread's
    // TEB.LastStatusValue (RtlGetLastNtStatus); LastErrorValue is untouched
    // and the NoTeb variant stores nothing (rtl_string_status_probe).
    if (const GuestAddr teb = current_teb(m); teb != 0) {
        (void)m.write_u32(teb + teb_last_status_offset(m), status);
    }
    m.set_return(static_cast<u64>(dos_error));
}

void ntdll::impl_RtlGetVersion(Marshaler& m, NtdllExtManager& mgr) {
    // NTSTATUS RtlGetVersion(PRTL_OSVERSIONINFOW lpVersionInformation)
    const GuestAddr buf_addr = m.arg_ptr(0);

    if (buf_addr == 0) {
        m.set_return(static_cast<u64>(nt_status::STATUS_INVALID_PARAMETER));
        return;
    }

    auto ver = mgr.get_version();
    (void)m.write_u32(buf_addr + 4,  ver.major);
    (void)m.write_u32(buf_addr + 8,  ver.minor);
    (void)m.write_u32(buf_addr + 12, ver.build);
    (void)m.write_u32(buf_addr + 16, ver.platform_id);

    // szCSDVersion -- 128 wchars (256 bytes) at offset +20.
    // Write empty service-pack string (just a null terminator).
    (void)m.write_u16(buf_addr + 20, 0);

    // Learn RtlGetVersion: an RTL_OSVERSIONINFOEXW (dwOSVersionInfoSize 284)
    // also receives wServicePackMajor/Minor (+276/+278), wSuiteMask (+280)
    // and wProductType (+282) (verify_version_info_probe: real_sp=0.0
    // real_suite=0x100 real_product=1).
    constexpr u32 kRtlOsVersionInfoExWSize = 284;
    if (m.read_u32(buf_addr).value_or(0) == kRtlOsVersionInfoExWSize) {
        (void)m.write_u16(buf_addr + 276, pe::kOsServicePackMajor);
        (void)m.write_u16(buf_addr + 278, pe::kOsServicePackMinor);
        (void)m.write_u16(buf_addr + 280, pe::kOsSuiteMask);
        (void)m.write_u8(buf_addr + 282, pe::kOsProductType);
        (void)m.write_u8(buf_addr + 283, 0);
    }

    m.set_return(static_cast<u64>(nt_status::STATUS_SUCCESS));
}

void ntdll::impl_RtlQueryElevationFlags(Marshaler& m) {
    // NTSTATUS RtlQueryElevationFlags(PRTL_ELEVATION_FLAGS Flags)
    //
    // This is system UAC-policy state, not the current process's elevated
    // token state. Bit 0 means elevation is enabled; bits 1 and 2 describe
    // legacy virtualization and automatic installer detection respectively.
    // Vitreo provides an explicit manifest/runas elevation broker, but does
    // not currently model Windows VirtualStore or heuristic installer
    // detection, so only the first capability is advertised.
    const GuestAddr flags = m.arg_ptr(0);
    if (flags == 0 || m.write_u32(flags, kElevationFlagsEnabled).is_err()) {
        m.set_return(static_cast<u64>(nt_status::STATUS_INVALID_PARAMETER));
        return;
    }
    VITREO_TRACE("[ntdll] RtlQueryElevationFlags -> ELEVATION_ENABLED\n");
    m.set_return(static_cast<u64>(nt_status::STATUS_SUCCESS));
}

void ntdll::impl_NtQueryVirtualMemory(Marshaler& m, NtdllExtManager& mgr) {
    (void)mgr;
    query_virtual_memory(m, query_virtual_memory_host());
}

namespace {

// --- SystemBasicInformation (class 0), SystemProcessorInformation (1) ---
// Layouts: winternl.h (SYSTEM_BASIC_INFORMATION is 64 bytes on x64 and 44
// on x86; SYSTEM_PROCESSOR_INFORMATION is 12). Measured
// (tools/oracle_probe/nt_system_basic_info_probe, x64 and WoW64):
//  * class 0 takes exactly its size: any other Length is
//    STATUS_INFO_LENGTH_MISMATCH; class 1 takes its size or more;
//  * ReturnLength is the size on success and on a length mismatch;
//  * a NULL buffer of a valid length is STATUS_ACCESS_VIOLATION;
//  * every field is what GetSystemInfo reports to this process;
//    NumberOfPhysicalPages is KUSER_SHARED_DATA's; the lowest physical
//    page is 1; TimerResolution is the 15.625 ms clock tick;
//    MaximumProcessors is the processor count;
//  * class 0 writes no padding: bytes 28..31 and 57..63 on x64, 41..43
//    on x86, keep what the caller had there
//    (system_basic_information_probe, two Windows 11 machines).
// ProcessorFeatureBits (the kernel's KF_* mask) is not modelled and
// stays zero.
[[gnu::always_inline]] inline void
query_system_basic_or_processor_information(Marshaler& m, u32 info_class, GuestAddr buf_addr,
        u32 buf_len, GuestAddr ret_len_addr) {
    const bool is64 = m.cpu_is_64bit();
    const u32 size = info_class == 1 ? 12u : (is64 ? 64u : 44u);
    const bool length_ok = info_class == 1 ? buf_len >= size : buf_len == size;
    if (!length_ok) {
        if (ret_len_addr != 0) (void)m.write_u32(ret_len_addr, size);
        m.set_return(static_cast<u64>(nt_status::STATUS_INFO_LENGTH_MISMATCH));
        return;
    }
    const auto& source = system_basic_facts_source();
    if (buf_addr == 0 || !source) {
        m.set_return(static_cast<u64>(nt_status::STATUS_ACCESS_VIOLATION));
        return;
    }
    const NtSystemBasicFacts facts = source(is64);
    bool ok = true;
    if (info_class == 0) {
        const u32 pages = static_cast<u32>(
            std::min<u64>(facts.physical_pages, 0xFFFFFFFFull));
        ok = ok && m.write_u32(buf_addr + 0, 0).is_ok();            // Reserved
        ok = ok && m.write_u32(buf_addr + 4, 156250).is_ok();       // TimerResolution
        ok = ok && m.write_u32(buf_addr + 8, facts.page_size).is_ok();
        ok = ok && m.write_u32(buf_addr + 12, pages).is_ok();
        ok = ok && m.write_u32(buf_addr + 16, 1).is_ok();           // Lowest page
        ok = ok && m.write_u32(buf_addr + 20, pages).is_ok();       // Highest page
        ok = ok && m.write_u32(buf_addr + 24, facts.allocation_granularity).is_ok();
        if (is64) {
            // 28..31 is alignment padding: Windows leaves it as it was.
            ok = ok && m.write_u64(buf_addr + 32, facts.minimum_user_address).is_ok();
            ok = ok && m.write_u64(buf_addr + 40, facts.maximum_user_address).is_ok();
            ok = ok && m.write_u64(buf_addr + 48, facts.active_processor_mask).is_ok();
            // NumberOfProcessors is a CCHAR; 57..63 (padding) stay as they were.
            ok = ok && m.write_u8(buf_addr + 56,
                                  static_cast<u8>(facts.number_of_processors)).is_ok();
        } else {
            ok = ok && m.write_u32(buf_addr + 28,
                                   static_cast<u32>(facts.minimum_user_address)).is_ok();
            ok = ok && m.write_u32(buf_addr + 32,
                                   static_cast<u32>(facts.maximum_user_address)).is_ok();
            ok = ok && m.write_u32(buf_addr + 36,
                                   static_cast<u32>(facts.active_processor_mask)).is_ok();
            ok = ok && m.write_u8(buf_addr + 40,
                                  static_cast<u8>(facts.number_of_processors)).is_ok();
        }
    } else {
        ok = ok && m.write_u16(buf_addr + 0, facts.processor_architecture).is_ok();
        ok = ok && m.write_u16(buf_addr + 2, facts.processor_level).is_ok();
        ok = ok && m.write_u16(buf_addr + 4, facts.processor_revision).is_ok();
        ok = ok && m.write_u16(buf_addr + 6,
                               static_cast<u16>(facts.number_of_processors)).is_ok();
        ok = ok && m.write_u32(buf_addr + 8, 0).is_ok();
    }
    if (!ok) {
        m.set_return(static_cast<u64>(nt_status::STATUS_ACCESS_VIOLATION));
        return;
    }
    if (ret_len_addr != 0) (void)m.write_u32(ret_len_addr, size);
    m.set_return(static_cast<u64>(nt_status::STATUS_SUCCESS));
}

// --- SystemKernelDebuggerInformation (class 0x23) ---
// SYSTEM_KERNEL_DEBUGGER_INFORMATION { BOOLEAN KernelDebuggerEnabled;
// BOOLEAN KernelDebuggerNotPresent; }. Measured (kuser_fields_probe,
// x64 and x86): ReturnLength is 2 whenever it is given; a Length below 2
// is STATUS_INFO_LENGTH_MISMATCH with nothing written; a NULL buffer is
// STATUS_ACCESS_VIOLATION. No debugger: {FALSE, TRUE}, which is what
// KUSER_SHARED_DATA.KdDebuggerEnabled == 0 says.
[[gnu::always_inline]] inline void
query_system_kernel_debugger_information(Marshaler& m, GuestAddr buf_addr, u32 buf_len,
        GuestAddr ret_len_addr) {
    constexpr u32 kSize = 2;
    if (buf_len < kSize) {
        if (ret_len_addr != 0) (void)m.write_u32(ret_len_addr, kSize);
        m.set_return(static_cast<u64>(nt_status::STATUS_INFO_LENGTH_MISMATCH));
        return;
    }
    if (buf_addr == 0 || m.write_u8(buf_addr, 0).is_err() ||
        m.write_u8(buf_addr + 1, 1).is_err()) {
        m.set_return(static_cast<u64>(nt_status::STATUS_ACCESS_VIOLATION));
        return;
    }
    if (ret_len_addr != 0) (void)m.write_u32(ret_len_addr, kSize);
    m.set_return(static_cast<u64>(nt_status::STATUS_SUCCESS));
}

// --- SystemSecureBootInformation (class 0x91) ---
// SYSTEM_SECUREBOOT_INFORMATION { BOOLEAN SecureBootEnabled;
// BOOLEAN SecureBootCapable; }. Measured (perflib_v2_consumer_probe
// "NtQSI(0x91", x64 and x86, two hosts): the same buffer rules as class
// 0x23 (ReturnLength 2 whenever given, Length below 2 is
// STATUS_INFO_LENGTH_MISMATCH with nothing written, a NULL buffer is
// STATUS_ACCESS_VIOLATION). The values are the host's: an Apple silicon Mac
// always starts through its verified boot chain; an Intel Mac's firmware
// state is not readable from user mode and is reported as not capable.
[[gnu::always_inline]] inline void
query_system_secure_boot_information(Marshaler& m, GuestAddr buf_addr, u32 buf_len,
        GuestAddr ret_len_addr) {
    constexpr u32 kSize = 2;
#if defined(__aarch64__)
    constexpr u8 kSecureBoot = 1;
#else
    constexpr u8 kSecureBoot = 0;
#endif
    if (buf_len < kSize) {
        if (ret_len_addr != 0) (void)m.write_u32(ret_len_addr, kSize);
        m.set_return(static_cast<u64>(nt_status::STATUS_INFO_LENGTH_MISMATCH));
        return;
    }
    if (buf_addr == 0 || m.write_u8(buf_addr, kSecureBoot).is_err() ||
        m.write_u8(buf_addr + 1, kSecureBoot).is_err()) {
        m.set_return(static_cast<u64>(nt_status::STATUS_ACCESS_VIOLATION));
        return;
    }
    if (ret_len_addr != 0) (void)m.write_u32(ret_len_addr, kSize);
    m.set_return(static_cast<u64>(nt_status::STATUS_SUCCESS));
}

// --- SystemFirmwareTableInformation (class 76) ---
// The service behind GetSystemFirmwareTable / EnumSystemFirmwareTables
// (Learn). SYSTEM_FIRMWARE_TABLE_INFORMATION is ProviderSignature,
// Action (0 enumerate, 1 get), TableID, TableBufferLength, TableBuffer[].
// Measured (tools/oracle_probe/nt_firmware_table_probe, x64 = x86):
//  * Length below the 16-byte header is STATUS_INFO_LENGTH_MISMATCH with
//    ReturnLength 16, before the buffer is looked at; a NULL buffer past
//    that is STATUS_ACCESS_VIOLATION;
//  * a provider that does not exist is STATUS_NOT_IMPLEMENTED with
//    ReturnLength 0 and the header untouched;
//  * an Action other than 0 or 1 is STATUS_INVALID_PARAMETER_1 with
//    ReturnLength = Length;
//  * otherwise TableBufferLength becomes the data size and ReturnLength
//    16 + that; a buffer too small for it is STATUS_BUFFER_TOO_SMALL;
//  * 'RSMB' ignores TableID and returns what GetSystemFirmwareTable
//    returns; its enumeration is one table, ID 0.
// Vitreo has no ACPI tables yet, so 'ACPI' is a provider that does not
// exist here, as for GetSystemFirmwareTable.
[[gnu::always_inline]] inline void
query_system_firmware_table_information(Marshaler& m, GuestAddr buf_addr, u32 buf_len,
        GuestAddr ret_len_addr) {
    constexpr u32 kHeader = 16;
    constexpr u32 kRawSmbiosProvider = 0x52534D42;  // 'RSMB'
    constexpr u32 kStatusBufferTooSmall = 0xC0000023;
    constexpr u32 kStatusInvalidParameter1 = 0xC00000EF;
    const auto finish = [&](u32 status, std::optional<u32> return_length) {
        if (ret_len_addr != 0 && return_length) {
            (void)m.write_u32(ret_len_addr, *return_length);
        }
        m.set_return(static_cast<u64>(status));
    };
    if (buf_len < kHeader) {
        finish(nt_status::STATUS_INFO_LENGTH_MISMATCH, kHeader);
        return;
    }
    const auto provider = m.read_u32(buf_addr);
    const auto action = m.read_u32(buf_addr + 4);
    if (buf_addr == 0 || provider.is_err() || action.is_err()) {
        finish(nt_status::STATUS_ACCESS_VIOLATION, std::nullopt);
        return;
    }
    if (provider.value() != kRawSmbiosProvider) {
        finish(nt_status::STATUS_NOT_IMPLEMENTED, 0u);
        return;
    }
    if (action.value() > 1) {
        finish(kStatusInvalidParameter1, buf_len);
        return;
    }
    const auto table = virtual_firmware::smbios_table();
    const u32 data_size = action.value() == 1
        ? static_cast<u32>(virtual_firmware::kRawSmbiosHeaderSize + table.size())
        : 4u;  // one table ID
    if (m.write_u32(buf_addr + 12, data_size).is_err()) {
        finish(nt_status::STATUS_ACCESS_VIOLATION, std::nullopt);
        return;
    }
    if (buf_len - kHeader < data_size) {
        finish(kStatusBufferTooSmall, kHeader + data_size);
        return;
    }
    bool written = true;
    if (action.value() == 1) {
        u8 header[virtual_firmware::kRawSmbiosHeaderSize];
        virtual_firmware::write_raw_smbios_header(header, table.size());
        written = m.memory().write_bytes(buf_addr + kHeader, header, sizeof header).is_ok() &&
                  m.memory().write_bytes(buf_addr + kHeader + sizeof header,
                                         table.data(), table.size()).is_ok();
    } else {
        written = m.write_u32(buf_addr + kHeader, 0).is_ok();
    }
    if (!written) {
        finish(nt_status::STATUS_ACCESS_VIOLATION, std::nullopt);
        return;
    }
    finish(nt_status::STATUS_SUCCESS, kHeader + data_size);
}

// --- SystemModuleInformation (class 11) ---
// RTL_PROCESS_MODULES { ULONG NumberOfModules; RTL_PROCESS_MODULE_INFORMATION
// Modules[]; }, an entry being { HANDLE Section; PVOID MappedBase, ImageBase;
// ULONG ImageSize, Flags; USHORT LoadOrderIndex, InitOrderIndex, LoadCount,
// OffsetToFileName; UCHAR FullPathName[256]; }: 0x128 bytes after an 8-byte
// header on x64, 0x11C after a 4-byte header through WoW64.
// Measured on Windows 11 (tools/oracle_probe/system_module_information_probe
// .expected / .x86.expected):
//  * Low integrity and below: STATUS_ACCESS_DENIED, nothing written.
//  * a Length short of the whole list (0 included, with a NULL buffer):
//    STATUS_INFO_LENGTH_MISMATCH, ReturnLength = the whole size, and
//    NumberOfModules still written when the buffer holds it;
//  * x64: a buffer that is not ULONG-aligned is
//    STATUS_DATATYPE_MISALIGNMENT with ReturnLength untouched; WoW64
//    copies through its own buffer and succeeds;
//  * Medium integrity sees every ImageBase as 0 (kernel addresses are
//    withheld); x64 leaves Section, MappedBase and the bytes after the
//    name's NUL as the caller had them, WoW64 zeroes them.
// Vitreo has no kernel; the list is the kernel, HAL and boot drivers as
// Windows reports them (nt_system_module_table_generated.inc). A High
// integrity caller on Windows would also see real kernel image bases,
// which do not exist here.
[[gnu::always_inline]] inline void
query_system_module_information(Marshaler& m, GuestAddr buf_addr, u32 buf_len,
        GuestAddr ret_len_addr) {
    struct KernelModule {
        u32 image_size;
        u32 flags;
        u16 load_order;
        u16 init_order;
        u16 load_count;
        u16 file_name_offset;
        const char* path;
    };
    static constexpr KernelModule kModules[] = {
#include "nt_system_module_table_generated.inc"
    };
    constexpr u32 kCount = static_cast<u32>(std::size(kModules));
    const bool is64 = m.cpu_is_64bit();
    const u32 header = is64 ? 8u : 4u;
    const u32 entry = is64 ? 0x128u : 0x11Cu;
    const u32 ptr = is64 ? 8u : 4u;
    const u32 total = header + kCount * entry;

    const u32 integrity = caller_integrity_rid();
    if (integrity < 0x2000u) {
        m.set_return(static_cast<u64>(nt_status::STATUS_ACCESS_DENIED));
        return;
    }
    if (integrity >= 0x3000u) {
        static std::atomic<bool> once{false};
        if (!once.exchange(true)) {
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED ntdll!NtQuerySystemInformation: "
                         "SystemModuleInformation kernel image bases for a "
                         "High-integrity caller (reported as 0, the Medium view)\n");
        }
    }
    if (is64 && buf_len != 0 && (buf_addr & 3u) != 0) {
        m.set_return(static_cast<u64>(nt_status::STATUS_DATATYPE_MISALIGNMENT));
        return;
    }
    if (buf_len < total) {
        if (buf_addr != 0 && buf_len >= 4 &&
            m.write_u32(buf_addr, kCount).is_err()) {
            m.set_return(static_cast<u64>(nt_status::STATUS_ACCESS_VIOLATION));
            return;
        }
        if (ret_len_addr != 0) (void)m.write_u32(ret_len_addr, total);
        m.set_return(static_cast<u64>(nt_status::STATUS_INFO_LENGTH_MISMATCH));
        return;
    }
    bool ok = buf_addr != 0 && m.write_u32(buf_addr, kCount).is_ok();
    for (u32 i = 0; ok && i < kCount; ++i) {
        const KernelModule& mod = kModules[i];
        const GuestAddr e = buf_addr + header + i * entry;
        if (!is64) {
            ok = ok && m.write_u32(e + 0, 0).is_ok();  // Section
            ok = ok && m.write_u32(e + 4, 0).is_ok();  // MappedBase
        }
        const GuestAddr f = e + 2 * ptr;               // ImageBase
        ok = ok && (is64 ? m.write_u64(f, 0) : m.write_u32(f, 0)).is_ok();
        ok = ok && m.write_u32(f + ptr, mod.image_size).is_ok();
        ok = ok && m.write_u32(f + ptr + 4, mod.flags).is_ok();
        ok = ok && m.write_u16(f + ptr + 8, mod.load_order).is_ok();
        ok = ok && m.write_u16(f + ptr + 10, mod.init_order).is_ok();
        ok = ok && m.write_u16(f + ptr + 12, mod.load_count).is_ok();
        ok = ok && m.write_u16(f + ptr + 14, mod.file_name_offset).is_ok();
        const GuestAddr name = f + ptr + 16;
        const usize len = std::strlen(mod.path);
        ok = ok && m.memory().write_bytes(
                       name, reinterpret_cast<const u8*>(mod.path), len + 1).is_ok();
        for (usize k = len + 1; ok && !is64 && k < 256; ++k) {
            ok = m.write_u8(name + static_cast<GuestAddr>(k), 0).is_ok();
        }
    }
    if (!ok) {
        m.set_return(static_cast<u64>(nt_status::STATUS_ACCESS_VIOLATION));
        return;
    }
    if (ret_len_addr != 0) (void)m.write_u32(ret_len_addr, total);
    m.set_return(static_cast<u64>(nt_status::STATUS_SUCCESS));
}

// --- Other info classes: delegate to query_system_info ---
// Classes 0 and 1 are handled; others return STATUS_INVALID_INFO_CLASS.
[[gnu::always_inline]] inline void
query_system_information_delegated(Marshaler& m, NtdllExtManager& mgr,
                                   u32 info_class) {
u32 return_len = 0;
const u32 status = mgr.query_system_info(info_class, nullptr, 0, &return_len);
if (status == nt_status::STATUS_INVALID_INFO_CLASS) {
    static std::atomic<u64> reported[4];
    const u64 bit = u64{1} << (info_class & 63u);
    if (info_class < 256 &&
        (reported[info_class >> 6].fetch_or(bit) & bit) == 0) {
        std::fprintf(stderr,
                     "[vitreo] UNIMPLEMENTED ntdll!NtQuerySystemInformation: "
                     "SystemInformationClass %u -> STATUS_INVALID_INFO_CLASS\n",
                     info_class);
    }
}
m.set_return(static_cast<u64>(status));
}

}  // namespace

void ntdll::impl_NtQuerySystemInformation(Marshaler& m, NtdllExtManager& mgr) {
    const u32 info_class = static_cast<u32>(m.arg(0));
    const GuestAddr buf_addr = static_cast<GuestAddr>(m.arg(1));
    const u32 buf_len  = static_cast<u32>(m.arg(2));
    const GuestAddr ret_len_addr = static_cast<GuestAddr>(m.arg(3));

    if (info_class == 5 || info_class == 57 || info_class == 148) {
        query_system_process_list(m, info_class, buf_addr, buf_len, ret_len_addr);
        return;
    }
    if (info_class == 16 || info_class == 64) {
        query_system_handle_list(m, info_class, buf_addr, buf_len, ret_len_addr);
        return;
    }
    if (info_class == 8) {
        query_system_processor_performance(m, buf_addr, buf_len, ret_len_addr);
        return;
    }
    if (info_class == 0 || info_class == 1) {
        query_system_basic_or_processor_information(m, info_class, buf_addr, buf_len,
                                                    ret_len_addr);
        return;
    }
    if (info_class == 0x23) {
        query_system_kernel_debugger_information(m, buf_addr, buf_len, ret_len_addr);
        return;
    }
    if (info_class == 0x91) {
        query_system_secure_boot_information(m, buf_addr, buf_len, ret_len_addr);
        return;
    }
    if (info_class == 76) {
        query_system_firmware_table_information(m, buf_addr, buf_len, ret_len_addr);
        return;
    }
    if (info_class == 11) {
        query_system_module_information(m, buf_addr, buf_len, ret_len_addr);
        return;
    }
    query_system_information_delegated(m, mgr, info_class);
}

void ntdll::impl_NtQuerySection(Marshaler& m, NtdllExtManager& mgr) {
    constexpr u32 SECTION_BASIC_INFORMATION = 0;
    constexpr u32 SECTION_QUERY = 0x00000001;
    constexpr u32 SEC_FILE = 0x00800000;
    constexpr u32 SEC_COMMIT = 0x08000000;

    const Handle section_handle = static_cast<Handle>(m.arg(0));
    const u32 info_class = static_cast<u32>(m.arg(1));
    const GuestAddr info = m.arg_ptr(2);
    const u32 info_length = static_cast<u32>(m.arg(3));
    const GuestAddr return_length = m.arg_ptr(4);
    const u32 required = m.cpu_is_64bit() ? 24u : 16u;

    if (return_length != 0) {
        (void)m.memory().write_u32(return_length, required);
    }
    if (info_class != SECTION_BASIC_INFORMATION) {
        ipc::ipc_log("NtQuerySection h=0x%x class=%u -> INVALID_INFO_CLASS",
                     static_cast<unsigned>(section_handle), info_class);
        m.set_return(nt_status::STATUS_INVALID_INFO_CLASS);
        return;
    }
    if (info == 0 || info_length < required) {
        ipc::ipc_log(
            "NtQuerySection h=0x%x info=0x%llx length=%u required=%u "
            "-> INFO_LENGTH_MISMATCH",
            static_cast<unsigned>(section_handle),
            static_cast<unsigned long long>(info), info_length, required);
        m.set_return(nt_status::STATUS_INFO_LENGTH_MISMATCH);
        return;
    }

    auto* handles = mgr.handle_table();
    auto* section = handles == nullptr
        ? nullptr
        : handles->get_as<FileMappingObject>(section_handle, HandleType::FileMapping);
    if (section == nullptr) {
        ipc::ipc_log("NtQuerySection h=0x%x -> INVALID_HANDLE",
                     static_cast<unsigned>(section_handle));
        m.set_return(nt_status::STATUS_INVALID_HANDLE);
        return;
    }
    const u32 granted_access = handles->get_access(section_handle);
    if (granted_access != HandleAccess::All &&
        (granted_access & SECTION_QUERY) == 0) {
        ipc::ipc_log("NtQuerySection h=0x%x access=0x%x -> ACCESS_DENIED",
                     static_cast<unsigned>(section_handle), granted_access);
        m.set_return(nt_status::STATUS_ACCESS_DENIED);
        return;
    }

    // An image section reports SEC_IMAGE with SEC_FILE
    // (nt_debug_services_probe "known ... attributes=01800000").
    constexpr u32 kSecImageAttribute = 0x01000000u;
    const u32 allocation_attributes =
        (section->file_handle == FILE_MAPPING_INVALID_FILE ? SEC_COMMIT
                                                           : SEC_FILE) |
        (section->sec_image ? kSecImageAttribute : 0u);

    if (m.cpu_is_64bit()) {
        (void)m.memory().write_u64(info, 0);
        (void)m.memory().write_u32(info + 8, allocation_attributes);
        (void)m.memory().write_u32(info + 12, 0);
        (void)m.memory().write_u64(info + 16, section->size);
    } else {
        (void)m.memory().write_u32(info, 0);
        (void)m.memory().write_u32(info + 4, allocation_attributes);
        (void)m.memory().write_u64(info + 8, section->size);
    }
    ipc::ipc_log(
        "NtQuerySection h=0x%x access=0x%x size=%llu attributes=0x%x -> SUCCESS",
        static_cast<unsigned>(section_handle), granted_access,
        static_cast<unsigned long long>(section->size), allocation_attributes);
    m.set_return(nt_status::STATUS_SUCCESS);
}

static bool is_current_process_handle(u64 handle, bool is_64bit) noexcept {
    return handle == (is_64bit ? 0xFFFFFFFFFFFFFFFFULL : 0xFFFFFFFFULL);
}

static u32 map_view_access_for_protection(u32 protection) noexcept {
    constexpr u32 PAGE_READONLY = 0x02;
    constexpr u32 PAGE_READWRITE = 0x04;
    constexpr u32 PAGE_WRITECOPY = 0x08;
    constexpr u32 PAGE_EXECUTE = 0x10;
    constexpr u32 PAGE_EXECUTE_READ = 0x20;
    constexpr u32 PAGE_EXECUTE_READWRITE = 0x40;
    constexpr u32 PAGE_EXECUTE_WRITECOPY = 0x80;
    constexpr u32 FILE_MAP_COPY = 0x00000001;
    constexpr u32 FILE_MAP_WRITE = 0x00000002;
    constexpr u32 FILE_MAP_READ = 0x00000004;
    constexpr u32 FILE_MAP_EXECUTE = 0x00000020;

    switch (protection & 0xFFu) {
        case PAGE_READONLY:
            return FILE_MAP_READ;
        case PAGE_READWRITE:
            return FILE_MAP_WRITE;
        case PAGE_WRITECOPY:
            return FILE_MAP_COPY;
        case PAGE_EXECUTE:
            return FILE_MAP_EXECUTE;
        case PAGE_EXECUTE_READ:
            return FILE_MAP_READ | FILE_MAP_EXECUTE;
        case PAGE_EXECUTE_READWRITE:
            return FILE_MAP_WRITE | FILE_MAP_EXECUTE;
        case PAGE_EXECUTE_WRITECOPY:
            return FILE_MAP_COPY | FILE_MAP_EXECUTE;
        default:
            return 0;
    }
}

static u32 map_view_failure_status() noexcept {
    switch (get_last_error()) {
        case error_codes::ERROR_INVALID_HANDLE:
            return nt_status::STATUS_INVALID_HANDLE;
        case error_codes::ERROR_ACCESS_DENIED:
            return nt_status::STATUS_ACCESS_DENIED;
        case error_codes::ERROR_NOT_ENOUGH_MEMORY:
        case error_codes::ERROR_OUTOFMEMORY:
            return nt_status::STATUS_NO_MEMORY;
        default:
            return nt_status::STATUS_INVALID_PARAMETER;
    }
}

namespace {

struct SectionAttributes {
    ObjectAttributes object;
    ObjectNameHeader name;
};

// WoW64 captures OBJECT_ATTRIBUTES and the name header before the kernel
// service runs. The name data and Attributes mask are checked by the service.
u32 capture_section_attributes(const Marshaler& m, GuestAddr address,
                               SectionAttributes& captured) {
    if (address == 0) return nt_status::STATUS_SUCCESS;
    const ObjectAttributesPolicy policy{.check_alignment = true, .read_security = true};
    const u32 status = read_object_attributes(m, address, policy, captured.object);
    if (status != nt_status::STATUS_SUCCESS) return status;
    for (GuestAddr ptr : {captured.object.security_descriptor, captured.object.security_qos}) {
        if (ptr == 0) continue;
        if (m.cpu_is_64bit() && (ptr & 3u) != 0) {
            return nt_status::STATUS_DATATYPE_MISALIGNMENT;
        }
        if (m.read_u32(ptr).is_err()) return policy.fault_status;
    }
    if (captured.object.object_name == 0) return nt_status::STATUS_SUCCESS;
    return read_object_name_header(m, captured.object.object_name, policy.fault_status,
                                   captured.name);
}

u32 validate_section_attributes(const Marshaler& m, const HandleTable* handles,
                                const SectionAttributes& captured, std::string& key) {
    constexpr u32 kValidAttributes = 0x00011EF2u;
    constexpr u32 kPermanent = 0x10u;
    constexpr u32 kPrivilegeNotHeld = 0xC0000061u;
    constexpr u32 kObjectPathSyntaxBad = 0xC000003Bu;
    if ((captured.object.attributes & ~kValidAttributes) != 0) {
        return nt_status::STATUS_INVALID_PARAMETER;
    }
    if ((captured.object.attributes & kPermanent) != 0) return kPrivilegeNotHeld;
    if (captured.object.root != 0 && captured.object.object_name == 0) {
        return nt_status::STATUS_OBJECT_NAME_INVALID;
    }
    std::u16string name;
    const u32 status = read_object_name(m, captured.name, nt_status::STATUS_ACCESS_VIOLATION,
                                       /*buffer_first=*/false, name);
    if (status != nt_status::STATUS_SUCCESS) return status;
    if (name.empty() && captured.object.root == 0) return nt_status::STATUS_SUCCESS;
    // The name is the section's place in the object namespace
    // (nt_namespace_probe "section in dir"): relative to a directory handle,
    // or absolute.
    std::string absolute;
    if (const u32 st = namespace_absolute_path(handles, captured.object.root, name, absolute);
        st != nt_status::STATUS_SUCCESS) {
        return st;
    }
    if (absolute.empty() || absolute.front() != '\\') return kObjectPathSyntaxBad;
    return nt_object_path_to_win32(absolute, key);
}

}  // namespace

void ntdll::impl_NtCreateSection(Marshaler& m, NtdllExtManager& mgr) {
    // NTSTATUS NtCreateSection(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES,
    //                          PLARGE_INTEGER MaximumSize, ULONG Protect,
    //                          ULONG AllocationAttributes, HANDLE FileHandle)
    // Learn (ZwCreateSection) documents the parameters. The validation order,
    // statuses and granted rights below are measured, x64 and x86, by
    // tools/oracle_probe/nt_create_section_probe:
    //  * AllocationAttributes names exactly one kind: SEC_IMAGE (or
    //    SEC_IMAGE_NO_EXECUTE) alone, or SEC_COMMIT / SEC_RESERVE with their
    //    modifiers. None, SEC_FILE alone, or SEC_IMAGE with another attribute
    //    is STATUS_INVALID_PARAMETER_6.
    //  * SEC_IMAGE_NO_EXECUTE with an execute protection, PAGE_NOACCESS and
    //    unknown protections are STATUS_INVALID_PAGE_PROTECTION.
    //  * SEC_IMAGE without a file is STATUS_INVALID_FILE_FOR_SECTION; a file
    //    without "MZ" is STATUS_INVALID_IMAGE_NOT_MZ; an empty file as a
    //    whole-file section is STATUS_MAPPED_FILE_SIZE_ZERO; a file opened
    //    without the rights the protection needs is STATUS_ACCESS_DENIED.
    //  * the handle is granted DesiredAccess within SECTION_ALL_ACCESS, with
    //    GENERIC_READ = 0x20005, GENERIC_WRITE = 0x20002, GENERIC_EXECUTE =
    //    0x20008 and GENERIC_ALL / MAXIMUM_ALLOWED = SECTION_ALL_ACCESS.
    constexpr u32 SEC_IMAGE = 0x01000000;
    constexpr u32 SEC_IMAGE_NO_EXECUTE = 0x11000000;
    constexpr u32 SEC_COMMIT = 0x08000000;
    constexpr u32 SEC_RESERVE = 0x04000000;
    constexpr u32 SEC_FILE = 0x00800000;
    constexpr u32 SEC_NOCACHE = 0x10000000;
    constexpr u32 SEC_WRITECOMBINE = 0x40000000;
    constexpr u32 SEC_LARGE_PAGES = 0x80000000;
    constexpr u32 PAGE_READONLY = 0x02;
    constexpr u32 PAGE_READWRITE = 0x04;
    constexpr u32 PAGE_WRITECOPY = 0x08;
    constexpr u32 PAGE_EXECUTE = 0x10;
    constexpr u32 PAGE_EXECUTE_READ = 0x20;
    constexpr u32 PAGE_EXECUTE_READWRITE = 0x40;
    constexpr u32 PAGE_EXECUTE_WRITECOPY = 0x80;
    constexpr u32 OBJ_INHERIT = 0x00000002;
    constexpr u32 STATUS_INVALID_PARAMETER_4 = 0xC00000F2u;
    constexpr u32 STATUS_INVALID_PARAMETER_6 = 0xC00000F4u;
    constexpr u32 STATUS_MAPPED_FILE_SIZE_ZERO = 0xC000011Eu;
    constexpr u32 SECTION_ALL_ACCESS = 0x000F001Fu;
    constexpr u32 GENERIC_READ = 0x80000000u;
    constexpr u32 GENERIC_WRITE = 0x40000000u;
    constexpr u32 GENERIC_EXECUTE = 0x20000000u;
    constexpr u32 GENERIC_ALL = 0x10000000u;
    constexpr u32 MAXIMUM_ALLOWED = 0x02000000u;

    const GuestAddr section_handle_out = m.arg_ptr(0);
    const u32 desired_access = static_cast<u32>(m.arg(1));
    const GuestAddr object_attributes = m.arg_ptr(2);
    const GuestAddr maximum_size_ptr = m.arg_ptr(3);
    const u32 protect = static_cast<u32>(m.arg(4));
    const u32 alloc_attributes = static_cast<u32>(m.arg(5));
    const Handle file_handle = static_cast<Handle>(m.arg(6));

    const bool wow64 = !m.cpu_is_64bit();
    SectionAttributes captured;
    if (wow64) {
        const u32 status = capture_section_attributes(m, object_attributes, captured);
        if (status != nt_status::STATUS_SUCCESS) {
            m.set_return(status);
            return;
        }
        // The thunk copies its NULL result back after the native service fails.
        if (section_handle_out == 0 || m.write_ptr(section_handle_out, 0).is_err()) {
            m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
            return;
        }
    }
    auto* file_mapping = mgr.file_mapping_manager();
    if (file_mapping == nullptr) {
        m.set_return(nt_status::STATUS_NOT_SUPPORTED);
        return;
    }

    const bool image = (alloc_attributes & SEC_IMAGE) != 0;
    const bool no_execute = image &&
        (alloc_attributes & SEC_IMAGE_NO_EXECUTE) == SEC_IMAGE_NO_EXECUTE;
    if (image) {
        const u32 kind = no_execute ? SEC_IMAGE_NO_EXECUTE : SEC_IMAGE;
        if ((alloc_attributes & ~kind) != 0) {
            m.set_return(STATUS_INVALID_PARAMETER_6);
            return;
        }
    } else {
        const u32 kinds = alloc_attributes & (SEC_COMMIT | SEC_RESERVE);
        const u32 modifiers = SEC_FILE | SEC_NOCACHE | SEC_WRITECOMBINE |
                              SEC_LARGE_PAGES | SECTION_NO_CHANGE;
        if ((kinds != SEC_COMMIT && kinds != SEC_RESERVE) ||
            (alloc_attributes & ~(SEC_COMMIT | SEC_RESERVE | modifiers)) != 0) {
            m.set_return(STATUS_INVALID_PARAMETER_6);
            return;
        }
    }

    const u32 page = protect & 0xFFu;
    switch (page) {
        case PAGE_READONLY:
        case PAGE_READWRITE:
        case PAGE_WRITECOPY:
        case PAGE_EXECUTE:
        case PAGE_EXECUTE_READ:
        case PAGE_EXECUTE_READWRITE:
        case PAGE_EXECUTE_WRITECOPY:
            break;
        default:
            m.set_return(nt_status::STATUS_INVALID_PAGE_PROTECTION);
            return;
    }
    if (no_execute && page >= PAGE_EXECUTE) {
        m.set_return(nt_status::STATUS_INVALID_PAGE_PROTECTION);
        return;
    }

    if (!wow64 && (section_handle_out == 0 ||
                   !m.memory().guest_can_write(section_handle_out, sizeof(u64)))) {
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }

    const bool file_backed = (file_handle != 0 && file_handle != 0xFFFFFFFFu &&
                              file_handle != static_cast<Handle>(~u64{0}));
    if (!file_backed && image) {
        m.set_return(nt_status::STATUS_INVALID_FILE_FOR_SECTION);
        return;
    }

    u64 max_size = 0;
    if (maximum_size_ptr != 0) {
        if ((maximum_size_ptr & 3u) != 0) {
            m.set_return(nt_status::STATUS_DATATYPE_MISALIGNMENT);
            return;
        }
        const auto size = m.read_u64(maximum_size_ptr);
        if (size.is_err()) {
            m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
            return;
        }
        max_size = size.value();
    }
    if (!file_backed && max_size == 0) {
        m.set_return(STATUS_INVALID_PARAMETER_4);
        return;
    }
    auto* handles = mgr.handle_table();
    if (file_backed && handles != nullptr && handles->get_type(file_handle) != HandleType::File) {
        m.set_return(nt_status::STATUS_INVALID_HANDLE);
        return;
    }
    if (!wow64) {
        const u32 status = capture_section_attributes(m, object_attributes, captured);
        if (status != nt_status::STATUS_SUCCESS) {
            m.set_return(status);
            return;
        }
    }
    std::string section_key;
    const u32 attr_status = validate_section_attributes(m, handles, captured, section_key);
    if (attr_status != nt_status::STATUS_SUCCESS) {
        m.set_return(attr_status);
        return;
    }

    // The native oracle accepts this combination, but its commitment must
    // propagate to every alias while preserving each view's own protection.
    // The current SEC_RESERVE implementation does not provide that contract.
    if ((alloc_attributes & (SEC_RESERVE | SECTION_NO_CHANGE)) ==
        (SEC_RESERVE | SECTION_NO_CHANGE)) {
        static std::atomic_flag reported = ATOMIC_FLAG_INIT;
        if (!reported.test_and_set()) {
            std::fprintf(stderr,
                "[vitreo] UNIMPLEMENTED ntdll!NtCreateSection: "
                "SEC_RESERVE | SEC_NO_CHANGE requires shared commitment "
                "with immutable per-view protection\n");
        }
        m.set_return(nt_status::STATUS_NOT_SUPPORTED);
        return;
    }

    const bool inheritable = (captured.object.attributes & OBJ_INHERIT) != 0;

    FileMappingManager::SectionCreateExtras extras;
    if ((desired_access & (GENERIC_ALL | MAXIMUM_ALLOWED)) != 0) {
        extras.granted_access = SECTION_ALL_ACCESS;
    } else {
        u32 granted = desired_access & SECTION_ALL_ACCESS;
        if ((desired_access & GENERIC_READ) != 0) granted |= 0x00020005u;
        if ((desired_access & GENERIC_WRITE) != 0) granted |= 0x00020002u;
        if ((desired_access & GENERIC_EXECUTE) != 0) granted |= 0x00020008u;
        extras.granted_access = granted;
    }

    // CreateFileMapping's flProtect carries the SEC_* kind; SEC_FILE is
    // implied by a file handle.
    const u32 mapping_protect = protect | (alloc_attributes & ~SEC_FILE);
    const Handle mapping_file =
        file_backed ? file_handle : FILE_MAPPING_INVALID_FILE;
    set_last_error(error_codes::ERROR_SUCCESS);
    Handle section = file_mapping->create_file_mapping(
        mapping_file, mapping_protect, max_size, section_key, inheritable, &extras);
    u32 created_status = nt_status::STATUS_SUCCESS;
    if (section != NULL_HANDLE && !section_key.empty() &&
        get_last_error() == error_codes::ERROR_ALREADY_EXISTS) {
        // A name in use: OBJ_OPENIF opens it (STATUS_OBJECT_NAME_EXISTS),
        // otherwise STATUS_OBJECT_NAME_COLLISION.
        if ((captured.object.attributes & 0x80u /*OBJ_OPENIF*/) == 0) {
            if (handles != nullptr) (void)handles->close(section);
            (void)file_mapping->on_handle_close(section, HandleType::FileMapping);
            m.set_return(0xC0000035u);
            return;
        }
        created_status = 0x40000000u;
    }
    if (section == NULL_HANDLE) {
        const u32 gle = get_last_error();
        u32 status = nt_status::STATUS_INVALID_PARAMETER;
        if (gle == error_codes::ERROR_INVALID_HANDLE) {
            // The name belongs to another object type.
            status = section_key.empty() ? nt_status::STATUS_INVALID_HANDLE
                                         : nt_status::STATUS_OBJECT_TYPE_MISMATCH;
        } else if (gle == error_codes::ERROR_ACCESS_DENIED) {
            status = nt_status::STATUS_ACCESS_DENIED;
        } else if (gle == error_codes::ERROR_FILE_INVALID) {
            status = STATUS_MAPPED_FILE_SIZE_ZERO;
        } else if (gle == error_codes::ERROR_BAD_EXE_FORMAT && extras.image_status != 0) {
            status = extras.image_status;
        } else if (gle == error_codes::ERROR_NOT_ENOUGH_MEMORY) {
            status = nt_status::STATUS_NO_MEMORY;
        }
        m.set_return(status);
        return;
    }

    if (m.write_ptr(section_handle_out, section).is_err()) {
        if (handles != nullptr) (void)handles->close(section);
        (void)file_mapping->on_handle_close(section, HandleType::FileMapping);
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }
    ipc::ipc_log(
        "NtCreateSection file=0x%x protect=0x%x attr=0x%x -> section=0x%x",
        static_cast<unsigned>(file_handle), protect, alloc_attributes,
        static_cast<unsigned>(section));
    m.set_return(created_status);
}

void ntdll::impl_NtMapViewOfSection(Marshaler& m, NtdllExtManager& mgr) {
    constexpr u32 VIEW_SHARE = 1;
    constexpr u32 VIEW_UNMAP = 2;
    constexpr u32 STATUS_NOT_SUPPORTED = 0xC00000BBu;

    const Handle section_handle = static_cast<Handle>(m.arg(0));
    const u64 process_handle = m.arg(1);
    const GuestAddr base_address_ptr = m.arg_ptr(2);
    const u64 zero_bits = m.arg(3);
    const u64 commit_size = m.arg(4);
    const GuestAddr section_offset_ptr = m.arg_ptr(5);
    const GuestAddr view_size_ptr = m.arg_ptr(6);
    const u32 inherit_disposition = static_cast<u32>(m.arg(7));
    const u32 allocation_type = static_cast<u32>(m.arg(8));
    const u32 protection = static_cast<u32>(m.arg(9));

    if (!is_current_process_handle(process_handle, m.cpu_is_64bit())) {
        // Remote section mapping needs ownership of another guest address
        // space, which FileMappingManager does not currently expose.
        m.set_return(STATUS_NOT_SUPPORTED);
        return;
    }
    auto* file_mapping = mgr.file_mapping_manager();
    if (file_mapping == nullptr || base_address_ptr == 0 ||
        view_size_ptr == 0) {
        m.set_return(nt_status::STATUS_INVALID_PARAMETER);
        return;
    }
    if (zero_bits != 0 || commit_size != 0 || allocation_type != 0 ||
        (inherit_disposition != VIEW_SHARE &&
         inherit_disposition != VIEW_UNMAP)) {
        m.set_return(STATUS_NOT_SUPPORTED);
        return;
    }

    auto read_native_size = [&](GuestAddr address, u64& value) {
        if (m.cpu_is_64bit()) {
            auto result = m.read_u64(address);
            if (result.is_err()) return false;
            value = result.value();
            return true;
        }
        auto result = m.read_u32(address);
        if (result.is_err()) return false;
        value = result.value();
        return true;
    };
    auto write_native_size = [&](GuestAddr address, u64 value) {
        return m.cpu_is_64bit()
            ? m.memory().write_u64(address, value).is_ok()
            : m.memory().write_u32(address, static_cast<u32>(value)).is_ok();
    };

    u64 requested_base = 0;
    u64 requested_size = 0;
    if (!read_native_size(base_address_ptr, requested_base) ||
        !read_native_size(view_size_ptr, requested_size)) {
        m.set_return(nt_status::STATUS_INVALID_PARAMETER);
        return;
    }
    // The shared backend currently chooses the guest address. Refuse a fixed
    // address rather than mapping elsewhere and reporting false success.
    if (requested_base != 0) {
        m.set_return(STATUS_NOT_SUPPORTED);
        return;
    }

    u64 section_offset = 0;
    if (section_offset_ptr != 0) {
        auto result = m.read_u64(section_offset_ptr);
        if (result.is_err()) {
            m.set_return(nt_status::STATUS_INVALID_PARAMETER);
            return;
        }
        section_offset = result.value();
    }

    const u32 desired_access = map_view_access_for_protection(protection);
    if (desired_access == 0) {
        m.set_return(nt_status::STATUS_INVALID_PARAMETER);
        return;
    }

    const auto* section = mgr.handle_table() == nullptr
        ? nullptr
        : mgr.handle_table()->get_as<FileMappingObject>(
              section_handle, HandleType::FileMapping);
    // A PAGE_EXECUTE data section has no readable pages: a readable view of
    // it is STATUS_SECTION_PROTECTION (nt_create_section_probe commit_x_rx).
    // An image section's pages take their protections from the image.
    constexpr u32 STATUS_SECTION_PROTECTION = 0xC000004Eu;
    if (section != nullptr && !section->sec_image &&
        (section->protection & 0xFFu) == 0x10u /*PAGE_EXECUTE*/ &&
        (protection & 0xFFu) != 0x10u) {
        m.set_return(STATUS_SECTION_PROTECTION);
        return;
    }

    const GuestAddr base = file_mapping->map_view_of_file(
        section_handle, desired_access, section_offset, requested_size);
    if (base == 0) {
        m.set_return(map_view_failure_status());
        return;
    }
    // ViewSize comes back rounded up to whole pages (nt_create_section_probe
    // commit_ro_rd: a 0x270xxx-byte file maps as 0x271000).
    const u64 unrounded_size = requested_size != 0
        ? requested_size
        : (section != nullptr && section_offset < section->size
               ? section->size - section_offset
               : 0);
    const u64 mapped_size = (unrounded_size + 0xFFFu) & ~u64{0xFFFu};
    if (!write_native_size(base_address_ptr, base) ||
        !write_native_size(view_size_ptr, mapped_size)) {
        (void)file_mapping->unmap_view_of_file(base);
        m.set_return(nt_status::STATUS_INVALID_PARAMETER);
        return;
    }

    VITREO_TRACE(
        "[ntdll] NtMapViewOfSection section=0x%x offset=0x%llx "
        "size=0x%llx protection=0x%x -> base=0x%llx\n",
        static_cast<unsigned>(section_handle),
        static_cast<unsigned long long>(section_offset),
        static_cast<unsigned long long>(mapped_size), protection,
        static_cast<unsigned long long>(base));
    // An image view placed anywhere but its ImageBase succeeds with
    // STATUS_IMAGE_NOT_AT_BASE (Learn ZwMapViewOfSection; measured by
    // nt_create_section_probe: the probe's ntdll copy maps at 0x40000003).
    constexpr u32 STATUS_IMAGE_NOT_AT_BASE = 0x40000003u;
    const bool relocated_image = section != nullptr && section->sec_image &&
                                 section->image_base != base;
    m.set_return(relocated_image ? STATUS_IMAGE_NOT_AT_BASE : nt_status::STATUS_SUCCESS);
}

void ntdll::impl_NtUnmapViewOfSection(Marshaler& m, NtdllExtManager& mgr) {
    constexpr u32 STATUS_NOT_SUPPORTED = 0xC00000BBu;
    const u64 process_handle = m.arg(0);
    const GuestAddr base_address = m.arg_ptr(1);

    if (!is_current_process_handle(process_handle, m.cpu_is_64bit())) {
        m.set_return(STATUS_NOT_SUPPORTED);
        return;
    }
    auto* file_mapping = mgr.file_mapping_manager();
    if (file_mapping == nullptr || base_address == 0) {
        VITREO_TRACE(
            "[ntdll] NtUnmapViewOfSection base=0x%llx -> INVALID_PARAMETER\n",
            static_cast<unsigned long long>(base_address));
        m.set_return(nt_status::STATUS_INVALID_PARAMETER);
        return;
    }
    if (!file_mapping->unmap_view_of_file(base_address)) {
        // Only the failing path used to be silent, which hides exactly the
        // call a packer makes to unmap its own image before remapping a
        // decrypted copy over the same base.
        VITREO_TRACE(
            "[ntdll] NtUnmapViewOfSection base=0x%llx -> FAILED "
            "(no MapViewOfFile view at that base)\n",
            static_cast<unsigned long long>(base_address));
        m.set_return(map_view_failure_status());
        return;
    }

    VITREO_TRACE(
        "[ntdll] NtUnmapViewOfSection base=0x%llx -> STATUS_SUCCESS\n",
        static_cast<unsigned long long>(base_address));
    m.set_return(nt_status::STATUS_SUCCESS);
}

void ntdll::impl_NtClose(Marshaler& m, NtdllExtManager& mgr) {
    const u64 handle = m.arg(0);

    const u32 status = mgr.nt_close(handle);
    m.set_return(static_cast<u64>(status));
}

void ntdll::impl_NtDelayExecution(Marshaler& m, NtdllExtManager& mgr) {
    // BOOLEAN is a UCHAR: only the low byte of the argument slot is it.
    const bool alertable = (static_cast<u8>(m.arg(0)) != 0);
    const GuestAddr delay_ptr = m.arg_ptr(1);
    // A NULL or unreadable DelayInterval is STATUS_ACCESS_VIOLATION, returned
    // rather than raised (delay_null_ptr, delay_bad_ptr).
    if (delay_ptr == 0) {
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }
    const auto delay = m.memory().read_u64(delay_ptr);
    if (!delay.is_ok()) {
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }
    const u32 status = mgr.nt_delay_execution(alertable, static_cast<i64>(delay.value()));
    m.set_return(static_cast<u64>(status));
}

void ntdll::impl_NtWaitForSingleObject(Marshaler& m, NtdllExtManager& mgr) {
    const Handle handle = static_cast<Handle>(m.arg(0));
    // BOOLEAN is a UCHAR: only the low byte of the argument slot is it.
    const bool alertable = (static_cast<u8>(m.arg(1)) != 0);
    // An unreadable Timeout is STATUS_ACCESS_VIOLATION, returned rather than
    // raised ("bad timeout pointer"); NULL waits without a time-out.
    const auto deadline = nt_timeout::read_timeout(m.memory(), m.arg_ptr(2));
    if (!deadline.has_value()) {
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }
    m.set_return(static_cast<u64>(
        mgr.nt_wait_for_single_object(handle, alertable, *deadline)));
}





NtdllExtManager::NtdllExtManager() = default;

} // namespace vitreo::winapi::ntdll

namespace vitreo::winapi::inline ntdll {

namespace {
std::function<NtSystemBasicFacts(bool)>& system_basic_facts_slot() {
    static std::function<NtSystemBasicFacts(bool)> source;
    return source;
}
}  // namespace

std::function<u32()>& caller_integrity_slot() {
    static std::function<u32()> source;
    return source;
}

void set_caller_integrity_source(std::function<u32()> source) {
    caller_integrity_slot() = std::move(source);
}

u32 caller_integrity_rid() {
    const auto& source = caller_integrity_slot();
    return source ? source() : 0x2000u;
}

void set_system_basic_facts_source(std::function<NtSystemBasicFacts(bool)> source) {
    system_basic_facts_slot() = std::move(source);
}

const std::function<NtSystemBasicFacts(bool)>& system_basic_facts_source() {
    return system_basic_facts_slot();
}

}  // namespace vitreo::winapi::ntdll
