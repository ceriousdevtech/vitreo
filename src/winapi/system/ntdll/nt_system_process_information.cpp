/// @file nt_system_process_information.cpp
/// @brief NtQuerySystemInformation process (5, 57, 148), handle (16, 64) and
///        per-processor (8) classes over Vitreo's process model.
///
/// Layouts and length rules are measured on Windows 11 with
/// tools/oracle_probe/nt_process_list_probe.c (x64 and WoW64; .expected and
/// .x86.expected): winternl.h declares SYSTEM_PROCESS_INFORMATION and
/// SYSTEM_THREAD_INFORMATION with most fields Reserved, and the probe places
/// every field by correlating its own entry with GetProcessTimes,
/// GetProcessMemoryInfo, GetProcessIoCounters, GetProcessHandleCount and its
/// own threads.
///
///   entry   = header | threads | extension | [user SID (148)] | image name
///   header  = 0x100 bytes x64, 0xB8 x86
///   thread  = 0x50 / 0x40 (class 5), extended 0x88 / 0x60 (57, 148: + stack
///             base/limit, Win32StartAddress, TebBase, 3 reserved pointers)
///   extension (SYSTEM_PROCESS_INFORMATION_EXTENSION, every class on Windows
///             11) = 0x170 / 0xD8: disk counters @0, ContextSwitches @0x28,
///             Flags @0x30, UserSidOffset @0x34 (148: the SID right after
///             the extension), PackageFullNameOffset @0x38, energy values,
///             SharedCommitCharge @0x158 / 0xC4, JobObjectId @0x160 / 0xC8,
///             ProcessSequenceNumber @0x168 / 0xD0.
///   name    = Length bytes + NUL, MaximumLength = (Length + 2) rounded up
///             to 8; class 148 names the image by NT device path.
///   NextEntryOffset = the entry size rounded up to 8; 0 on the last.
///
/// The list: the Idle process (ID 0, no name, created at boot, its kernel
/// time the host's idle time), System (ID 4, created at boot) and every live
/// guest process of the capsule (ipc::list_processes), each in session 1,
/// with the host process's CPU, memory and disk counters (proc_pid_rusage /
/// PROC_PIDTASKINFO) and, for the current process, its handle count and its
/// threads with their own CPU times. Not modelled, reported as 0: Idle's and
/// System's threads (Vitreo has no kernel threads), other processes' thread
/// times and handle counts (only their thread IDs are published), virtual
/// size (Vitreo reserves the whole guest address space up front, so the host
/// number would be meaningless), pool quotas, I/O operation counts, energy
/// values, job IDs, sequence numbers, kernel stacks and TEB bases.

#include "winapi/system/ntdll/nt_system_process_information.hpp"

#include "vitreo/filetime.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nt_object_types.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"

