/// @file ntdll.cpp
/// @brief ntdll.dll core function stubs (WIN32-038)

#include "winapi/system/ntdll/nt_debug_services.hpp"
#include "vitreo/coarse_filetime.hpp"
#include "vitreo/filetime.hpp"
#include "winapi/system/ntdll/ntdll.hpp"
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "ipc/hwnd_registry.hpp"
#include "ipc/process_handle.hpp"
#include "ipc/ipc_gate.hpp"
#include "winapi/system/ntdll/sync/critical_section.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"

#include <cstring>
#include <limits>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <mach/mach_time.h>
#include <ctime>
#include <unistd.h>
#include <algorithm>
#include <vector>
#include <libproc.h>
#include <mach/mach.h>
#include "ipc/process_registry.hpp"

namespace vitreo::winapi::inline ntdll {

// =============================================================================
// NtdllManager Construction
// =============================================================================

NtdllManager::NtdllManager() = default;

// =============================================================================
// RtlInitUnicodeString
// =============================================================================

NtdllManager::UnicodeString NtdllManager::init_unicode_string(
    const char16_t* source,
    u32 source_addr) const
{
    if (source == nullptr) {
        return UnicodeString{0, 0, 0};
    }

    // Count characters (excluding NUL)
    u32 char_count = 0;
    while (source[char_count] != u'\0') {
        ++char_count;
    }

    // Length in bytes (excluding NUL), MaximumLength includes NUL terminator
    const u16 length     = static_cast<u16>(char_count * sizeof(char16_t));
    const u16 max_length = static_cast<u16>(length + sizeof(char16_t));

    return UnicodeString{length, max_length, source_addr};
}

// =============================================================================
// NtQueryInformationProcess
// =============================================================================

u32 NtdllManager::get_peb_address() const noexcept {
    return SYNTHETIC_PEB;
}

u32 NtdllManager::query_basic_info(u32 buffer_size) const {
    if (buffer_size < PROCESS_BASIC_INFO_SIZE) {
        return nt_status::STATUS_INFO_LENGTH_MISMATCH;
    }
    return nt_status::STATUS_SUCCESS;
}

std::optional<NtdllManager::ProcessIdentity>
NtdllManager::process_identity(u64 process_handle) const {
    if (m_handle_table == nullptr ||
        process_handle == 0 ||
        process_handle > static_cast<u64>(std::numeric_limits<Handle>::max())) {
        return std::nullopt;
    }
    const Handle handle = static_cast<Handle>(process_handle);
    auto* process = m_handle_table->get_as<ipc::ProcessObject>(
        handle, HandleType::Process);
    if (process == nullptr) return std::nullopt;

    constexpr u32 PROCESS_QUERY_INFORMATION = 0x00000400;
    constexpr u32 PROCESS_QUERY_LIMITED_INFORMATION = 0x00001000;
    const u32 access = m_handle_table->get_access(handle);
    if (access != HandleAccess::All &&
        (access & (PROCESS_QUERY_INFORMATION |
                   PROCESS_QUERY_LIMITED_INFORMATION)) == 0) {
        return std::nullopt;
    }

    ipc::GuestProcessMetadata metadata;
    if (!process->guest_metadata(metadata)) return std::nullopt;
    return ProcessIdentity{
        metadata.peb_address,
        ipc::windows_process_id(*process),
        process->parent_client_id.load(),
    };
}

// =============================================================================
// Thunk Implementations
// =============================================================================

void impl_RtlInitUnicodeString(Marshaler& m, NtdllManager&) {
    const GuestAddr dest = m.arg_ptr(0);
    const GuestAddr source = m.arg_ptr(1);
    const GuestAddr buffer_field = dest + (m.cpu_is_64bit() ? 8 : 4);
    const auto fault = [&](GuestAddr address, bool write) {
        if (auto* cpu = m.cpu()) {
            auto& raise = cpu->pending_raise;
            raise.active = true;
            raise.from_helper = false;
            raise.code = nt_status::STATUS_ACCESS_VIOLATION;
            raise.flags = 0;
            raise.num_args = 2;
            raise.args[0] = write ? 1 : 0;
            raise.args[1] = address;
        }
    };

    // Windows initializes the output before accessing the source string.
    if (m.write_u32(dest, 0).is_err()) {
        fault(dest, true);
        return;
    }
    if (m.write_ptr(buffer_field, source).is_err()) {
        fault(buffer_field, true);
        return;
    }
    if (source == 0) return;

    // Windows saturates Length at 0xfffc and MaximumLength at 0xfffe.
    constexpr u16 max_length = std::numeric_limits<u16>::max() - 3;
    u16 length = 0;
    for (GuestAddr cursor = source;; cursor += sizeof(u16)) {
        const auto ch = m.read_u16(cursor);
        if (ch.is_err()) {
            fault(cursor, false);
            return;
        }
        if (ch.value() == 0) break;
        if (length < max_length) length += sizeof(u16);
    }
    const u16 capacity = static_cast<u16>(length + sizeof(u16));
    if (m.write_u16(dest, length).is_err()) {
        fault(dest, true);
    } else if (m.write_u16(dest + sizeof(u16), capacity).is_err()) {
        fault(dest + sizeof(u16), true);
    }
}

namespace {

/// ProcessVmCounters (3) and ProcessTimes (4). Lengths, statuses and
/// ReturnLength handling: tools/oracle_probe/nt_query_process_sizes_probe
/// .expected / .x86.expected. VM_COUNTERS / _EX / _EX2 (ntddk.h) are 0x58 /
/// 0x60 / 0x70 bytes on x64 and 0x2c / 0x30 / 0x40 under WoW64, and only
/// those lengths are accepted; KERNEL_USER_TIMES is 0x20 on both. A wrong
/// length is STATUS_INFO_LENGTH_MISMATCH, an unwritable buffer
/// STATUS_ACCESS_VIOLATION. ReturnLength is otherwise left alone on failure,
/// except where the WoW64 thunk writes it: 0 for ProcessTimes on a length
/// mismatch or a NULL buffer, the length for ProcessVmCounters on a non-NULL
/// unwritable buffer.
void query_process_counters(Marshaler& m, NtdllManager& nm, u64 process_handle,
                            bool current_process, u32 info_class, GuestAddr buf,
                            u32 len, GuestAddr rlen, bool is_64bit) {
    constexpr u32 kMismatch = 0xC0000004u, kAccessViolation = 0xC0000005u;
    const bool times = info_class == 4;
    const u32 ptr = is_64bit ? 8u : 4u;
    const u32 vm_base = is_64bit ? 0x58u : 0x2Cu;
    const u32 vm_ex = is_64bit ? 0x60u : 0x30u;
    const u32 vm_ex2 = is_64bit ? 0x70u : 0x40u;
    const bool size_ok = times ? len == 0x20u : (len == vm_base || len == vm_ex || len == vm_ex2);
    const auto wow_rlen = [&](u32 v) {
        if (!is_64bit && rlen != 0) (void)m.write_u32(rlen, v);
    };
    if (!size_ok) {
        if (times) wow_rlen(0);
        m.set_return(kMismatch);
        return;
    }
    if (buf == 0) {
        if (times) wow_rlen(0);
        m.set_return(kAccessViolation);
        return;
    }

    // The host process the handle names.
    pid_t pid = ::getpid();
    ipc::ProcessObject* tracked = nullptr;
    if (!current_process) {
        if (static_cast<u32>(process_handle) == 0xFFFFFFFEu) {
            m.set_return(0xC0000024u);  // STATUS_OBJECT_TYPE_MISMATCH
            return;
        }
        HandleTable* table = nm.handle_table();
        const Handle h = static_cast<Handle>(process_handle);
        if (table == nullptr || table->get_type(h) != HandleType::Process) {
            m.set_return(table != nullptr && table->get_type(h) != HandleType::Invalid
                             ? 0xC0000024u : nt_status::STATUS_INVALID_HANDLE);
            return;
        }
        tracked = static_cast<ipc::ProcessObject*>(table->get(h, HandleType::Process));
        if (tracked == nullptr) {
            m.set_return(nt_status::STATUS_INVALID_HANDLE);
            return;
        }
        pid = tracked->pid;
    }
    rusage_info_v2 ri{};
    const bool live = pid > 0 &&
        ::proc_pid_rusage(pid, RUSAGE_INFO_V2, reinterpret_cast<rusage_info_t*>(&ri)) == 0;

    std::vector<u8> out(len, 0);
    const auto put = [&](u32 off, u64 v, u32 width) { std::memcpy(out.data() + off, &v, width); };
    if (times) {
        // KERNEL_USER_TIMES { CreateTime, ExitTime, KernelTime, UserTime },
        // the values GetProcessTimes reports ("times ... create_eq=1").
        u64 create = 0, exit_time = 0, kernel = 0, user = 0;
        if (live) {
            create = ipc::host_process_start_filetime(static_cast<u32>(pid)).value_or(0);
            kernel = filetime_from_host_ticks(ri.ri_system_time);
            user = filetime_from_host_ticks(ri.ri_user_time);
        }
        if (tracked != nullptr && (!live || tracked->exited.load(std::memory_order_acquire))) {
            if (!live) {
                create = tracked->creation_filetime.load(std::memory_order_relaxed);
                kernel = tracked->kernel_filetime.load(std::memory_order_relaxed);
                user = tracked->user_filetime.load(std::memory_order_relaxed);
            }
            exit_time = tracked->exit_filetime.load(std::memory_order_relaxed);
        }
        put(0, create, 8); put(8, exit_time, 8); put(16, kernel, 8); put(24, user, 8);
    } else {
        // VM_COUNTERS from the host task: resident size is the working set,
        // the physical footprint the commit charge (as GetProcessMemoryInfo).
        u64 resident = 0, peak_resident = 0, footprint = 0, virt = 0, faults = 0;
        if (live) {
            resident = ri.ri_resident_size;
            footprint = ri.ri_phys_footprint;
            peak_resident = resident;
            faults = ri.ri_pageins;
        }
        if (pid == ::getpid()) {
            mach_task_basic_info_data_t basic{};
            mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
            if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                          reinterpret_cast<task_info_t>(&basic), &count) == KERN_SUCCESS) {
                resident = basic.resident_size;
                peak_resident = std::max<u64>(basic.resident_size_max, resident);
                virt = basic.virtual_size;
            }
            task_events_info_data_t events{};
            count = TASK_EVENTS_INFO_COUNT;
            if (task_info(mach_task_self(), TASK_EVENTS_INFO,
                          reinterpret_cast<task_info_t>(&events), &count) == KERN_SUCCESS) {
                faults = static_cast<u64>(events.faults);
            }
        }
        if (footprint == 0) footprint = resident;
        if (!is_64bit) virt = std::min<u64>(virt, 0xFFFFFFFFu);
        // PeakVirtualSize, VirtualSize, PageFaultCount, then eight SIZE_T:
        // PeakWorkingSetSize, WorkingSetSize, four quota-pool counters,
        // PagefileUsage, PeakPagefileUsage; _EX: PrivateUsage; _EX2:
        // PrivateWorkingSetSize, ULONG64 SharedCommitUsage.
        u32 o = 0;
        put(o, virt, ptr); o += ptr;
        put(o, virt, ptr); o += ptr;
        put(o, faults, 4); o += ptr;
        put(o, peak_resident, ptr); o += ptr;
        put(o, resident, ptr); o += ptr;
        o += 4 * ptr;  // paged / nonpaged pool quotas: no kernel pools
        put(o, footprint, ptr); o += ptr;
        put(o, std::max(footprint, peak_resident), ptr); o += ptr;
        if (len >= vm_ex) { put(o, footprint, ptr); o += ptr; }
        if (len >= vm_ex2) { put(o, resident, ptr); o += ptr; o = (o + 7u) & ~7u; put(o, 0, 8); }
    }
    if (m.memory().write_bytes(buf, out.data(), out.size()).is_err()) {
        if (!times) wow_rlen(len);
        m.set_return(kAccessViolation);
        return;
    }
    if (rlen != 0) (void)m.write_u32(rlen, len);
    m.set_return(nt_status::STATUS_SUCCESS);
}

}  // namespace

