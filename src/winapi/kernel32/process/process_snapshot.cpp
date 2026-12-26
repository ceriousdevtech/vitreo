// SPDX-License-Identifier: LGPL-2.1-only
/// @file process_snapshot.cpp
/// @brief PssCaptureSnapshot, PssQuerySnapshot and PssFreeSnapshot.
///
/// Contract: Microsoft Learn (processsnapshot.h) and the SDK 10.0.26100
/// processsnapshot.h (flag values, information classes, structure layouts);
/// measured with tools/oracle_probe/pss_probe.c on Windows 11
/// (tests/oracle_data/pss_probe{32,64}.expected):
///  * every function returns a Win32 error code;
///  * a process handle that is not one is ERROR_INVALID_HANDLE; unknown
///    capture flag bits are accepted; PROCESS_QUERY_LIMITED_INFORMATION is
///    enough;
///  * PssQuerySnapshot: a buffer shorter than the class' structure is
///    ERROR_BAD_LENGTH, an unknown class ERROR_INVALID_PARAMETER, a class whose
///    data was not captured ERROR_NOT_FOUND; PSS_QUERY_PERFORMANCE_COUNTERS is
///    always there; PSS_QUERY_PROCESS_INFORMATION always (ExitStatus
///    STATUS_PENDING while the process runs, Flags PSS_PROCESS_FLAGS_WOW64
///    for a 32-bit process, the Win32 image path);
///  * PSS_CAPTURE_THREADS gives PSS_THREAD_INFORMATION {ThreadsCaptured,
///    ContextLength 0 without PSS_CAPTURE_THREAD_CONTEXT}.
/// The process data comes from the process' own NtQueryInformationProcess,
/// GetProcessTimes, GetPriorityClass, QueryFullProcessImageNameW,
/// IsWow64Process and the Toolhelp thread list, called as guest code.
///
/// Not implemented (fail with ERROR_NOT_SUPPORTED and a one-time
/// UNIMPLEMENTED line): PSS_CAPTURE_VA_CLONE (a clone process),
/// PSS_CAPTURE_HANDLES / HANDLE_TRACE, PSS_CAPTURE_VA_SPACE, the reserved
/// auxiliary-pages capture and PSS_CAPTURE_IPT_TRACE. The PssWalk* exports
/// are not registered.

#include "winapi/kernel32/process/process_snapshot.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/system/ntdll/loader/module.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline kernel32 {