#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline ntdll {
namespace {

constexpr u32 kSessionId = 1;
constexpr u32 kStatusSuccess = 0;
constexpr u32 kStatusInfoLengthMismatch = 0xC0000004u;
constexpr u32 kStatusAccessViolation = 0xC0000005u;

std::mutex g_host_mutex;
NtSystemProcessHost g_host;

NtSystemProcessHost host() {
    std::lock_guard lock(g_host_mutex);
    return g_host;
}

struct Layout {
    bool is64;
    u32 ptr;
    u32 header;
    u32 thread;
    u32 ext_thread;
    u32 extension;
    // header offsets
    u32 name_buffer, base_priority, pid, parent, handles, session, key;
    u32 peak_virtual, virtual_size, faults, peak_ws, ws, quota_peak_paged, quota_paged,
        quota_peak_np, quota_np, pagefile, peak_pagefile, private_pages, io;
    // thread offsets
    u32 t_start, t_pid, t_tid, t_priority, t_base_priority, t_switches, t_state, t_wait;
    // extension offsets
    u32 x_shared_commit, x_job, x_sequence;
};

constexpr Layout kLayout64{true, 8, 0x100, 0x50, 0x88, 0x170,
    0x40, 0x48, 0x50, 0x58, 0x60, 0x64, 0x68,
    0x70, 0x78, 0x80, 0x88, 0x90, 0x98, 0xA0, 0xA8, 0xB0, 0xB8, 0xC0, 0xC8, 0xD0,
    0x20, 0x28, 0x30, 0x38, 0x3C, 0x40, 0x44, 0x48,
    0x158, 0x160, 0x168};
constexpr Layout kLayout32{false, 4, 0xB8, 0x40, 0x60, 0xD8,
    0x3C, 0x40, 0x44, 0x48, 0x4C, 0x50, 0x54,
    0x58, 0x5C, 0x60, 0x64, 0x68, 0x6C, 0x70, 0x74, 0x78, 0x7C, 0x80, 0x84, 0x88,
    0x1C, 0x20, 0x24, 0x28, 0x2C, 0x30, 0x34, 0x38,
    0xC4, 0xC8, 0xD0};

u32 align8(u32 v) { return (v + 7u) & ~7u; }

struct Writer {
    std::vector<u8> bytes;
    void put(usize at, u64 value, usize width) {
        if (bytes.size() < at + width) bytes.resize(at + width, 0);
        for (usize i = 0; i < width; ++i) bytes[at + i] = static_cast<u8>((value >> (8 * i)) & 0xFF);
    }
};

u64 boot_filetime() {
    timeval boot{};
    usize size = sizeof boot;
    int mib[2] = {CTL_KERN, KERN_BOOTTIME};
    if (::sysctl(mib, 2, &boot, &size, nullptr, 0) != 0) return 0;
    return 116444736000000000ull + static_cast<u64>(boot.tv_sec) * 10000000ull +
           static_cast<u64>(boot.tv_usec) * 10ull;
}

u64 host_idle_filetime() {
    host_cpu_load_info_data_t load{};
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
    if (host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO,
                        reinterpret_cast<host_info_t>(&load), &count) != KERN_SUCCESS) {
        return 0;
    }
    const long hz = ::sysconf(_SC_CLK_TCK);
    return static_cast<u64>(load.cpu_ticks[CPU_STATE_IDLE]) * (10000000ull / static_cast<u64>(hz > 0 ? hz : 100));
}

struct HostCounters {
    u64 user = 0, kernel = 0, cycles = 0;
    u64 resident = 0, footprint = 0, peak_footprint = 0;
    u64 disk_read = 0, disk_written = 0;
    u32 faults = 0, context_switches = 0;
};

HostCounters host_counters(u32 host_pid) {
    HostCounters c;
    rusage_info_v4 ri{};
    if (host_pid != 0 &&
        ::proc_pid_rusage(static_cast<int>(host_pid), RUSAGE_INFO_V4,
                          reinterpret_cast<rusage_info_t*>(&ri)) == 0) {
        c.user = filetime_from_host_ticks(ri.ri_user_time);
        c.kernel = filetime_from_host_ticks(ri.ri_system_time);
        c.cycles = ri.ri_cycles;
        c.resident = ri.ri_resident_size;
        c.footprint = ri.ri_phys_footprint;
        c.peak_footprint = std::max(ri.ri_lifetime_max_phys_footprint, ri.ri_phys_footprint);
        c.disk_read = ri.ri_diskio_bytesread;
        c.disk_written = ri.ri_diskio_byteswritten;
    }
    proc_taskinfo ti{};
    if (host_pid != 0 &&
        ::proc_pidinfo(static_cast<int>(host_pid), PROC_PIDTASKINFO, 0, &ti, sizeof ti) ==
            static_cast<int>(sizeof ti)) {
        c.faults = static_cast<u32>(ti.pti_faults);
        c.context_switches = static_cast<u32>(ti.pti_csw);
        if (c.resident == 0) c.resident = ti.pti_resident_size;
    }
    return c;
}

struct ProcessRow {
    u32 pid = 0, parent = 0, host_pid = 0;
    std::u16string name;
    std::string image_path;
    u64 create = 0;
    HostCounters counters;
    u32 handle_count = 0;
    bool current = false;
    i32 base_priority = 8;
    bool idle = false;
    std::vector<NtSystemThread> threads;
    std::vector<u8> sid;
};

/// The Idle process and System run in session 0.
u32 session_of(const ProcessRow& r) { return r.pid <= 4 ? 0 : kSessionId; }

std::u16string to_u16(const std::string& utf8) {
    const std::vector<u16> units = utf8_to_utf16(utf8);
    return std::u16string(units.begin(), units.end());
}