void impl_NtQueryInformationProcess(Marshaler& m, NtdllManager& nm) {
    // NTSTATUS NtQueryInformationProcess(
    //   HANDLE           ProcessHandle,            // arg 0
    //   PROCESSINFOCLASS ProcessInformationClass,   // arg 1
    //   PVOID            ProcessInformation,        // arg 2
    //   ULONG            ProcessInformationLength,  // arg 3
    //   PULONG           ReturnLength               // arg 4
    // );
    const u64 process_handle = m.arg(0);
    const u32 info_class = static_cast<u32>(m.arg(1));
    const GuestAddr buf_addr = m.arg_ptr(2);
    const u32 buf_len    = static_cast<u32>(m.arg(3));
    const GuestAddr rlen_addr = m.arg_ptr(4);
    const bool is_64bit = m.cpu_is_64bit();
    constexpr u32 STATUS_ACCESS_VIOLATION = 0xC0000005u;

    const auto set_return_length = [&](u32 length) {
        return rlen_addr == 0 || m.write_u32(rlen_addr, length).is_ok();
    };
    const auto process_peb = [&]() -> GuestAddr {
        if (auto* cpu = m.cpu()) {
            const GuestAddr teb =
                is_64bit ? cpu->seg.gs_desc.base : cpu->seg.fs_desc.base;
            if (teb != 0) {
                if (is_64bit) {
                    auto peb = m.read_u64(teb + 0x60);
                    if (peb.is_ok() && peb.value() != 0) return peb.value();
                } else {
                    auto peb = m.read_u32(teb + 0x30);
                    if (peb.is_ok() && peb.value() != 0) return peb.value();
                }
            }
        }
        return nm.get_peb_address();
    };
    const bool current_process =
        process_handle == ~u64{0} ||
        process_handle == static_cast<u64>(static_cast<u32>(-1));

    // ProcessDebugPort, ProcessDebugObjectHandle, ProcessDebugFlags and
    // ProcessDefaultHardErrorMode: nt_debug_services.cpp.
    if (ntdll::query_process_debug_class(m, info_class) ||
        ntdll::query_process_hard_error_mode(m, info_class)) {
        return;
    }
    if (info_class == 3 || info_class == 4) {
        query_process_counters(m, nm, process_handle, current_process, info_class,
                               buf_addr, buf_len, rlen_addr, is_64bit);
        return;
    }
    switch (info_class) {
    case 0: { // ProcessBasicInformation
        // Every status, length and field: nt_debug_services_probe "queryproc
        // basic" (x64 and WoW64). PROCESS_BASIC_INFORMATION is 48 bytes
        // natively and 24 for a 32-bit caller; the one longer length accepted
        // is PROCESS_EXTENDED_BASIC_INFORMATION {SIZE_T Size; BasicInfo;
        // ULONG Flags} (64 / 32 bytes). Any other length is
        // STATUS_INFO_LENGTH_MISMATCH with ReturnLength untouched.
        const u32 ptr = is_64bit ? 8u : 4u;
        const u32 basic_size = is_64bit ? 48u
                                        : NtdllManager::PROCESS_BASIC_INFO_SIZE;
        const u32 extended_size = basic_size + 2u * ptr;
        const bool extended = buf_len == extended_size;
        if (buf_len != basic_size && !extended) {
            m.set_return(nt_status::STATUS_INFO_LENGTH_MISMATCH);
            return;
        }
        if (buf_addr == 0) {
            m.set_return(STATUS_ACCESS_VIOLATION);
            return;
        }

        GuestAddr peb_address = 0;
        u64 process_id = 0;
        u64 parent_process_id = 0;
        if (current_process) {
            peb_address = process_peb();
            process_id = ipc::guest_process_id();
            parent_process_id = nm.current_parent_process_id();
        } else {
            // "queryproc basic thread_handle": an object of another type.
            if (static_cast<u32>(process_handle) == 0xFFFFFFFEu) {
                m.set_return(0xC0000024u);  // STATUS_OBJECT_TYPE_MISMATCH
                return;
            }
            const auto identity = nm.process_identity(process_handle);
            if (!identity.has_value()) {
                ipc::ipc_log(
                    "NtQueryInformationProcess(Basic) handle=0x%llx "
                    "-> STATUS_INVALID_HANDLE (no identity)",
                    static_cast<unsigned long long>(process_handle));
                m.set_return(nt_status::STATUS_INVALID_HANDLE);
                return;
            }
            peb_address = identity->peb_address;
            process_id = identity->process_id;
            parent_process_id = identity->parent_process_id;
            ipc::ipc_log(
                "NtQueryInformationProcess(Basic) handle=0x%llx pid=%llu "
                "peb=0x%llx",
                static_cast<unsigned long long>(process_handle),
                static_cast<unsigned long long>(process_id),
                static_cast<unsigned long long>(peb_address));
        }

        // ExitStatus is STATUS_PENDING while the process runs. AffinityMask
        // is the process affinity (GetProcessAffinityMask's). BasePriority is
        // the priority class' base level (Learn "Scheduling Priorities": 4,
        // 6, 8, 10, 13, 24); the WoW64 thunk does not store it at all, so a
        // 32-bit caller's field keeps what it held ("base_priority=").
        constexpr u32 kStatusPending = 0x00000103u;
        const u64 affinity = ntdll::process_affinity_mask(m);
        i32 base_priority = 8;
        switch (ntdll::process_priority_class()) {
        case 0x00000040u: base_priority = 4; break;
        case 0x00004000u: base_priority = 6; break;
        case 0x00008000u: base_priority = 10; break;
        case 0x00000080u: base_priority = 13; break;
        case 0x00000100u: base_priority = 24; break;
        default: break;
        }
        const GuestAddr basic = buf_addr + (extended ? ptr : 0u);
        bool wrote = true;
        if (extended) wrote = m.write_ptr(buf_addr, extended_size).is_ok();
        if (is_64bit) {
            wrote = wrote &&
                m.write_u32(basic + 0, kStatusPending).is_ok() &&
                m.write_u32(basic + 4, 0).is_ok() &&
                m.write_u64(basic + 8, peb_address).is_ok() &&
                m.write_u64(basic + 16, affinity).is_ok() &&
                m.write_u32(basic + 24, static_cast<u32>(base_priority)).is_ok() &&
                m.write_u32(basic + 28, 0).is_ok() &&
                m.write_u64(basic + 32, process_id).is_ok() &&
                m.write_u64(basic + 40, parent_process_id).is_ok();
        } else {
            wrote = wrote &&
                m.write_u32(basic + 0, kStatusPending).is_ok() &&
                m.write_u32(basic + 4, static_cast<u32>(peb_address)).is_ok() &&
                m.write_u32(basic + 8, static_cast<u32>(affinity)).is_ok() &&
                m.write_u32(basic + 16, static_cast<u32>(process_id)).is_ok() &&
                m.write_u32(basic + 20,
                            static_cast<u32>(parent_process_id)).is_ok();
        }
        // Flags: IsWow64Process (bit 1) for a 32-bit caller, else none
        // ("queryproc basic extended ... flags=").
        if (extended) {
            wrote = wrote &&
                m.write_u32(basic + basic_size, is_64bit ? 0u : 2u).is_ok();
        }
        if (!wrote) {
            m.set_return(STATUS_ACCESS_VIOLATION);
            return;
        }
        if (!set_return_length(buf_len)) {
            m.set_return(STATUS_ACCESS_VIOLATION);
            return;
        }
        m.set_return(nt_status::STATUS_SUCCESS);
        return;
    }
    case 24: { // ProcessSessionInformation: PROCESS_SESSION_INFORMATION
        // { ULONG SessionId }, exactly 4 bytes. Every capsule process runs in
        // the one interactive session ProcessIdToSessionId reports.
        if (buf_len != 4) {
            m.set_return(nt_status::STATUS_INFO_LENGTH_MISMATCH);
            return;
        }
        if (buf_addr == 0 || m.write_u32(buf_addr, 1u).is_err()) {
            m.set_return(STATUS_ACCESS_VIOLATION);
            return;
        }
        if (!set_return_length(4)) {
            m.set_return(STATUS_ACCESS_VIOLATION);
            return;
        }
        m.set_return(nt_status::STATUS_SUCCESS);
        return;
    }
    case 26: { // ProcessWow64Information
        // A 32-bit process on 64-bit Windows is a WoW64 process, and this is
        // its 32-bit PEB; a 64-bit process gets 0. The length is exact and a
        // mismatch leaves ReturnLength alone (nt_debug_services_probe,
        // "queryproc wow64"). Code that issues its own system calls reads
        // this to choose between the native and the WoW64 entry.
        const u32 required = is_64bit ? 8u : 4u;
        if (buf_len != required) {
            m.set_return(nt_status::STATUS_INFO_LENGTH_MISMATCH);
            return;
        }
        const u64 value = is_64bit ? 0 : process_peb();
        if (buf_addr == 0 || m.write_ptr(buf_addr, value).is_err()) {
            m.set_return(STATUS_ACCESS_VIOLATION);
            return;
        }
        if (!set_return_length(required)) {
            m.set_return(STATUS_ACCESS_VIOLATION);
            return;
        }
        m.set_return(nt_status::STATUS_SUCCESS);
        return;
    }
    case 58: { // ProcessHandleTable -- ULONG[] of open handle values
        // A sandbox handle closer queries this for the current process, then
        // closes selected File/Section/ALPC handles. Failure here aborts the
        // child at startup.
        if (!current_process) {
            m.set_return(nt_status::STATUS_INVALID_HANDLE);
            return;
        }
        if (nm.handle_table() == nullptr) {
            m.set_return(nt_status::STATUS_INVALID_HANDLE);
            return;
        }
        const auto handles = nm.handle_table()->snapshot_handles();
        const u32 required =
            static_cast<u32>(handles.size() * sizeof(u32));
        if (!set_return_length(required)) {
            m.set_return(STATUS_ACCESS_VIOLATION);
            return;
        }
        if (buf_len < required) {
            m.set_return(nt_status::STATUS_INFO_LENGTH_MISMATCH);
            return;
        }
        if (buf_addr == 0 && required != 0) {
            m.set_return(STATUS_ACCESS_VIOLATION);
            return;
        }
        for (usize i = 0; i < handles.size(); ++i) {
            if (m.write_u32(buf_addr + i * sizeof(u32), handles[i]).is_err()) {
                m.set_return(STATUS_ACCESS_VIOLATION);
                return;
            }
        }
        m.set_return(nt_status::STATUS_SUCCESS);
        return;
    }
    default:
        m.set_return(static_cast<u64>(nt_status::STATUS_INVALID_INFO_CLASS));
        return;
    }
}