namespace {

constexpr u32 kErrorSuccess = 0, kErrorInvalidHandle = 6, kErrorBadLength = 24, kErrorInvalidParameter = 87,
              kErrorNotSupported = 50, kErrorNotFound = 1168, kErrorNotEnoughMemory = 8;

// SDK processsnapshot.h
constexpr u32 PSS_CAPTURE_VA_CLONE = 0x1, PSS_CAPTURE_HANDLES = 0x4, PSS_CAPTURE_HANDLE_TRACE = 0x40,
              PSS_CAPTURE_THREADS = 0x80, PSS_CAPTURE_THREAD_CONTEXT = 0x100,
              PSS_CAPTURE_RESERVED_00000400 = 0x400, PSS_CAPTURE_VA_SPACE = 0x800,
              PSS_CAPTURE_IPT_TRACE = 0x2000;
constexpr u32 PSS_PROCESS_FLAGS_WOW64 = 0x2;
enum : u32 {
    PSS_QUERY_PROCESS_INFORMATION = 0,
    PSS_QUERY_VA_CLONE_INFORMATION = 1,
    PSS_QUERY_AUXILIARY_PAGES_INFORMATION = 2,
    PSS_QUERY_VA_SPACE_INFORMATION = 3,
    PSS_QUERY_HANDLE_INFORMATION = 4,
    PSS_QUERY_THREAD_INFORMATION = 5,
    PSS_QUERY_HANDLE_TRACE_INFORMATION = 6,
    PSS_QUERY_PERFORMANCE_COUNTERS = 7,
};

struct Snapshot {
    std::vector<u8> process;  ///< PSS_PROCESS_INFORMATION at the guest's layout
    bool threads = false;
    u32 thread_count = 0;
    u32 context_length = 0;
    u64 total_ns = 0;
    u64 threads_ns = 0;
};

std::mutex g_mutex;
std::map<u64, Snapshot> g_snapshots;

/// PSS_PROCESS_INFORMATION offsets (natural alignment of the SDK fields).
struct ProcessLayout {
    u32 ptr, exit_status, peb, affinity, base_priority, pid, ppid, flags, create, exit, kernel, user, priority_class,
        peak_virtual, virtual_size, page_faults, peak_ws, ws, quota_peak_paged, quota_paged, quota_peak_nonpaged,
        quota_nonpaged, pagefile, peak_pagefile, private_usage, execute_flags, image, size;
};

ProcessLayout layout_for(bool x64) {
    ProcessLayout l{};
    l.ptr = x64 ? 8 : 4;
    u32 at = 0;
    const auto field = [&](u32 size, u32 align) {
        at = (at + align - 1) / align * align;
        const u32 here = at;
        at += size;
        return here;
    };
    l.exit_status = field(4, 4);
    l.peb = field(l.ptr, l.ptr);
    l.affinity = field(l.ptr, l.ptr);
    l.base_priority = field(4, 4);
    l.pid = field(4, 4);
    l.ppid = field(4, 4);
    l.flags = field(4, 4);
    l.create = field(8, 4);
    l.exit = field(8, 4);
    l.kernel = field(8, 4);
    l.user = field(8, 4);
    l.priority_class = field(4, 4);
    l.peak_virtual = field(l.ptr, l.ptr);
    l.virtual_size = field(l.ptr, l.ptr);
    l.page_faults = field(4, 4);
    l.peak_ws = field(l.ptr, l.ptr);
    l.ws = field(l.ptr, l.ptr);
    l.quota_peak_paged = field(l.ptr, l.ptr);
    l.quota_paged = field(l.ptr, l.ptr);
    l.quota_peak_nonpaged = field(l.ptr, l.ptr);
    l.quota_nonpaged = field(l.ptr, l.ptr);
    l.pagefile = field(l.ptr, l.ptr);
    l.peak_pagefile = field(l.ptr, l.ptr);
    l.private_usage = field(l.ptr, l.ptr);
    l.execute_flags = field(4, 4);
    l.image = field(2 * 260, 2);
    l.size = (at + l.ptr - 1) / l.ptr * l.ptr;  // 704 / 636 (pss_probe sizeof)
    return l;
}

void unimplemented_once(const char* what) {
    static std::mutex mu;
    static std::vector<std::string> seen;
    std::lock_guard lock(mu);
    for (const auto& s : seen)
        if (s == what) return;
    seen.emplace_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED kernel32!PssCaptureSnapshot: %s\n", what);
}

/// Guest calls to the process' own exports, with a scratch page.
struct Guest {
    Kernel32ExtManager& k32;
    Marshaler& m;
    bool x64;
    GuestAddr scratch{0};
    static constexpr usize kScratch = 0x2000;

    Guest(Kernel32ExtManager& k, Marshaler& mm) : k32(k), m(mm), x64(mm.cpu_is_64bit()) {
        scratch = m.memory().map_first_fit(0x10000, kScratch, MemoryProtection::ReadWrite);
    }
    ~Guest() {
        if (scratch) (void)m.memory().unmap_region(scratch, kScratch);
    }
    std::optional<u64> call(const char* dll, const char* name, std::initializer_list<u64> args) {
        ModuleManager* modules = k32.module_manager();
        const auto& invoke = k32.guest_call();
        if (modules == nullptr || !invoke) return std::nullopt;
        const GuestAddr base = modules->get_module_handle(dll);
        const GuestAddr fn = base ? modules->get_proc_address(base, name) : 0;
        if (fn == 0) return std::nullopt;
        std::vector<u64> v(args);
        const u64 r = invoke(fn, v.data(), v.size(), x64);
        return x64 ? r : (r & 0xFFFFFFFFu);
    }
    u64 rd(u64 off, u32 size) {
        if (size == 8) return m.read_u64(scratch + off).value_or(0);
        if (size == 2) return m.read_u16(scratch + off).value_or(0);
        return m.read_u32(scratch + off).value_or(0);
    }
};

void put(std::vector<u8>& b, u32 off, u64 v, u32 size) { std::memcpy(b.data() + off, &v, size); }

}  // namespace