std::vector<ProcessRow> gather(const NtSystemProcessHost& h, bool full_paths) {
    std::vector<ProcessRow> rows;
    const u64 boot = boot_filetime();
    static const std::vector<u8> kSystemSid = {1, 1, 0, 0, 0, 0, 0, 5, 18, 0, 0, 0};  // S-1-5-18
    ProcessRow idle;
    idle.pid = 0;
    idle.create = boot;
    idle.counters.kernel = host_idle_filetime();
    idle.base_priority = 0;
    idle.idle = true;
    idle.sid = kSystemSid;
    rows.push_back(idle);
    ProcessRow system;
    system.pid = 4;
    system.name = u"System";
    system.create = boot;
    system.sid = kSystemSid;
    rows.push_back(system);

    const u32 self = h.current_process_id ? h.current_process_id() : 0;
    std::vector<ipc::PeerThread> peers = h.peer_threads ? h.peer_threads() : std::vector<ipc::PeerThread>{};
    const std::vector<u8> user_sid = h.user_sid ? h.user_sid() : std::vector<u8>{};
    std::vector<ipc::ProcessSnapshotEntry> processes =
        h.processes ? h.processes() : std::vector<ipc::ProcessSnapshotEntry>{};
    std::sort(processes.begin(), processes.end(),
              [](const auto& a, const auto& b) { return a.pid < b.pid; });
    for (const auto& p : processes) {
        if (p.pid == 0 || p.pid == 4) continue;
        ProcessRow row;
        row.pid = p.pid;
        row.parent = p.parent_pid;
        row.host_pid = p.host_pid;
        std::string name = p.image_name;
        if (full_paths && h.nt_device_path && !p.image_path.empty()) {
            const std::string device = h.nt_device_path(p.image_path);
            if (!device.empty()) name = device;
        }
        row.name = to_u16(name);
        row.image_path = p.image_path;
        row.current = p.pid == self;
        row.create = ipc::host_process_start_filetime(p.host_pid).value_or(0);
        row.counters = host_counters(p.host_pid);
        row.sid = user_sid;
        if (p.pid == self) {
            if (h.current_threads) row.threads = h.current_threads();
            if (h.current_handles) row.handle_count = static_cast<u32>(h.current_handles().size());
        } else {
            for (const auto& t : peers) {
                if (t.process_id == p.pid) {
                    NtSystemThread thread;
                    thread.thread_id = t.thread_id;
                    row.threads.push_back(thread);
                }
            }
            if (row.threads.empty() && p.primary_thread_id != 0) {
                NtSystemThread thread;
                thread.thread_id = p.primary_thread_id;
                row.threads.push_back(thread);
            }
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

/// Lay out the whole list for a buffer at @p base.
std::vector<u8> build_list(const Layout& L, u32 info_class, GuestAddr base,
                           const std::vector<ProcessRow>& rows) {
    const bool extended = info_class != 5;
    const u32 thread_size = extended ? L.ext_thread : L.thread;
    Writer w;
    u32 at = 0;
    for (usize index = 0; index < rows.size(); ++index) {
        const ProcessRow& r = rows[index];
        const u32 entry = at;
        const u32 threads_at = entry + L.header;
        const u32 ext_at = threads_at + static_cast<u32>(r.threads.size()) * thread_size;
        u32 tail = ext_at + L.extension;
        u32 sid_offset = 0;
        if (info_class == 148 && !r.sid.empty()) {
            sid_offset = L.extension;
            for (usize i = 0; i < r.sid.size(); ++i) w.put(tail + i, r.sid[i], 1);
            tail = align8(tail + static_cast<u32>(r.sid.size()));
        }
        const u32 name_bytes = static_cast<u32>(r.name.size() * 2);
        const u32 name_max = r.name.empty() ? 0 : align8(name_bytes + 2);
        const u32 name_at = tail;
        for (usize i = 0; i < r.name.size(); ++i) w.put(name_at + i * 2, r.name[i], 2);
        if (name_max) w.put(name_at + name_max - 1, 0, 1);
        const u32 end = align8(name_at + name_max);

        const HostCounters& c = r.counters;
        const u32 next = index + 1 < rows.size() ? end - entry : 0;
        w.put(entry + 0x00, next, 4);
        w.put(entry + 0x04, r.threads.size(), 4);
        w.put(entry + 0x08, 0, 8);                       // WorkingSetPrivateSize (not modelled)
        w.put(entry + 0x14, r.threads.size(), 4);        // NumberOfThreadsHighWatermark
        w.put(entry + 0x18, c.cycles, 8);                // CycleTime
        w.put(entry + 0x20, r.create, 8);
        w.put(entry + 0x28, c.user, 8);
        w.put(entry + 0x30, c.kernel, 8);
        w.put(entry + 0x38, name_bytes, 2);
        w.put(entry + 0x3A, name_max, 2);
        w.put(entry + L.name_buffer, r.name.empty() ? 0 : base + name_at, L.ptr);
        w.put(entry + L.base_priority, static_cast<u32>(r.base_priority), 4);
        w.put(entry + L.pid, r.pid, L.ptr);
        w.put(entry + L.parent, r.parent, L.ptr);
        w.put(entry + L.handles, r.handle_count, 4);
        w.put(entry + L.session, session_of(r), 4);
        w.put(entry + L.key, extended ? r.pid : 0, L.ptr);
        const auto put_size = [&](u32 offset, u64 value) {
            w.put(entry + offset, L.is64 ? value : std::min<u64>(value, 0xFFFFFFFFull), L.ptr);
        };
        w.put(entry + L.faults, c.faults, 4);
        // No peak resident size is kept for another process: the current one.
        put_size(L.peak_ws, c.resident);
        put_size(L.ws, c.resident);
        put_size(L.pagefile, c.footprint);
        put_size(L.peak_pagefile, c.peak_footprint);
        put_size(L.private_pages, c.footprint);
        w.put(entry + L.io + 0x18, c.disk_read, 8);     // ReadTransferCount
        w.put(entry + L.io + 0x20, c.disk_written, 8);  // WriteTransferCount

        for (usize t = 0; t < r.threads.size(); ++t) {
            const NtSystemThread& th = r.threads[t];
            const u32 ta = threads_at + static_cast<u32>(t) * thread_size;
            w.put(ta + 0x00, th.kernel_time, 8);
            w.put(ta + 0x08, th.user_time, 8);
            w.put(ta + 0x10, th.creation_time, 8);
            w.put(ta + L.t_start, th.win32_start_address, L.ptr);
            w.put(ta + L.t_pid, r.pid, L.ptr);
            w.put(ta + L.t_tid, th.thread_id, L.ptr);
            w.put(ta + L.t_priority, static_cast<u32>(th.base_priority), 4);
            w.put(ta + L.t_base_priority, static_cast<u32>(th.base_priority), 4);
            // KTHREAD_STATE Waiting (5) with KWAIT_REASON Suspended (5) for a
            // suspended thread; the run state of the others is not tracked.
            w.put(ta + L.t_state, th.suspended ? 5 : 0, 4);
            w.put(ta + L.t_wait, th.suspended ? 5 : 0, 4);
            if (extended) {
                w.put(ta + L.thread + 2 * L.ptr, th.win32_start_address, L.ptr);  // Win32StartAddress
                w.put(ta + thread_size - 1, 0, 1);
            }
        }
        w.put(ext_at + 0x00, c.disk_read, 8);           // DiskCounters.BytesRead
        w.put(ext_at + 0x08, c.disk_written, 8);        // DiskCounters.BytesWritten
        w.put(ext_at + 0x28, c.context_switches, 8);
        w.put(ext_at + 0x34, sid_offset, 4);
        w.put(ext_at + L.x_shared_commit, 0, L.ptr);
        w.put(ext_at + L.x_job, 0, 4);
        w.put(ext_at + L.x_sequence, 0, 8);
        if (w.bytes.size() < end) w.bytes.resize(end, 0);
        at = end;
    }
    return w.bytes;
}

void finish(Marshaler& m, u32 status, std::optional<u32> return_length, GuestAddr out) {
    if (out != 0 && return_length) (void)m.write_u32(out, *return_length);
    m.set_return(status);
}

}  // namespace

void set_nt_system_process_host(NtSystemProcessHost h) {
    std::lock_guard lock(g_host_mutex);
    g_host = std::move(h);
}

std::vector<NtSystemProcess> list_system_processes() {
    std::vector<NtSystemProcess> out;
    for (const ProcessRow& r : gather(host(), false)) {
        NtSystemProcess p;
        p.process_id = r.pid;
        p.parent_process_id = r.parent;
        p.session_id = session_of(r);
        p.host_pid = r.host_pid;
        p.current = r.current;
        p.image_name = utf16_to_utf8(reinterpret_cast<const u16*>(r.name.data()),
                                     static_cast<int>(r.name.size()));
        p.image_path = r.image_path;
        p.creation_time = r.create;
        p.kernel_time = r.counters.kernel;
        p.user_time = r.counters.user;
        p.thread_count = static_cast<u32>(r.threads.size());
        if (r.current || r.host_pid == 0) p.handle_count = r.handle_count;
        p.base_priority = r.base_priority;
        p.page_faults = r.counters.faults;
        p.working_set = r.counters.resident;
        p.page_file_usage = r.counters.footprint;
        p.peak_page_file_usage = r.counters.peak_footprint;
        out.push_back(std::move(p));
    }
    return out;
}

// Measured length rules (classes 5, 57, 148 alike, x64 = x86): a Length
// short of the whole list (0 included) is STATUS_INFO_LENGTH_MISMATCH with
// ReturnLength = the list's size; a NULL buffer with a Length that would
// hold it is STATUS_ACCESS_VIOLATION with ReturnLength untouched; ReturnLength
// may be NULL; success writes ReturnLength = the size.
void query_system_process_list(Marshaler& m, u32 info_class, GuestAddr buffer, u32 length,
                               GuestAddr return_length) {
    const Layout& L = m.cpu_is_64bit() ? kLayout64 : kLayout32;
    const NtSystemProcessHost h = host();
    const std::vector<ProcessRow> rows = gather(h, info_class == 148);
    const std::vector<u8> list = build_list(L, info_class, buffer, rows);
    const u32 size = static_cast<u32>(list.size());
    if (length < size) {
        finish(m, kStatusInfoLengthMismatch, size, return_length);
        return;
    }
    if (buffer == 0 || m.memory().write_bytes(buffer, list.data(), list.size()).is_err()) {
        finish(m, kStatusAccessViolation, std::nullopt, return_length);
        return;
    }
    finish(m, kStatusSuccess, size, return_length);
}

// SYSTEM_HANDLE_INFORMATION (16): ULONG NumberOfHandles, then (x64 after 4
// bytes of padding) 24-byte / 16-byte entries {USHORT UniqueProcessId,
// USHORT CreatorBackTraceIndex, UCHAR ObjectTypeIndex, UCHAR HandleAttributes,
// USHORT HandleValue, PVOID Object, ULONG GrantedAccess}.
// SYSTEM_HANDLE_INFORMATION_EX (64): ULONG_PTR NumberOfHandles, Reserved,
// then 40-byte / 28-byte entries {PVOID Object, ULONG_PTR UniqueProcessId,
// ULONG_PTR HandleValue, ULONG GrantedAccess, USHORT CreatorBackTraceIndex,
// USHORT ObjectTypeIndex, ULONG HandleAttributes, ULONG Reserved}. Measured.
// Length rules (measured): a Length below header + one entry is
// STATUS_INFO_LENGTH_MISMATCH with ReturnLength = header + one entry; a NULL
// buffer is STATUS_ACCESS_VIOLATION. A Length that holds one entry but not
// the whole list is a length mismatch reporting the whole size.
// Object is the kernel object address, which Vitreo does not have: 0.
// Only the current process's handles are listed; other guest processes do
// not publish their handle tables (reported once).
void query_system_handle_list(Marshaler& m, u32 info_class, GuestAddr buffer, u32 length,
                              GuestAddr return_length) {
    const bool is64 = m.cpu_is_64bit();
    const bool ex = info_class == 64;
    const u32 header = ex ? (is64 ? 16u : 8u) : (is64 ? 8u : 4u);
    const u32 entry = ex ? (is64 ? 40u : 28u) : (is64 ? 24u : 16u);
    const NtSystemProcessHost h = host();
    const u32 self = h.current_process_id ? h.current_process_id() : 0;
    const std::vector<NtSystemHandle> handles =
        h.current_handles ? h.current_handles() : std::vector<NtSystemHandle>{};
    {
        static std::atomic<bool> once{false};
        if (h.processes && h.processes().size() > 1 && !once.exchange(true)) {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ntdll!NtQuerySystemInformation: "
                                 "other guest processes' handles in the system handle list\n");
        }
    }
    const u32 total = header + static_cast<u32>(handles.size()) * entry;
    if (length < header + entry) {
        finish(m, kStatusInfoLengthMismatch, header + entry, return_length);
        return;
    }
    if (buffer == 0) {
        finish(m, kStatusAccessViolation, std::nullopt, return_length);
        return;
    }
    if (length < total) {
        finish(m, kStatusInfoLengthMismatch, total, return_length);
        return;
    }
    Writer w;
    w.put(0, handles.size(), ex ? (is64 ? 8 : 4) : 4);
    w.put(header - 1, 0, 1);
    for (usize i = 0; i < handles.size(); ++i) {
        const NtSystemHandle& hd = handles[i];
        const auto* constants = nt_object_type_constants(hd.type_name);
        const u32 type_index = constants ? (*constants)[26] : 0;
        const u32 e = header + static_cast<u32>(i) * entry;
        if (ex) {
            const u32 p = is64 ? 8 : 4;
            w.put(e + 0, 0, p);                      // Object
            w.put(e + p, self, p);
            w.put(e + 2 * p, hd.value, p);
            w.put(e + 3 * p, hd.granted_access, 4);
            w.put(e + 3 * p + 4, 0, 2);              // CreatorBackTraceIndex
            w.put(e + 3 * p + 6, type_index, 2);
            w.put(e + 3 * p + 8, hd.attributes, 4);
            w.put(e + entry - 1, 0, 1);
        } else {
            w.put(e + 0, self & 0xFFFF, 2);
            w.put(e + 2, 0, 2);
            w.put(e + 4, type_index, 1);
            w.put(e + 5, hd.attributes, 1);
            w.put(e + 6, hd.value & 0xFFFF, 2);
            w.put(e + 8, 0, is64 ? 8 : 4);           // Object
            w.put(e + (is64 ? 16 : 12), hd.granted_access, 4);
            w.put(e + entry - 1, 0, 1);
        }
    }
    if (m.memory().write_bytes(buffer, w.bytes.data(), w.bytes.size()).is_err()) {
        finish(m, kStatusAccessViolation, std::nullopt, return_length);
        return;
    }
    finish(m, kStatusSuccess, total, return_length);
}

// SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION (winternl.h): IdleTime,
// KernelTime (idle included), UserTime, Reserved1[2] (DPC and interrupt
// time), Reserved2 (interrupt count): 0x30 bytes, one per processor.
// Measured: a Length below 0x30 is STATUS_INFO_LENGTH_MISMATCH with
// ReturnLength = processors * 0x30; x64 also refuses a Length that is not a
// multiple of 0x30; otherwise min(Length / 0x30, processors) entries are
// written and ReturnLength is their size. The host has no DPC / interrupt
// accounting: those stay 0.
void query_system_processor_performance(Marshaler& m, GuestAddr buffer, u32 length,
                                        GuestAddr return_length) {
    constexpr u32 kEntry = 0x30;
    const NtSystemProcessHost h = host();
    natural_t host_count = 0;
    processor_info_array_t info = nullptr;
    mach_msg_type_number_t info_count = 0;
    if (host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &host_count, &info,
                            &info_count) != KERN_SUCCESS) {
        host_count = 0;
        info = nullptr;
    }
    const u32 processors = h.processor_count ? h.processor_count() : static_cast<u32>(host_count);
    const u32 total = processors * kEntry;
    const auto release = [&] {
        if (info) {
            (void)vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(info),
                                info_count * sizeof(integer_t));
        }
    };
    if (length < kEntry || (m.cpu_is_64bit() && length % kEntry != 0)) {
        release();
        finish(m, kStatusInfoLengthMismatch, total, return_length);
        return;
    }
    const u32 count = std::min(length / kEntry, processors);
    const long hz = ::sysconf(_SC_CLK_TCK);
    const u64 per_tick = 10000000ull / static_cast<u64>(hz > 0 ? hz : 100);
    Writer w;
    for (u32 i = 0; i < count; ++i) {
        u64 idle = 0, system = 0, user = 0;
        if (info && i < host_count) {
            const auto* cpu = reinterpret_cast<const processor_cpu_load_info_data_t*>(info) + i;
            idle = static_cast<u64>(cpu->cpu_ticks[CPU_STATE_IDLE]) * per_tick;
            system = static_cast<u64>(cpu->cpu_ticks[CPU_STATE_SYSTEM]) * per_tick;
            user = (static_cast<u64>(cpu->cpu_ticks[CPU_STATE_USER]) +
                    static_cast<u64>(cpu->cpu_ticks[CPU_STATE_NICE])) * per_tick;
        }
        const u32 e = i * kEntry;
        w.put(e + 0x00, idle, 8);
        w.put(e + 0x08, system + idle, 8);
        w.put(e + 0x10, user, 8);
        w.put(e + 0x18, 0, 8);
        w.put(e + 0x20, 0, 8);
        w.put(e + 0x28, 0, 8);
    }
    release();
    if (buffer == 0 || m.memory().write_bytes(buffer, w.bytes.data(), w.bytes.size()).is_err()) {
        finish(m, kStatusAccessViolation, std::nullopt, return_length);
        return;
    }
    finish(m, kStatusSuccess, count * kEntry, return_length);
}

} // namespace vitreo::winapi::ntdll