// =============================================================================
// NtQuerySystemInformation
// =============================================================================

void impl_NtQuerySystemInformation(Marshaler& m, NtdllManager& /*nm*/) {
    // NTSTATUS NtQuerySystemInformation(
    //   SYSTEM_INFORMATION_CLASS SystemInformationClass,  // arg 0
    //   PVOID            SystemInformation,               // arg 1
    //   ULONG            SystemInformationLength,         // arg 2
    //   PULONG           ReturnLength                     // arg 3
    // );
    const u32 info_class = static_cast<u32>(m.arg(0));
    const u32 buf_addr   = static_cast<u32>(m.arg(1));
    const u32 buf_len    = static_cast<u32>(m.arg(2));
    const u32 rlen_addr  = static_cast<u32>(m.arg(3));

    VITREO_TRACE("[ntdll] NtQuerySystemInformation(class=%u, buf=0x%x, len=%u)\n",
                 info_class, buf_addr, buf_len);

    switch (info_class) {
    case 0: { // SystemBasicInformation -- 44 bytes (32-bit layout)
        constexpr u32 REQUIRED = 44;
        if (buf_len < REQUIRED) {
            if (rlen_addr != 0) (void)m.write_u32(rlen_addr, REQUIRED);
            m.set_return(static_cast<u64>(nt_status::STATUS_INFO_LENGTH_MISMATCH));
            return;
        }

        // Get total physical memory via sysctl
        u64 total_ram = 0;
        {
            int mib[2] = {CTL_HW, HW_MEMSIZE};
            size_t len = sizeof(total_ram);
            if (sysctl(mib, 2, &total_ram, &len, nullptr, 0) != 0) {
                total_ram = 4ULL * 1024 * 1024 * 1024; // default 4 GB
            }
        }
        u64 num_pages_64 = total_ram / 4096;
        u32 num_pages = (num_pages_64 > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : static_cast<u32>(num_pages_64);

        if (buf_addr != 0) {
            (void)m.write_u32(buf_addr + 0,  0);           // Reserved
            (void)m.write_u32(buf_addr + 4,  156250);      // TimerResolution (100ns units ~15.6ms)
            (void)m.write_u32(buf_addr + 8,  4096);        // PageSize
            (void)m.write_u32(buf_addr + 12, num_pages);   // NumberOfPhysicalPages
            (void)m.write_u32(buf_addr + 16, 1);           // LowestPhysicalPageNumber
            (void)m.write_u32(buf_addr + 20, num_pages);   // HighestPhysicalPageNumber
            (void)m.write_u32(buf_addr + 24, 65536);       // AllocationGranularity
            (void)m.write_u32(buf_addr + 28, 0x00010000);  // MinimumUserModeAddress
            (void)m.write_u32(buf_addr + 32, 0x7FFEFFFF);  // MaximumUserModeAddress
            (void)m.write_u32(buf_addr + 36, 0xFF);        // ActiveProcessorsAffinityMask (8 CPUs)
            (void)m.write_u8(buf_addr + 40,  8);           // NumberOfProcessors
        }
        if (rlen_addr != 0) (void)m.write_u32(rlen_addr, REQUIRED);
        m.set_return(static_cast<u64>(nt_status::STATUS_SUCCESS));
        return;
    }

    case 1: { // SystemProcessorInformation -- 12 bytes
        constexpr u32 REQUIRED = 12;
        if (buf_len < REQUIRED) {
            if (rlen_addr != 0) (void)m.write_u32(rlen_addr, REQUIRED);
            m.set_return(static_cast<u64>(nt_status::STATUS_INFO_LENGTH_MISMATCH));
            return;
        }

        if (buf_addr != 0) {
            (void)m.write_u16(buf_addr + 0, 0);      // ProcessorArchitecture (INTEL)
            (void)m.write_u16(buf_addr + 2, 6);      // ProcessorLevel (P6 family)
            (void)m.write_u16(buf_addr + 4, 0x0F00); // ProcessorRevision
            (void)m.write_u16(buf_addr + 6, 8);      // MaximumProcessors
            (void)m.write_u32(buf_addr + 8, 0);      // ProcessorFeatureBits
        }
        if (rlen_addr != 0) (void)m.write_u32(rlen_addr, REQUIRED);
        m.set_return(static_cast<u64>(nt_status::STATUS_SUCCESS));
        return;
    }

    case 2: { // SystemPerformanceInformation -- complex, stub
        m.set_return(static_cast<u64>(nt_status::STATUS_INFO_LENGTH_MISMATCH));
        return;
    }

    case 3: { // SystemTimeOfDayInformation -- 48 bytes
        constexpr u32 REQUIRED = 48;
        if (buf_len < REQUIRED) {
            if (rlen_addr != 0) (void)m.write_u32(rlen_addr, REQUIRED);
            m.set_return(static_cast<u64>(nt_status::STATUS_INFO_LENGTH_MISMATCH));
            return;
        }

        // Get boot time via sysctl
        u64 boot_filetime = 0;
        {
            struct timeval boottime{};
            int mib[2] = {CTL_KERN, KERN_BOOTTIME};
            size_t len = sizeof(boottime);
            if (sysctl(mib, 2, &boottime, &len, nullptr, 0) == 0) {
                struct timespec boot{};
                boot.tv_sec = boottime.tv_sec;
                boot.tv_nsec = boottime.tv_usec * 1000L;
                boot_filetime = filetime_from_timespec(boot);
            }
        }

        // CurrentTime is KUSER_SHARED_DATA.SystemTime (filetime_tick_probe).
        const u64 current_filetime = filetime_now_tick();

        if (buf_addr != 0) {
            // offset 0: BootTime (u64)
            (void)m.write_u32(buf_addr + 0,  static_cast<u32>(boot_filetime & 0xFFFFFFFF));
            (void)m.write_u32(buf_addr + 4,  static_cast<u32>(boot_filetime >> 32));
            // offset 8: CurrentTime (u64)
            (void)m.write_u32(buf_addr + 8,  static_cast<u32>(current_filetime & 0xFFFFFFFF));
            (void)m.write_u32(buf_addr + 12, static_cast<u32>(current_filetime >> 32));
            // offset 16: TimeZoneBias (u64)
            (void)m.write_u32(buf_addr + 16, 0);
            (void)m.write_u32(buf_addr + 20, 0);
            // offset 24: TimeZoneId (u32)
            (void)m.write_u32(buf_addr + 24, 0);
            // offset 28: Reserved (u32)
            (void)m.write_u32(buf_addr + 28, 0);
            // offset 32: BootTimeBias (u64)
            (void)m.write_u32(buf_addr + 32, 0);
            (void)m.write_u32(buf_addr + 36, 0);
            // offset 40: SleepTimeBias (u64)
            (void)m.write_u32(buf_addr + 40, 0);
            (void)m.write_u32(buf_addr + 44, 0);
        }
        if (rlen_addr != 0) (void)m.write_u32(rlen_addr, REQUIRED);
        m.set_return(static_cast<u64>(nt_status::STATUS_SUCCESS));
        return;
    }

    default:
        VITREO_TRACE("[ntdll] NtQuerySystemInformation: unsupported class %u\n", info_class);
        m.set_return(static_cast<u64>(nt_status::STATUS_NOT_IMPLEMENTED));
        return;
    }
}

// =============================================================================
// Export Factory
// =============================================================================

// Microsoft Learn RtlUTF8ToUnicodeN; malformed-prefix consumption and partial
// surrogate writes are measured by tools/oracle_probe/rtl_utf8_probe.c.
static void rtl_utf8_to_unicode(Marshaler& m) {
#include "rtl_utf8_status.inc"
    const GuestAddr destination = m.arg_ptr(0), actual = m.arg_ptr(2), source = m.arg_ptr(3);
    const u32 capacity = m.arg32(1), length = m.arg32(4);
    if (!source) { m.set_return(invalid_parameter_4); return; }
    if (!destination && !actual) { m.set_return(invalid_parameter); return; }
    u32 position = 0, written = 0, status = success;
    auto emit = [&](u16 unit) {
        if (destination) {
            if (capacity - written < 2) { status = buffer_too_small; return false; }
            if (!m.write_u16(destination + written, unit).is_ok()) {
                status = nt_status::STATUS_ACCESS_VIOLATION;
                return false;
            }
        }
        written += 2;
        return true;
    };
    while (position < length) {
        if (destination && capacity - written < 2) { status = buffer_too_small; break; }
        const auto first = m.read_u8(source + position++);
        if (!first.is_ok()) { status = nt_status::STATUS_ACCESS_VIOLATION; break; }
        const u8 lead = first.value();
        u32 code = lead;
        unsigned following = 0;
        bool valid = true;
        if (lead >= 0xc2 && lead <= 0xdf) { code = lead & 0x1f; following = 1; }
        else if (lead >= 0xe0 && lead <= 0xef) { code = lead & 0x0f; following = 2; }
        else if (lead >= 0xf0 && lead <= 0xf4) { code = lead & 0x07; following = 3; }
        else if (lead >= 0x80) valid = false;
        for (unsigned i = 0; valid && i < following; ++i) {
            if (position == length) { valid = false; break; }
            const auto next = m.read_u8(source + position);
            if (!next.is_ok()) { m.set_return(nt_status::STATUS_ACCESS_VIOLATION); return; }
            const u8 byte = next.value();
            if ((byte & 0xc0) != 0x80) { valid = false; break; }
            ++position;
            // Windows consumes an out-of-range second continuation byte,
            // then replaces the remaining continuation bytes separately.
            if (i == 0 && ((lead == 0xe0 && byte < 0xa0) ||
                           (lead == 0xed && byte >= 0xa0) ||
                           (lead == 0xf0 && byte < 0x90) ||
                           (lead == 0xf4 && byte >= 0x90))) {
                valid = false; break;
            }
            code = (code << 6) | (byte & 0x3f);
        }
        if (!valid) { code = 0xfffd; status = some_not_mapped; }
        if (code > 0xffff) {
            code -= 0x10000;
            if (!emit(static_cast<u16>(0xd800 + (code >> 10)))) break;
            if (!emit(static_cast<u16>(0xdc00 + (code & 0x3ff)))) break;
        } else if (!emit(static_cast<u16>(code))) break;
    }
    if (actual && !m.write_u32(actual, written).is_ok()) status = nt_status::STATUS_ACCESS_VIOLATION;
    m.set_return(status);
}

static void ntdll_KiUserApcDispatcher(Marshaler& m) {
    VITREO_TRACE(
        "[ntdll] KiUserApcDispatcher entered outside APC delivery\n");
    m.set_return(static_cast<u64>(nt_status::STATUS_NOT_IMPLEMENTED));
}

static void ntdll_KiUserExceptionDispatcher(Marshaler& m) {
    VITREO_TRACE(
        "[ntdll] KiUserExceptionDispatcher entered outside exception delivery\n");
    m.set_return(static_cast<u64>(nt_status::STATUS_NOT_IMPLEMENTED));
}

static void ntdll_RtlIsCriticalSectionLockedByThread(Marshaler& m) {
    const auto& layout = m.cpu_is_64bit() ? cs_layout_64 : cs_layout_32;
    const GuestAddr address = m.arg_ptr(0) + layout.off_owning_thread;
    const auto owner = m.read_ptr(address);
    if (!owner.is_ok()) {
        if (auto* cpu = m.cpu()) {
            cpu->pending_raise.active = true;
            cpu->pending_raise.from_helper = false;
            cpu->pending_raise.code = nt_status::STATUS_ACCESS_VIOLATION;
            cpu->pending_raise.flags = 0;
            cpu->pending_raise.num_args = 2;
            cpu->pending_raise.args[0] = 0; // read access
            cpu->pending_raise.args[1] = address;
        }
        return;
    }
    m.set_return(owner.value() == ThreadManager::get_current_thread_id_static());
}

namespace {
constexpr ExportRow<NtdllManager> kNtdllExports[] = {
    // KiUserApcDispatcher is a named ntdll image entry point, even though it
    // is not an application-callable NT routine. The kernel transfers control
    // to it when returning an alertable thread to user mode; Vitreo performs
    // that transfer through ThreadManager's alertable-wait APC path. Publish
    // the image identity so PE export walkers observe the same module
    // contract. A direct call has no documented application ABI, so fail it
    // diagnostically instead of pretending that an APC was dispatched.
    row<NtdllManager, ntdll_KiUserApcDispatcher>("KiUserApcDispatcher", 0, 0),
    // KiUserExceptionDispatcher is the corresponding ntdll user-mode image
    // entry for hardware and software exceptions. Microsoft documents that
    // this entry feeds the normal RtlDispatchException path, with vectored
    // handlers running before the frame-based unwind walk. Vitreo implements
    // those observable semantics in runtime/execution/exception_dispatch;
    // publish the image entry for PE export walkers without duplicating that
    // delivery machinery in an ordinary callable thunk.
    row<NtdllManager, ntdll_KiUserExceptionDispatcher>("KiUserExceptionDispatcher", 0, 0),
    row<NtdllManager, impl_RtlInitUnicodeString>("RtlInitUnicodeString", 1, 8),
    row<NtdllManager, impl_NtQueryInformationProcess>("NtQueryInformationProcess", 2, 20),
    row<NtdllManager, impl_NtQuerySystemInformation>("NtQuerySystemInformation", 5, 16),
    row<NtdllManager, rtl_utf8_to_unicode>("RtlUTF8ToUnicodeN", 0, 20),
    // Windows observations: tools/oracle_probe/rtl_cs_owner_probe.c.
    // Read the guest structure, also used by guest inline lock operations.
    row<NtdllManager, ntdll_RtlIsCriticalSectionLockedByThread>("RtlIsCriticalSectionLockedByThread", 0, 4),
};
}  // namespace

DllExports make_ntdll_exports(NtdllManager& nm) {
    DllExports exports;

    append_rows(exports, kNtdllExports, nm);
    return exports;
}

} // namespace vitreo::winapi::ntdll