// DWORD PssCaptureSnapshot(HANDLE ProcessHandle, PSS_CAPTURE_FLAGS CaptureFlags,
//                          DWORD ThreadContextFlags, HPSS* SnapshotHandle)
static void kernel32_PssCaptureSnapshot(Marshaler& m, Kernel32ExtManager& k32) {
    const u64 process = m.arg(0);
    const u32 flags = m.arg32(1);
    (void)m.arg32(2);
    const GuestAddr out = m.arg_ptr(3);
    const auto start = std::chrono::steady_clock::now();
    if ((flags & (PSS_CAPTURE_VA_CLONE | PSS_CAPTURE_HANDLES | PSS_CAPTURE_HANDLE_TRACE | PSS_CAPTURE_VA_SPACE |
                  PSS_CAPTURE_RESERVED_00000400 | PSS_CAPTURE_IPT_TRACE)) != 0) {
        unimplemented_once("VA clone / handle / handle trace / VA space / auxiliary page / IPT trace capture");
        m.set_return(kErrorNotSupported);
        return;
    }
    Guest g(k32, m);
    if (g.scratch == 0) {
        m.set_return(kErrorNotEnoughMemory);
        return;
    }
    const bool x64 = g.x64;
    const u32 p = x64 ? 8 : 4;
    // GetProcessId: 0 for a handle that is not a process.
    const auto pid = g.call("kernel32.dll", "GetProcessId", {process});
    if (!pid || *pid == 0) {
        m.set_return(kErrorInvalidHandle);
        return;
    }
    const ProcessLayout l = layout_for(x64);
    Snapshot snap;
    snap.process.assign(l.size, 0);
    auto& b = snap.process;
    // ProcessBasicInformation: ExitStatus, PebBaseAddress, AffinityMask,
    // BasePriority, UniqueProcessId, InheritedFromUniqueProcessId.
    const u32 basic = x64 ? 48 : 24;
    if (g.call("ntdll.dll", "NtQueryInformationProcess", {process, 0, g.scratch, basic, 0}).value_or(1) == 0) {
        put(b, l.exit_status, g.rd(0, 4), 4);
        put(b, l.peb, g.rd(p, p), p);
        put(b, l.affinity, g.rd(2 * p, p), p);
        put(b, l.base_priority, g.rd(3 * p, 4), 4);
        put(b, l.pid, g.rd(4 * p, p), 4);
        put(b, l.ppid, g.rd(5 * p, p), 4);
    }
    // GetProcessTimes(process, &create, &exit, &kernel, &user)
    if (g.call("kernel32.dll", "GetProcessTimes",
               {process, g.scratch, g.scratch + 8, g.scratch + 16, g.scratch + 24}).value_or(0) != 0) {
        put(b, l.create, g.rd(0, 8), 8);
        put(b, l.exit, g.rd(8, 8), 8);
        put(b, l.kernel, g.rd(16, 8), 8);
        put(b, l.user, g.rd(24, 8), 8);
    }
    put(b, l.priority_class, g.call("kernel32.dll", "GetPriorityClass", {process}).value_or(0), 4);
    // ProcessVmCounters (3) as VM_COUNTERS_EX: PeakVirtualSize, VirtualSize,
    // PageFaultCount, PeakWorkingSetSize, WorkingSetSize,
    // QuotaPeakPagedPoolUsage, QuotaPagedPoolUsage,
    // QuotaPeakNonPagedPoolUsage, QuotaNonPagedPoolUsage, PagefileUsage,
    // PeakPagefileUsage, PrivateUsage (winternl.h / ntddk).
    const u32 vm_size = 12 * p;
    if (g.call("ntdll.dll", "NtQueryInformationProcess", {process, 3, g.scratch, vm_size, 0}).value_or(1) == 0) {
        put(b, l.peak_virtual, g.rd(0, p), p);
        put(b, l.virtual_size, g.rd(p, p), p);
        put(b, l.page_faults, g.rd(2 * p, 4), 4);
        const u32 fields[] = {l.peak_ws, l.ws, l.quota_peak_paged, l.quota_paged, l.quota_peak_nonpaged,
                              l.quota_nonpaged, l.pagefile, l.peak_pagefile, l.private_usage};
        for (u32 i = 0; i < 9; ++i) put(b, fields[i], g.rd((3 + i) * p, p), p);
    } else {
        // K32GetProcessMemoryInfo(process, PROCESS_MEMORY_COUNTERS_EX, cb):
        // cb, PageFaultCount, then the nine SIZE_T counters in the same order.
        const u32 cb = 8 + 9 * p;  // 80 / 44 bytes
        constexpr u32 counters = 8;  // after cb and PageFaultCount
        (void)m.write_u32(g.scratch, cb);
        if (g.call("kernel32.dll", "K32GetProcessMemoryInfo", {process, g.scratch, cb}).value_or(0) != 0) {
            put(b, l.page_faults, g.rd(4, 4), 4);
            const u32 fields[] = {l.peak_ws, l.ws, l.quota_peak_paged, l.quota_paged, l.quota_peak_nonpaged,
                                  l.quota_nonpaged, l.pagefile, l.peak_pagefile, l.private_usage};
            for (u32 i = 0; i < 9; ++i) put(b, fields[i], g.rd(counters + i * p, p), p);
        }
    }
    // ProcessExecuteFlags (34)
    if (g.call("ntdll.dll", "NtQueryInformationProcess", {process, 34, g.scratch, 4, 0}).value_or(1) == 0)
        put(b, l.execute_flags, g.rd(0, 4), 4);
    // IsWow64Process -> PSS_PROCESS_FLAGS_WOW64
    if (g.call("kernel32.dll", "IsWow64Process", {process, g.scratch}).value_or(0) != 0 && g.rd(0, 4) != 0)
        put(b, l.flags, PSS_PROCESS_FLAGS_WOW64, 4);
    // QueryFullProcessImageNameW(process, 0, buffer, &size)
    (void)m.write_u32(g.scratch + 0x1000, 260);
    if (g.call("kernel32.dll", "QueryFullProcessImageNameW", {process, 0, g.scratch, g.scratch + 0x1000})
            .value_or(0) != 0) {
        const u32 chars = std::min<u32>(static_cast<u32>(g.rd(0x1000, 4)), 259);
        for (u32 i = 0; i < chars; ++i) put(b, l.image + 2 * i, g.rd(2u * i, 2), 2);
    }
    if ((flags & PSS_CAPTURE_THREADS) != 0) {
        const auto t0 = std::chrono::steady_clock::now();
        snap.threads = true;
        // The process' threads from a Toolhelp snapshot (TH32CS_SNAPTHREAD 4):
        // THREADENTRY32 {dwSize, cntUsage, th32ThreadID, th32OwnerProcessID, ...} = 28 bytes.
        const auto list = g.call("kernel32.dll", "CreateToolhelp32Snapshot", {4, 0});
        const u64 invalid = x64 ? ~u64{0} : 0xFFFFFFFFu;
        if (list && *list != invalid) {
            (void)m.write_u32(g.scratch, 28);
            for (auto ok = g.call("kernel32.dll", "Thread32First", {*list, g.scratch}); ok && *ok != 0;
                 ok = g.call("kernel32.dll", "Thread32Next", {*list, g.scratch})) {
                if (g.rd(12, 4) == *pid) ++snap.thread_count;
                (void)m.write_u32(g.scratch, 28);
            }
            (void)g.call("kernel32.dll", "CloseHandle", {*list});
        }
        // ContextLength: a CONTEXT per thread when contexts were captured.
        snap.context_length = (flags & PSS_CAPTURE_THREAD_CONTEXT) != 0 ? (x64 ? 1232u : 716u) : 0u;
        snap.threads_ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                               std::chrono::steady_clock::now() - t0).count());
    }
    snap.total_ns = static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    // HPSS: a unique guest address naming the snapshot.
    const GuestAddr id = m.memory().map_first_fit(0x10000, 0x1000, MemoryProtection::Read);
    if (id == 0) {
        m.set_return(kErrorNotEnoughMemory);
        return;
    }
    {
        std::lock_guard lock(g_mutex);
        g_snapshots[id] = std::move(snap);
    }
    (void)m.write_ptr(out, id);
    m.set_return(kErrorSuccess);
}

