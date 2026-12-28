/// @file kuser_shared_data.cpp
/// @brief KUSER_SHARED_DATA page at 0x7FFE0000.

#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <unistd.h>
#endif
#include "core/pe/os_version.hpp"
#include "vitreo/coarse_filetime.hpp"
#include "kuser_shared_data.hpp"

#include "core/cpu/cpuid_synth.hpp"
#include "core/cpu/state/xstate_context.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/pe/loader/teb_setup.hpp"
#include "core/sync/timer_tick.hpp"
#include "winapi/kernel32/system/time.hpp"
#include "winapi/kernel32/system/sysinfo.hpp"
#include "winapi/kernel32/system/processor_topology.hpp"
#include "platform/host_hardware.hpp"
#include <cstdio>
#include <cstdlib>
#include <vitreo/virtual_tsc.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>

namespace vitreo::winapi::inline kernel32 {
namespace {

constexpr u32 kOffTickCountMultiplier = 0x004;
constexpr u32 kOffInterruptTime = 0x008;
constexpr u32 kOffSystemTime = 0x014;
constexpr u32 kOffTimeZoneBias = 0x020;
constexpr u32 kOffImageNumberLow = 0x02C;
constexpr u32 kOffImageNumberHigh = 0x02E;
constexpr u32 kOffNtSystemRoot = 0x030;
constexpr u32 kOffTimeZoneId = 0x240;
constexpr u32 kOffNtBuildNumber = 0x260;
constexpr u32 kOffNtProductType = 0x264;
constexpr u32 kOffProductTypeIsValid = 0x268;
constexpr u32 kOffNativeProcessorArchitecture = 0x26A;
constexpr u32 kOffSuiteMask = 0x2D0;
constexpr u32 kOffMitigationPolicies = 0x2D5;  // bits 0-1: NXSupportPolicy
constexpr u32 kOffActiveConsoleId = 0x2D8;
constexpr u32 kOffSharedDataFlags = 0x2F0;
constexpr u32 kOffTestRetInstruction = 0x2F8;
constexpr u32 kOffFullNumberOfPhysicalPages = 0x310;
// XSTATE_CONFIGURATION (winnt.h) and the fields of it Vitreo fills.
constexpr u32 kOffXState = 0x3D8;
constexpr u32 kOffXStateEnabledFeatures = kOffXState + 0x00;
constexpr u32 kOffXStateEnabledVolatileFeatures = kOffXState + 0x08;
constexpr u32 kOffXStateSize = kOffXState + 0x10;
constexpr u32 kOffXStateControlFlags = kOffXState + 0x14;
constexpr u32 kOffXStateFeatures = kOffXState + 0x18;  // {Offset, Size}[64]
// The size fields after the feature table (xstate_context_probe reads them
// at these offsets: AllFeatureSize, AllFeatures[64], AllNonLargeFeatureSize).
constexpr u32 kOffXStateAllFeatureSize = kOffXState + 0x228;
constexpr u32 kOffXStateAllFeatures = kOffXState + 0x22C;
constexpr u32 kOffXStateAllNonLargeFeatureSize = kOffXState + 0x340;
constexpr u32 kOffNtMajorVersion = 0x26C;
constexpr u32 kOffNtMinorVersion = 0x270;
constexpr u32 kOffProcessorFeatures = 0x274;
// Offsets from the SDK's ntddk.h KUSER_SHARED_DATA (identical on x86 and x64).
// 0x2D4 is KdDebuggerEnabled and 0x2D5 NXSupportPolicy, which the page count
// used to overwrite.
constexpr u32 kOffNumberOfPhysicalPages = 0x2E8;
constexpr u32 kOffActiveProcessorCount = 0x3C0;
constexpr u32 kOffActiveGroupCount = 0x3C4;
constexpr u32 kOffQpcFrequency = 0x300;
constexpr u32 kOffSystemCall = 0x308;
constexpr u32 kOffTickCountQuad = 0x320;
constexpr u32 kOffCookie = 0x330;

// TickCount counts 15.625 ms clock ticks and TickCountMultiplier converts
// them for GetTickCount: ms = (ticks * multiplier) >> 24. Measured on Windows
// 11 x86 and x64 (tools/oracle_probe/kuser_clock_probe.expected), as is the
// deprecated 32-bit TickCountLow at +0x000 staying zero.
constexpr u32 kTickCountMultiplier = 0x0FA00000u;  // 15.625 * 2^24
constexpr u64 kTickInterval100ns = kClockTickInterval100ns;

// The kernel advances InterruptTime, SystemTime and TickCount from its clock
// interrupt, independent of every user thread: readers that never enter the
// system (inlined GetTickCount, QueryInterruptTime) still see them move, in
// steps of at most one 15.625 ms tick (kuser_clock_probe.expected). A host
// thread stands in for that interrupt. 4 ms keeps every step well inside one
// tick at 250 wakeups/s per process.
constexpr auto kClockPeriod = kCoarseFiletimePeriod;

// Windows moves the clocks more often than once a tick only for a program that
// asked for it, and it need not honor the request of a program nobody can see
// (timeBeginPeriod; timer_resolution_set_out_of_sight). Every process has this
// thread, so the longer period saves two thirds of the wakeups of each hidden
// one. The host may end the sleep a quarter late, and a step still stays within
// one tick.
constexpr auto kUnseenClockPeriod = std::chrono::milliseconds(12);

[[nodiscard]] std::chrono::milliseconds clock_period() noexcept {
    return g_timer_tick_ns.load(std::memory_order_relaxed) == 0
               ? std::chrono::milliseconds(kClockPeriod)
               : kUnseenClockPeriod;
}

// The address space whose page the clock source keeps current, and its host
// view. Guarded by clock_mutex(), which also serialises writers. The mutex is
// never destroyed: the clock thread is detached and keeps running while
// static destructors execute at process exit.
std::mutex& clock_mutex() {
    static std::mutex* const mutex = new std::mutex;
    return *mutex;
}
GuestMemory* g_memory = nullptr;
u8* g_page = nullptr;

// KSYSTEM_TIME writer protocol: High2Time, then LowPart and High1Time. A
// reader takes High1Time, LowPart, High2Time and retries until the highs
// agree, so it can never accept a torn value; x64 readers that load
// LowPart:High1Time as one quadword see a single 64-bit store.
void write_ksystem_time(u8* page, u32 offset, u64 time_100ns) {
    const u32 high = static_cast<u32>(time_100ns >> 32);
    __atomic_store_n(reinterpret_cast<u32*>(page + offset + 8), high,
                     __ATOMIC_RELEASE);
    std::atomic_thread_fence(std::memory_order_release);
    std::memcpy(page + offset, &time_100ns, sizeof(time_100ns));
}

// Caller holds clock_mutex(). TimeZoneBias is the active bias in 100 ns
// units and TimeZoneId the TIME_ZONE_ID_* GetTimeZoneInformation returns;
// both change at a daylight-saving transition.
void write_time_zone_locked() {
    if (g_page == nullptr) return;
    const ActiveTimeZone zone = active_time_zone();
    write_ksystem_time(g_page, kOffTimeZoneBias,
                       static_cast<u64>(static_cast<i64>(zone.bias_minutes) *
                                        600000000ll));
    std::memcpy(g_page + kOffTimeZoneId, &zone.id, sizeof(zone.id));
}

// Caller holds clock_mutex(). InterruptTime is the coarse clock
// QueryInterruptTime returns; TickCount is the same clock in whole ticks.
void write_clocks_locked() {
    if (g_page == nullptr) return;
    const u64 interrupt_100ns = tick_count_ms() * 10000ULL;
    write_ksystem_time(g_page, kOffInterruptTime, interrupt_100ns);
    publish_coarse_filetime([](u64 snapshot) {
        write_ksystem_time(g_page, kOffSystemTime, snapshot);
    });
    write_ksystem_time(g_page, kOffTickCountQuad,
                       interrupt_100ns / kTickInterval100ns);
}

void forget_memory(GuestMemory* memory) {
    std::lock_guard<std::mutex> lock(clock_mutex());
    if (g_memory == memory) {
        g_memory = nullptr;
        g_page = nullptr;
        clear_coarse_filetime();
    }
}

void start_clock_source() {
    static std::once_flag once;
    std::call_once(once, [] {
        (void)GuestMemory::add_teardown_hook(&forget_memory);
        std::thread([] {
            // The zone is re-read once a minute: a transition is seen
            // within that, and the lookup stays off the 4 ms path.
            constexpr auto kZonePeriod = std::chrono::minutes(1);
            auto zone_due = std::chrono::steady_clock::now() + kZonePeriod;
            for (;;) {
                {
                    std::lock_guard<std::mutex> lock(clock_mutex());
                    write_clocks_locked();
                    if (const auto now = std::chrono::steady_clock::now();
                        now >= zone_due) {
                        write_time_zone_locked();
                        zone_due = now + kZonePeriod;
                    }
                }
                std::this_thread::sleep_for(clock_period());
            }
        }).detach();
    });
}

/// A second host mapping of the host page(s) holding @p page, writable
/// whatever protection the first view has. nullptr when the host cannot
/// provide one; the page then stays writable through its only view.
u8* host_only_view(u8* page) {
#ifdef __APPLE__
    const usize host_page = static_cast<usize>(::getpagesize());
    const uintptr_t first = reinterpret_cast<uintptr_t>(page) & ~(host_page - 1);
    const usize span = ((reinterpret_cast<uintptr_t>(page) + pe::SHARED_USER_DATA_SIZE + host_page - 1) &
                        ~(host_page - 1)) - first;
    mach_vm_address_t view = 0;
    vm_prot_t current = VM_PROT_NONE;
    vm_prot_t maximum = VM_PROT_NONE;
    if (::mach_vm_remap(mach_task_self(), &view, span, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                        first, FALSE, &current, &maximum, VM_INHERIT_NONE) != KERN_SUCCESS) {
        return nullptr;
    }
    if ((current & (VM_PROT_READ | VM_PROT_WRITE)) != (VM_PROT_READ | VM_PROT_WRITE)) {
        (void)::mach_vm_deallocate(mach_task_self(), view, span);
        return nullptr;
    }
    return reinterpret_cast<u8*>(view) + (reinterpret_cast<uintptr_t>(page) - first);
#else
    (void)page;
    return nullptr;
#endif
}

}  // namespace

bool install_kuser_shared_data(GuestMemory& memory, bool long_mode) {
    auto mapped = memory.map_region(pe::SHARED_USER_DATA_ADDRESS,
                                    pe::SHARED_USER_DATA_SIZE,
                                    MemoryProtection::ReadWrite);
    if (mapped.is_err()) {
        return false;
    }

    for (u32 i = 0; i < pe::SHARED_USER_DATA_SIZE; ++i) {
        (void)memory.write_u8(pe::SHARED_USER_DATA_ADDRESS + i, 0);
    }

    (void)memory.write_u32(pe::SHARED_USER_DATA_ADDRESS + kOffTickCountMultiplier,
                           kTickCountMultiplier);

    // The range of machine types the system runs natively: on 64-bit
    // Windows both ends are the native machine, in a WoW64 process too
    // (kuser_fields_probe, against IsWow64Process2's native machine).
    (void)memory.write_u16(pe::SHARED_USER_DATA_ADDRESS + kOffImageNumberLow,
                           kNativeImageFileMachine);
    (void)memory.write_u16(pe::SHARED_USER_DATA_ADDRESS + kOffImageNumberHigh,
                           kNativeImageFileMachine);

    const char root[] = "C:\\Windows";
    for (u32 i = 0; root[i] != '\0'; ++i) {
        (void)memory.write_u16(pe::SHARED_USER_DATA_ADDRESS + kOffNtSystemRoot + i * 2,
                               static_cast<u16>(root[i]));
    }

    // SystemCall selects which entry instruction ntdll's x64 service veneers
    // use: 0 for `syscall`, 1 for the `int 2Eh` fallback. Windows leaves it 0.
    // On an x86_64 host the guest veneer runs on the real CPU, where macOS
    // ignores a `syscall` carrying a Windows service id -- the call would
    // return the id as its NTSTATUS having done nothing. Select the trapping
    // entry there, which the native64 fault path dispatches. A decoding
    // backend recognises the syscall itself and needs no redirection.
#if defined(__x86_64__)
    (void)memory.write_u8(pe::SHARED_USER_DATA_ADDRESS + kOffSystemCall, 1);
#endif

    // NtBuildNumber carries the plain build, no flag bits
    // (os_version_sources_probe "KUSER": raw high=0).
    (void)memory.write_u32(pe::SHARED_USER_DATA_ADDRESS + kOffNtBuildNumber, pe::kOsBuildNumber);
    (void)memory.write_u32(pe::SHARED_USER_DATA_ADDRESS + kOffNtMajorVersion, pe::kOsMajorVersion);
    (void)memory.write_u32(pe::SHARED_USER_DATA_ADDRESS + kOffNtMinorVersion, pe::kOsMinorVersion);

    // What RtlGetNtProductType, GetNativeSystemInfo and RtlGetVersion's
    // wSuiteMask report. The page's SuiteMask also carries VER_SUITE_TERMINAL
    // (0x10), which the API does not (kuser_fields_probe).
    constexpr u32 kVerSuiteTerminal = 0x10;
    (void)memory.write_u32(pe::SHARED_USER_DATA_ADDRESS + kOffNtProductType,
                           pe::kOsProductType);
    (void)memory.write_u8(pe::SHARED_USER_DATA_ADDRESS + kOffProductTypeIsValid, 1);
    (void)memory.write_u16(
        pe::SHARED_USER_DATA_ADDRESS + kOffNativeProcessorArchitecture,
        kNativeProcessorArchitecture);
    (void)memory.write_u32(pe::SHARED_USER_DATA_ADDRESS + kOffSuiteMask,
                           pe::kOsSuiteMask | kVerSuiteTerminal);
    // KdDebuggerEnabled (+0x2D4) stays 0: no kernel debugger, as
    // NtQuerySystemInformation(SystemKernelDebuggerInformation) reports.
    // NXSupportPolicy is GetSystemDEPPolicy's answer; ActiveConsoleId is
    // WTSGetActiveConsoleSessionId's; SafeBootMode (+0x2EC) stays 0, a
    // normal boot, as GetSystemMetrics(SM_CLEANBOOT) reports.
    (void)memory.write_u8(pe::SHARED_USER_DATA_ADDRESS + kOffMitigationPolicies,
                          static_cast<u8>(kSystemDepPolicy & 3u));
    (void)memory.write_u32(pe::SHARED_USER_DATA_ADDRESS + kOffActiveConsoleId,
                           kActiveConsoleSessionId);
    // SharedDataFlags bits 1-3 are RtlQueryElevationFlags' three flags
    // (DbgElevationEnabled, DbgVirtEnabled, DbgInstallerDetectEnabled);
    // Vitreo reports elevation enabled only.
    (void)memory.write_u32(pe::SHARED_USER_DATA_ADDRESS + kOffSharedDataFlags,
                           kElevationFlagsEnabled << 1);
    // TestRetInstruction: a `ret` opcode a caller can execute.
    (void)memory.write_u64(pe::SHARED_USER_DATA_ADDRESS + kOffTestRetInstruction,
                           0xC3);

    // XSTATE_CONFIGURATION: the features GetEnabledXStateFeatures reports,
    // laid out as the virtual CPU's CPUID leaf 0Dh describes them. Size is
    // the enabled features' save-area size (CPUID.0D.0:EBX); ControlFlags
    // bit 0 is OptimizedSave (XSAVEOPT, CPUID.0D.1:EAX bit 0) and bit 1
    // CompactionEnabled (XSAVEC, bit 1); Features[0] and [1] are the legacy
    // x87 (offset 0, 160 bytes) and SSE (offset 160, 256 bytes) areas, and
    // Features[i] for an enabled i >= 2 is CPUID.0D.i's {EBX offset, EAX
    // size} (kuser_fields_probe).
    {
        // GetEnabledXStateFeatures' answer (core/cpu/state/xstate_context).
        const u64 enabled = cpu::guest_xstate_config(long_mode).enabled;
        u32 a = 0, b = 0, c = 0, d = 0;
        cpu::ops::synth_cpuid(0x0D, 0, long_mode, a, b, c, d);
        const u32 enabled_size = b;
        cpu::ops::synth_cpuid(0x0D, 1, long_mode, a, b, c, d);
        const u32 control_flags = a & 3u;
        const GuestAddr page_va = pe::SHARED_USER_DATA_ADDRESS;
        (void)memory.write_u64(page_va + kOffXStateEnabledFeatures, enabled);
        (void)memory.write_u64(page_va + kOffXStateEnabledVolatileFeatures, enabled);
        (void)memory.write_u32(page_va + kOffXStateSize, enabled_size);
        (void)memory.write_u32(page_va + kOffXStateControlFlags, control_flags);
        (void)memory.write_u32(page_va + kOffXStateFeatures + 0, 0);
        (void)memory.write_u32(page_va + kOffXStateFeatures + 4, 160);
        (void)memory.write_u32(page_va + kOffXStateFeatures + 8, 160);
        (void)memory.write_u32(page_va + kOffXStateFeatures + 12, 256);
        // AllFeatureSize / AllNonLargeFeatureSize: the enabled features'
        // area (no supervisor or large features), and AllFeatures[i] each
        // enabled feature's size (measured: 340, a0/100/100, 340).
        (void)memory.write_u32(page_va + kOffXStateAllFeatureSize, enabled_size);
        (void)memory.write_u32(page_va + kOffXStateAllNonLargeFeatureSize, enabled_size);
        (void)memory.write_u32(page_va + kOffXStateAllFeatures + 0, 160);
        (void)memory.write_u32(page_va + kOffXStateAllFeatures + 4, 256);
        for (u32 i = 2; i < 64; ++i) {
            if (((enabled >> i) & 1u) == 0) continue;
            cpu::ops::synth_cpuid(0x0D, i, long_mode, a, b, c, d);
            (void)memory.write_u32(page_va + kOffXStateFeatures + i * 8, b);
            (void)memory.write_u32(page_va + kOffXStateFeatures + i * 8 + 4, a);
            (void)memory.write_u32(page_va + kOffXStateAllFeatures + i * 4, a);
        }
    }

    // ProcessorFeatures[PROCESSOR_FEATURE_MAX]: the same answers
    // IsProcessorFeaturePresent gives (Windows publishes one array for both;
    // tools/oracle_probe/processor_features_probe.expected "ksd-eq").
    for (u32 index = 0; index < pf::PROCESSOR_FEATURE_MAX; ++index) {
        (void)memory.write_u8(
            pe::SHARED_USER_DATA_ADDRESS + kOffProcessorFeatures + index,
            processor_feature_present_for_cpu(index, long_mode) ? 1 : 0);
    }

    // The host's memory in 4 KiB pages, and its processors (one group).
    const u64 pages = platform::host_hardware().memory.total_bytes / 4096u;
    (void)memory.write_u32(pe::SHARED_USER_DATA_ADDRESS + kOffNumberOfPhysicalPages,
                           static_cast<u32>(std::min<u64>(pages, 0xFFFFFFFFu)));
    (void)memory.write_u64(pe::SHARED_USER_DATA_ADDRESS + kOffFullNumberOfPhysicalPages,
                           pages);
    (void)memory.write_u32(pe::SHARED_USER_DATA_ADDRESS + kOffActiveProcessorCount,
                           processor_topology::processor_count());
    (void)memory.write_u8(pe::SHARED_USER_DATA_ADDRESS + kOffActiveGroupCount, 1);

    (void)memory.write_u64(pe::SHARED_USER_DATA_ADDRESS + kOffQpcFrequency,
                           kQpcHz);
    (void)memory.write_u32(pe::SHARED_USER_DATA_ADDRESS + kOffCookie, 0xA5A5A5A5u);

    u8* page = reinterpret_cast<u8*>(
        memory.host_ptr_mut(pe::SHARED_USER_DATA_ADDRESS,
                            pe::SHARED_USER_DATA_SIZE));
    if (page == nullptr) return false;
    // Windows maps the page read-only to user mode (VirtualQuery:
    // PAGE_READONLY, kuser_fields_probe; a guest store raises an access
    // violation). Guest protection is the host's own page protection, so the
    // clock source writes through a second, host-only view of the same
    // physical pages and the guest's view drops to read-only.
    if (u8* const writer = host_only_view(page)) {
        if (memory.protect_region(pe::SHARED_USER_DATA_ADDRESS, pe::SHARED_USER_DATA_SIZE,
                                  MemoryProtection::Read).is_ok()) {
            page = writer;
        }
    }
    {
        std::lock_guard<std::mutex> lock(clock_mutex());
        g_memory = &memory;
        g_page = page;
        write_clocks_locked();
        write_time_zone_locked();
    }
    start_clock_source();
    return true;
}

void refresh_kuser_shared_data() {
    std::lock_guard<std::mutex> lock(clock_mutex());
    write_clocks_locked();
}

}  // namespace vitreo::winapi::kernel32