// DWORD PssQuerySnapshot(HPSS SnapshotHandle, PSS_QUERY_INFORMATION_CLASS InformationClass,
//                        void* Buffer, DWORD BufferLength)
static void kernel32_PssQuerySnapshot(Marshaler& m, Kernel32ExtManager&) {
    const u64 id = m.arg_ptr(0);
    const u32 info_class = m.arg32(1);
    const GuestAddr buffer = m.arg_ptr(2);
    const u32 length = m.arg32(3);
    const bool x64 = m.cpu_is_64bit();
    std::lock_guard lock(g_mutex);
    const auto it = g_snapshots.find(id);
    if (it == g_snapshots.end()) {
        m.set_return(kErrorInvalidHandle);
        return;
    }
    const Snapshot& s = it->second;
    const u32 p = x64 ? 8 : 4;
    u32 needed = 0;
    switch (info_class) {
        case PSS_QUERY_PROCESS_INFORMATION: needed = static_cast<u32>(s.process.size()); break;
        case PSS_QUERY_VA_CLONE_INFORMATION: needed = p; break;
        case PSS_QUERY_AUXILIARY_PAGES_INFORMATION: case PSS_QUERY_VA_SPACE_INFORMATION:
        case PSS_QUERY_HANDLE_INFORMATION: needed = 4; break;
        case PSS_QUERY_THREAD_INFORMATION: needed = 8; break;
        case PSS_QUERY_HANDLE_TRACE_INFORMATION: needed = 2 * p; break;
        case PSS_QUERY_PERFORMANCE_COUNTERS: needed = 96; break;
        default:
            m.set_return(kErrorInvalidParameter);
            return;
    }
    if (length < needed) {
        m.set_return(kErrorBadLength);
        return;
    }
    switch (info_class) {
        case PSS_QUERY_PROCESS_INFORMATION:
            (void)m.memory().write_bytes(buffer, reinterpret_cast<const Byte*>(s.process.data()), s.process.size());
            break;
        case PSS_QUERY_THREAD_INFORMATION:
            if (!s.threads) {
                m.set_return(kErrorNotFound);
                return;
            }
            (void)m.write_u32(buffer, s.thread_count);
            (void)m.write_u32(buffer + 4, s.context_length);
            break;
        case PSS_QUERY_PERFORMANCE_COUNTERS: {
            // Cycle counts and wall-clock periods in PSS_PERF_RESOLUTION
            // (1,000,000) units per second; the cycle counts use the same
            // clock (the capture's cycles are not counted separately).
            const u64 total = s.total_ns / 1000, threads = s.threads_ns / 1000;
            const u64 values[12] = {total, total, 0, 0, 0, 0, 0, 0, 0, 0, threads, threads};
            for (u32 i = 0; i < 12; ++i) (void)m.write_u64(buffer + 8ull * i, values[i]);
            break;
        }
        default:
            // VA clone, auxiliary pages, VA space, handles and handle trace
            // are never captured (PssCaptureSnapshot refuses those flags).
            m.set_return(kErrorNotFound);
            return;
    }
    m.set_return(kErrorSuccess);
}

// DWORD PssFreeSnapshot(HANDLE ProcessHandle, HPSS SnapshotHandle)
static void kernel32_PssFreeSnapshot(Marshaler& m, Kernel32ExtManager&) {
    (void)m.arg(0);
    const u64 id = m.arg_ptr(1);
    std::lock_guard lock(g_mutex);
    const auto it = g_snapshots.find(id);
    if (it == g_snapshots.end()) {
        m.set_return(kErrorInvalidHandle);
        return;
    }
    g_snapshots.erase(it);
    (void)m.memory().unmap_region(id, 0x1000);
    m.set_return(kErrorSuccess);
}

void add_process_snapshot_exports(DllExports& exports, Kernel32ExtManager& k32) {
    // x86 stdcall bytes from the processsnapshot.h prototypes.
    exports.entries.push_back({"PssCaptureSnapshot", 0, [&k32](Marshaler& m) { kernel32_PssCaptureSnapshot(m, k32); }, 16});
    exports.entries.push_back({"PssQuerySnapshot", 0, [&k32](Marshaler& m) { kernel32_PssQuerySnapshot(m, k32); }, 16});
    exports.entries.push_back({"PssFreeSnapshot", 0, [&k32](Marshaler& m) { kernel32_PssFreeSnapshot(m, k32); }, 8});
}

}  // namespace vitreo::winapi::kernel32
