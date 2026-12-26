// SPDX-License-Identifier: LGPL-2.1-only

#if defined(VITREO_ARCH_X86_64)

#include "runtime/execution/native64_loop.hpp"
#include <pthread.h>
#include <sys/mman.h>
#include "winapi/system/ntdll/sync/srw_word.hpp"

#include "core/cpu/state/cpu_state.hpp"
#include "core/cpu/state/fx_image.hpp"
#include "core/cpu/x64/native64.hpp"
#include "core/cpu/x64/x64_exception_bridge.hpp"
#include "core/cpu/x64/x64_guest_thread.hpp"
#include "core/cpu/x64/x64_segments.hpp"
#include "core/memory/guest_memory.hpp"
#include <vitreo/diagnostics.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "runtime/execution/runtime_execution_switches.hpp"

#include <algorithm>
#include <atomic>
#include <unistd.h>
#include <array>
#include <cstdio>
#include <limits>
#include <memory>
#include <string>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace vitreo::cli {

namespace {

using cpu::x64::GuestTebThread;
using cpu::x64::GuestHostHop;
using cpu::x64::Native64Exit;
using cpu::x64::Native64Transfer;

bool g_prepared = false;
bool g_inline_bridge_ready = false;
void dump_native64_pointer_chain(GuestMemory& memory) noexcept {
    const char* configured = switches::runtime_execution::native64_dump_chain.read_now();
    if (configured == nullptr || *configured == '\0') return;

    char* end = nullptr;
    GuestAddr address = static_cast<GuestAddr>(
        std::strtoull(configured, &end, 0));
    if (end == configured || address == 0) return;

    for (unsigned depth = 0; depth < 4; ++depth) {
        std::fprintf(stderr,
                     "[native64-chain] depth=%u address=0x%llx values:",
                     depth, static_cast<unsigned long long>(address));
        GuestAddr next = 0;
        for (usize index = 0; index < 8; ++index) {
            const auto value = memory.read_u64(
                address + index * sizeof(u64));
            if (value.is_err()) {
                std::fprintf(stderr, " <unmapped>");
                break;
            }
            if (index == 0) next = value.value();
            std::fprintf(stderr, " 0x%llx",
                         static_cast<unsigned long long>(value.value()));
        }
        std::fputc('\n', stderr);
        if (next == 0 || next == address) break;
        address = next;
    }
}

void dump_native64_tls_chain(GuestMemory& memory,
                             const cpu::CpuState& cpu) noexcept {
    const char* configured = switches::runtime_execution::native64_dump_tls_index.read_now();
    if (configured == nullptr || *configured == '\0') return;
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(configured, &end, 0);
    if (end == configured || parsed >= 64) return;

    GuestAddr address = static_cast<GuestAddr>(cpu.seg.gs_desc.base) +
        0x1480u + static_cast<GuestAddr>(parsed) * sizeof(u64);
    std::fprintf(stderr,
                 "[native64-tls-chain] index=%lu teb=0x%llx slot=0x%llx\n",
                 parsed,
                 static_cast<unsigned long long>(cpu.seg.gs_desc.base),
                 static_cast<unsigned long long>(address));
    for (unsigned depth = 0; depth < 3; ++depth) {
        std::fprintf(stderr,
                     "[native64-tls-chain] depth=%u address=0x%llx values:",
                     depth, static_cast<unsigned long long>(address));
        GuestAddr next = 0;
        for (usize index = 0; index < 16; ++index) {
            const auto value = memory.read_u64(address + index * sizeof(u64));
            if (value.is_err()) {
                std::fprintf(stderr, " <unmapped>");
                break;
            }
            if (index == 0) next = value.value();
            std::fprintf(stderr, " 0x%llx",
                         static_cast<unsigned long long>(value.value()));
        }
        std::fputc('\n', stderr);
        if (depth == 1) {
            const GuestAddr cache = address + 0x300u;
            std::fprintf(stderr,
                         "[native64-tls-chain] cache+0x300 address=0x%llx values:",
                         static_cast<unsigned long long>(cache));
            for (usize index = 0; index < 32; ++index) {
                const auto value = memory.read_u64(
                    cache + index * sizeof(u64));
                if (value.is_err()) break;
                std::fprintf(stderr, " 0x%llx",
                             static_cast<unsigned long long>(value.value()));
            }
            std::fputc('\n', stderr);

            const char* follow_config =
                switches::runtime_execution::native64_dump_tls_follow_offset.read_now();
            if (follow_config != nullptr && *follow_config != '\0') {
                char* follow_end = nullptr;
                const unsigned long offset =
                    std::strtoul(follow_config, &follow_end, 0);
                if (follow_end != follow_config && offset < 0x10000u) {
                    const auto target = memory.read_u64(address + offset);
                    if (target.is_ok()) {
                        std::fprintf(stderr,
                                     "[native64-tls-chain] follow+0x%lx "
                                     "target=0x%llx values:",
                                     offset,
                                     static_cast<unsigned long long>(
                                         target.value()));
                        for (usize index = 0; index < 16; ++index) {
                            const auto value = memory.read_u64(
                                target.value() + index * sizeof(u64));
                            if (value.is_err()) break;
                            std::fprintf(stderr, " 0x%llx",
                                         static_cast<unsigned long long>(
                                             value.value()));
                        }
                        std::fputc('\n', stderr);
                    }
                }
            }
        }
        if (next == 0 || next == address) break;
        address = next;
    }
}

/// Swap a logical return sentinel on the guest stack for a real code address.
///
/// Vitreo's sentinels are magic values the interpreter compares RIP against;
/// 0xDEADC0DEFFFF0000 is not even a canonical address, so it can neither be
/// mapped nor jumped to. Native guest code genuinely executes its `ret`, so
/// the value on the stack has to be something executable: the shared sentinel
/// stub, which captures the guest register file and hands control back.
///
/// Only the frame this run owns is touched -- the return address at RSP --
/// and the caller still sees `cpu.rip == sentinel` on return, so nothing
/// above this layer learns that the substitution happened.
void substitute_return_sentinel(GuestMemory& memory, cpu::CpuState& cpu,
                                u64 sentinel) noexcept {
    const auto sp = static_cast<GuestAddr>(cpu.gpr.get64(4));
    const auto on_stack = memory.read_u64(sp);
    if (on_stack.is_ok() && on_stack.value() == sentinel) {
        (void)memory.write_u64(sp, sentinel == kProcessReturnSentinel
                                       ? cpu::x64::process_sentinel_return_address()
                                       : cpu::x64::sentinel_return_address());
    }
}

[[nodiscard]] bool env_flag(const char* name, bool dflt) noexcept {
    const char* v = std::getenv(name);
    if (v == nullptr) return dflt;
    return v[0] == '1' || v[0] == 'y' || v[0] == 'Y';
}

// ---------------------------------------------------------------------------
// CpuState <-> transfer block
//
// Under native execution the guest registers live in real hardware registers,
// and CpuState becomes a save area populated only at boundaries. These two
// functions are where that shift is made explicit.
// ---------------------------------------------------------------------------

void pack(cpu::CpuState& cpu, Native64Transfer& t) {
    cpu.materialize_lazy_flags();
    t.rax = cpu.gpr.get64(0);  t.rcx = cpu.gpr.get64(1);
    t.rdx = cpu.gpr.get64(2);  t.rbx = cpu.gpr.get64(3);
    t.rsp = cpu.gpr.get64(4);  t.rbp = cpu.gpr.get64(5);
    t.rsi = cpu.gpr.get64(6);  t.rdi = cpu.gpr.get64(7);
    t.r8  = cpu.gpr.get64(8);  t.r9  = cpu.gpr.get64(9);
    t.r10 = cpu.gpr.get64(10); t.r11 = cpu.gpr.get64(11);
    t.r12 = cpu.gpr.get64(12); t.r13 = cpu.gpr.get64(13);
    t.r14 = cpu.gpr.get64(14); t.r15 = cpu.gpr.get64(15);
    t.rip = cpu.rip;
    // Force the reserved-1 bit and drop TF: resuming with TF set would single
    // step the guest into a trap this backend has no handler for.
    t.flags = (cpu.flags.rflags | 0x2ull) & ~0x100ull;
}

void unpack(const Native64Transfer& t, cpu::CpuState& cpu) {
    cpu.gpr.set64(0, t.rax);  cpu.gpr.set64(1, t.rcx);
    cpu.gpr.set64(2, t.rdx);  cpu.gpr.set64(3, t.rbx);
    cpu.gpr.set64(4, t.rsp);  cpu.gpr.set64(5, t.rbp);
    cpu.gpr.set64(6, t.rsi);  cpu.gpr.set64(7, t.rdi);
    cpu.gpr.set64(8, t.r8);   cpu.gpr.set64(9, t.r9);
    cpu.gpr.set64(10, t.r10); cpu.gpr.set64(11, t.r11);
    cpu.gpr.set64(12, t.r12); cpu.gpr.set64(13, t.r13);
    cpu.gpr.set64(14, t.r14); cpu.gpr.set64(15, t.r15);
    cpu.rip = t.rip;
    cpu.flags.rflags = t.flags;
    // The hardware just produced these; nothing is pending.
    cpu.flag_op = cpu::CpuState::FlagOp::None;
    cpu.cf_overlay = 0;
    cpu.of_overlay = 0;
}

// ---------------------------------------------------------------------------
// Guest side
// ---------------------------------------------------------------------------

/// Shared between one guest thread and its servicer. Plain data: the guest
/// side may not allocate.
struct GuestControl {
    volatile bool stop{false};
    volatile bool setup_failed{false};
    u64 teb{0};
};

/// Service guest slices on a dedicated carrier while the host pumps events.
void guest_driver(GuestHostHop& hop, void* user) {
    auto* ctl = static_cast<GuestControl*>(user);
    const u64 host_gs_base = cpu::x64::current_gs_base();
    ctl->setup_failed = host_gs_base == 0;
    hop.guest_request();

    while (!ctl->stop && !ctl->setup_failed) {
        ctl->setup_failed =
            cpu::x64::enter(ctl->teb, host_gs_base) == Native64Exit::SetupFailed;
        hop.guest_request();
    }
    hop.guest_finish();
}

/// Guest-to-host round trips in this process. See VITREO_NATIVE64_HOP_STATS.
std::atomic<u64> g_hop_round_trips{0};

[[nodiscard]] bool hop_stats_enabled() noexcept {
    static const bool on =
        std::getenv("VITREO_NATIVE64_HOP_STATS") != nullptr;
    return on;
}

// ---------------------------------------------------------------------------
// Per-host-thread native64 state
//
// One GuestTebThread per guest thread, owned by the host thread that services
// it. Held in thread_local storage on the *host* side -- host threads still
// have TLS, which is the whole point of the split.
// ---------------------------------------------------------------------------
struct Native64Thread {
    GuestTebThread guest;
    GuestControl ctl;
    Native64Transfer* xfer{nullptr};
    u8* fx_image{nullptr};
    u64 teb{0};
    bool handshaken{false};
    cpu::x64::Native64PhaseWord inline_phase{cpu::x64::Native64Phase::Host};
    u32 inline_port{0};
    u64 host_gs_base{0};

    ~Native64Thread() {
        if (inline_port != 0) {
            cpu::x64::X64ExceptionBridge::unregister_inline_native64_thread(inline_port);
            return;
        }
        ctl.stop = true;
        // Release the parked guest thread so it can observe stop and leave.
        hop_release();
        (void)guest.wait_until_exited();
    }

    void hop_release() noexcept { guest.hop().host_complete(); }
};

thread_local Native64Thread* t_native64 = nullptr;
thread_local std::unique_ptr<Native64Thread> t_inline_native64;

/// The native64 thread serving the calling host thread, created on first use.
///
/// @param teb Guest TEB for this thread. Must be below 4GB: an LDT descriptor
///            base is 32 bits wide, and that is a placement rule for every
///            native64 guest thread rather than a property of the first one.
[[nodiscard]] Native64Thread* native64_thread_for_current(GuestMemory& memory,
                                                          u64 teb) {
    if (t_native64 != nullptr) return t_native64;

    if (teb == 0 || teb >= cpu::x64::kSegmentBaseLimit) {
        std::fprintf(stderr,
                     "[native64] TEB 0x%llx is not below 4GB; a segment "
                     "descriptor cannot reach it\n",
                     static_cast<unsigned long long>(teb));
        return nullptr;
    }
    u8* teb_host = memory.linear_host(static_cast<GuestAddr>(teb));
    if (teb_host == nullptr) {
        std::fprintf(stderr, "[native64] TEB 0x%llx has no host mapping\n",
                     static_cast<unsigned long long>(teb));
        return nullptr;
    }

    auto* st = new Native64Thread();
    st->teb = teb;
    st->xfer = Native64Transfer::at(teb_host);
    st->fx_image = teb_host + cpu::x64::kN64FxSave;
    st->ctl.teb = teb;
    cpu::x64::publish_gs_hooks(teb_host);

    // Cocoa's main thread remains available to service its normal signal and
    // event delivery while its paired guest carrier runs.
    if (g_inline_bridge_ready && !pthread_main_np() &&
        teb_host == reinterpret_cast<u8*>(teb) && cpu::x64::current_fs() == 0) {
        st->host_gs_base = cpu::x64::current_gs_base();
        if (st->host_gs_base != 0) {
            st->inline_port = cpu::x64::X64ExceptionBridge::register_inline_native64_thread(
                teb, st->inline_phase);
            if (st->inline_port != 0) {
                t_inline_native64.reset(st);
                t_native64 = st;
                static std::atomic<bool> reported{false};
                if (!reported.exchange(true, std::memory_order_relaxed)) {
                    std::fprintf(stderr, "[native64] inline boundary active on host workers\n");
                }
                return st;
            }
        }
    }

    if (st->guest.start(teb, &guest_driver, &st->ctl).is_err()) {
        delete st;
        return nullptr;
    }
    t_native64 = st;
    return st;
}

/// Why a run_until() stopped.
enum class Native64Stop { Sentinel, ProcessExit, ControlTransferred, Unresolved,
                          Unhandled, Fatal, Wedged };

[[nodiscard]] const char* native64_stop_name(Native64Stop stop) noexcept {
    switch (stop) {
        case Native64Stop::Sentinel: return "sentinel";
        case Native64Stop::ProcessExit: return "process-exit";
        case Native64Stop::ControlTransferred: return "control-transferred";
        case Native64Stop::Unresolved: return "unresolved";
        case Native64Stop::Unhandled: return "unhandled";
        case Native64Stop::Fatal: return "fatal";
        case Native64Stop::Wedged: return "wedged";
    }
    return "unknown";
}

/// Ring of the most recent thunk calls on this run, kept for the fault
/// diagnostics (VITREO_NATIVE64_FAULT_RING).
constexpr usize kFaultHistorySize = 64;
using Native64FaultHistory =
    std::array<std::pair<GuestAddr, GuestAddr>, kFaultHistorySize>;

/// First entry on this thread: wait for the carrier's liveness handshake
/// and confirm it can restore host GS. Returns false with @p stop set when
/// the thread cannot be entered.
[[nodiscard]] bool native64_handshake(Native64Thread& st, bool trace,
                                      Native64Stop& stop) {
    constexpr u64 kHandshakeTimeoutNs = 5'000'000'000ULL;
    if (st.guest.hop().host_wait(kHandshakeTimeoutNs) !=
        GuestHostHop::Wait::Request) {
        stop = Native64Stop::Wedged;
        return false;
    }
    if (st.ctl.setup_failed) {
        std::fprintf(stderr, "[native64] could not read the carrier's host GS base\n");
        stop = Native64Stop::Fatal;
        return false;
    }
    st.handshaken = true;
    if (trace) {
        std::fprintf(stderr, "[native64] guest thread live: teb=0x%llx mach=%u\n",
                     static_cast<unsigned long long>(st.teb), st.guest.mach_port());
    }
    return true;
}

/// One guest<->host round trip: publish the register file and last error,
/// release the guest, and wait for its next request. Returns false when the
/// guest thread did not come back with a request.
[[gnu::always_inline]] inline bool native64_hop_round_trip(cpu::CpuState& cpu,
                                                          Native64Thread& st) {
    static_assert(cpu::kFxImageBytes == cpu::x64::kN64FxSaveSize);
    pack(cpu, *st.xfer);
    // The stubs save and restore this hardware image. Marshal it through
    // CpuState so Windows thunks can consume XMM arguments, publish XMM
    // returns, and use the guest's floating-point control state.
    cpu::fx_image_save(cpu, st.fx_image, /*wide=*/true, /*xmm_count=*/16);
    // VITREO_NATIVE64_HOP_STATS: every Windows API call on this backend
    // costs a round trip to the guest's dedicated FS-carrier thread,
    // because that thread's GS is swapped and it cannot call libc. The
    // ARM backend calls the same thunk inline. Counting the trips is the
    // only way to tell an emulation-cost problem from a latency one.
    // The guest now services GetLastError/SetLastError out of its own TEB,
    // so the TEB and the host's thread_local must agree across every
    // boundary. Only one side runs at a time, so a plain copy is enough.
    {
        auto* teb_bytes = reinterpret_cast<u8*>(st.xfer) -
                          cpu::x64::kN64BlockBegin;
        std::memcpy(teb_bytes + cpu::x64::kTebLastErrorValue,
                    &winapi::g_last_error, sizeof(u32));
    }
    {
        const u64 trips =
            g_hop_round_trips.fetch_add(1, std::memory_order_relaxed) + 1;
        if (hop_stats_enabled() && (trips % 250000ULL) == 0) {
            std::fprintf(stderr,
                         "[native64-hops] pid=%d round_trips=%llu\n",
                         static_cast<int>(::getpid()),
                         static_cast<unsigned long long>(trips));
            std::fflush(stderr);
        }
    }
    if (st.inline_port != 0) {
        if (cpu::x64::enter_inline(st.teb, st.host_gs_base, st.inline_phase) ==
            Native64Exit::SetupFailed) {
            std::fprintf(stderr, "[native64] could not establish inline guest GS boundary\n");
            return false;
        }
    } else {
        st.guest.hop().host_complete();
        if (st.guest.hop().host_wait(0) != GuestHostHop::Wait::Request) {
            return false;
        }
        if (st.ctl.setup_failed) {
            std::fprintf(stderr, "[native64] could not establish carrier guest GS boundary\n");
            return false;
        }
    }

    cpu::fx_image_restore_registers(cpu, st.fx_image, /*wide=*/true,
                                    /*xmm_count=*/16);
    {
        const auto* teb_bytes = reinterpret_cast<const u8*>(st.xfer) -
                                cpu::x64::kN64BlockBegin;
        std::memcpy(&winapi::g_last_error,
                    teb_bytes + cpu::x64::kTebLastErrorValue, sizeof(u32));
    }
    return true;
}

/// VITREO_NATIVE64_FAULT_RING: everything known at a first-chance fault.
void dump_native64_first_chance_fault(cpu::CpuState& cpu, GuestMemory& memory,
                                      winapi::ThunkRegistry& thunk_registry,
                                      winapi::ProcessManager& process_mgr,
                                      Native64Thread& st,
                                      const Native64FaultHistory& fault_history,
                                      usize fault_history_count) {
    const auto* modules = process_mgr.module_manager();
    const auto fault_module = modules != nullptr
        ? modules->module_for_address(cpu.rip)
        : winapi::ModuleManager::ModuleAtAddr{};
    std::fprintf(
        stderr,
        "[native64-fault] first-chance status=0x%08x "
        "rip=0x%llx address=0x%llx write=%u "
        "rax=0x%llx rcx=0x%llx rdx=0x%llx r8=0x%llx "
        "r9=0x%llx rsp=0x%llx module=%s rva=0x%x\n",
        static_cast<unsigned>(st.xfer->fault_status),
        static_cast<unsigned long long>(cpu.rip),
        static_cast<unsigned long long>(st.xfer->fault_address),
        static_cast<unsigned>(st.xfer->fault_write),
        static_cast<unsigned long long>(cpu.gpr.get64(0)),
        static_cast<unsigned long long>(cpu.gpr.get64(1)),
        static_cast<unsigned long long>(cpu.gpr.get64(2)),
        static_cast<unsigned long long>(cpu.gpr.get64(8)),
        static_cast<unsigned long long>(cpu.gpr.get64(9)),
        static_cast<unsigned long long>(cpu.gpr.get64(4)),
        fault_module.info != nullptr
            ? fault_module.info->path.c_str() : "<none>",
        fault_module.rva);
    // The four argument registers alone have repeatedly proved
    // too narrow: a bogus `this` usually arrives in a
    // callee-saved register several frames up. Print the whole
    // file so one repro carries the whole picture.
    std::fprintf(
        stderr,
        "[native64-fault] gpr rbx=0x%llx rsp=0x%llx rbp=0x%llx "
        "rsi=0x%llx rdi=0x%llx r10=0x%llx r11=0x%llx r12=0x%llx "
        "r13=0x%llx r14=0x%llx r15=0x%llx\n",
        static_cast<unsigned long long>(cpu.gpr.get64(3)),
        static_cast<unsigned long long>(cpu.gpr.get64(4)),
        static_cast<unsigned long long>(cpu.gpr.get64(5)),
        static_cast<unsigned long long>(cpu.gpr.get64(6)),
        static_cast<unsigned long long>(cpu.gpr.get64(7)),
        static_cast<unsigned long long>(cpu.gpr.get64(10)),
        static_cast<unsigned long long>(cpu.gpr.get64(11)),
        static_cast<unsigned long long>(cpu.gpr.get64(12)),
        static_cast<unsigned long long>(cpu.gpr.get64(13)),
        static_cast<unsigned long long>(cpu.gpr.get64(14)),
        static_cast<unsigned long long>(cpu.gpr.get64(15)));
    // "module=<none>" leaves the three diagnoses that matter
    // indistinguishable: unmapped, mapped but not executable, or
    // executable holding the wrong bytes. Name the region and
    // show what is actually there.
    {
        const auto fault_at =
            static_cast<GuestAddr>(st.xfer->fault_address);
        GuestAddr region_base = 0;
        usize region_size = 0;
        MemoryProtection region_prot{};
        if (memory.query_region(fault_at, region_base, region_size,
                                region_prot)) {
            std::fprintf(
                stderr,
                "[native64-fault] region base=0x%llx size=0x%zx "
                "prot=0x%x exec=%d\n",
                static_cast<unsigned long long>(region_base),
                region_size,
                static_cast<unsigned>(region_prot),
                memory.has_protection(fault_at, 1,
                                      MemoryProtection::Execute)
                    ? 1 : 0);
            std::fprintf(stderr, "[native64-fault] bytes @0x%llx:",
                         static_cast<unsigned long long>(fault_at));
            for (usize i = 0; i < 16; ++i) {
                const auto b = memory.read_u8(fault_at + i);
                if (b.is_err()) { std::fprintf(stderr, " ??"); break; }
                std::fprintf(stderr, " %02x",
                             static_cast<unsigned>(b.value()));
            }
            std::fprintf(stderr, "\n");
        } else {
            std::fprintf(stderr,
                         "[native64-fault] region: UNMAPPED "
                         "(next mapped base=0x%llx)\n",
                         static_cast<unsigned long long>(
                             memory.next_region_base(fault_at)));
        }
    }
    dump_native64_pointer_chain(memory);
    dump_native64_tls_chain(memory, cpu);
    for (usize offset = 0; offset < 16; ++offset) {
        const auto value = memory.read_u64(
            static_cast<GuestAddr>(cpu.gpr.get64(4)) +
            offset * sizeof(u64));
        if (value.is_err()) break;
        const auto frame_module = modules != nullptr
            ? modules->module_for_address(value.value())
            : winapi::ModuleManager::ModuleAtAddr{};
        std::fprintf(
            stderr,
            "[native64-fault] frame[+0x%zx]=0x%llx "
            "module=%s rva=0x%x\n",
            offset * sizeof(u64),
            static_cast<unsigned long long>(value.value()),
            frame_module.info != nullptr
                ? frame_module.info->path.c_str() : "<none>",
        frame_module.rva);
    }
    const usize retained =
        std::min(fault_history_count, kFaultHistorySize);
    const usize first = fault_history_count - retained;
    std::fprintf(stderr,
                 "[native64-fault] teb=0x%llx retained_thunks=%zu\n",
                 static_cast<unsigned long long>(
                     cpu.seg.gs_desc.base),
                 retained);
    for (usize index = first; index < fault_history_count;
         ++index) {
        const auto [thunk, caller] =
            fault_history[index % kFaultHistorySize];
        std::fprintf(
            stderr, "[native64-fault] prior-thunk[-%zu] "
            "0x%llx caller=0x%llx %s\n",
            fault_history_count - index,
            static_cast<unsigned long long>(thunk),
            static_cast<unsigned long long>(caller),
            thunk_registry.resolve_name(thunk).c_str());
    }
}

/// VITREO_NATIVE64_FAULT_RING: the guest state at a fault no handler took.
void dump_native64_unhandled_fault(cpu::CpuState& cpu, GuestMemory& memory,
                                   winapi::ThunkRegistry& thunk_registry,
                                   winapi::ProcessManager& process_mgr,
                                   const Native64FaultHistory& fault_history,
                                   usize fault_history_count) {
    GuestAddr region_base = 0;
    usize region_size = 0;
    MemoryProtection region_protection =
        MemoryProtection::None;
    const bool has_region = memory.query_region(
        cpu.rip, region_base, region_size,
        region_protection);
    const auto* modules = process_mgr.module_manager();
    const auto module = modules != nullptr
        ? modules->module_for_address(cpu.rip)
        : winapi::ModuleManager::ModuleAtAddr{};
    std::fprintf(
        stderr,
        "[native64-fault] rip=0x%llx rsp=0x%llx "
        "rax=0x%llx rcx=0x%llx rdx=0x%llx r8=0x%llx "
        "r9=0x%llx\n",
        static_cast<unsigned long long>(cpu.rip),
        static_cast<unsigned long long>(cpu.gpr.get64(4)),
        static_cast<unsigned long long>(cpu.gpr.get64(0)),
        static_cast<unsigned long long>(cpu.gpr.get64(1)),
        static_cast<unsigned long long>(cpu.gpr.get64(2)),
        static_cast<unsigned long long>(cpu.gpr.get64(8)),
        static_cast<unsigned long long>(cpu.gpr.get64(9)));
    std::fprintf(
        stderr,
        "[native64-fault] rbx=0x%llx rbp=0x%llx "
        "rsi=0x%llx rdi=0x%llx r12=0x%llx r13=0x%llx "
        "r14=0x%llx r15=0x%llx\n",
        static_cast<unsigned long long>(cpu.gpr.get64(3)),
        static_cast<unsigned long long>(cpu.gpr.get64(5)),
        static_cast<unsigned long long>(cpu.gpr.get64(6)),
        static_cast<unsigned long long>(cpu.gpr.get64(7)),
        static_cast<unsigned long long>(cpu.gpr.get64(12)),
        static_cast<unsigned long long>(cpu.gpr.get64(13)),
        static_cast<unsigned long long>(cpu.gpr.get64(14)),
        static_cast<unsigned long long>(cpu.gpr.get64(15)));
    std::fprintf(
        stderr,
        "[native64-fault] region=%s base=0x%llx size=0x%zx "
        "prot=0x%x module=%s rva=0x%x\n",
        has_region ? "mapped" : "unmapped",
        static_cast<unsigned long long>(region_base),
        region_size,
        static_cast<unsigned>(region_protection),
        module.info != nullptr ? module.info->path.c_str()
                               : "<none>",
        module.rva);
    std::fprintf(stderr, "[native64-fault] bytes:");
    for (usize offset = 0; offset < 16; ++offset) {
        const auto byte = memory.read_u8(cpu.rip + offset);
        if (byte.is_err()) break;
        std::fprintf(stderr, " %02x",
                     static_cast<unsigned>(byte.value()));
    }
    std::fputc('\n', stderr);
    const usize retained =
        std::min(fault_history_count, kFaultHistorySize);
    const usize first = fault_history_count - retained;
    for (usize offset = 0; offset < 12; ++offset) {
        const GuestAddr address =
            static_cast<GuestAddr>(cpu.gpr.get64(4)) +
            offset * sizeof(u64);
        const auto value = memory.read_u64(address);
        if (value.is_err()) break;
        std::fprintf(
            stderr,
            "[native64-fault] stack[+0x%zx]=0x%llx\n",
            offset * sizeof(u64),
            static_cast<unsigned long long>(value.value()));
    }
    for (usize index = first; index < fault_history_count;
         ++index) {
        const auto [thunk, caller] =
            fault_history[index % kFaultHistorySize];
        std::fprintf(
            stderr, "[native64-fault] thunk[-%zu] "
            "0x%llx caller=0x%llx %s\n",
            fault_history_count - index,
            static_cast<unsigned long long>(thunk),
            static_cast<unsigned long long>(caller),
            thunk_registry.resolve_name(thunk).c_str());
    }
}

/// A guest fault exit. Returns true when the guest resumes, false with
/// @p stop set when the run ends.
[[nodiscard]] bool handle_native64_fault(cpu::CpuState& cpu, GuestMemory& memory,
                                         winapi::ThunkRegistry& thunk_registry,
                                         winapi::ProcessManager& process_mgr,
                                         Native64Thread& st,
                                         const Native64FaultHistory& fault_history,
                                         usize fault_history_count,
                                         bool fault_history_enabled,
                                         Native64Stop& stop) {
    if (fault_history_enabled) {
        dump_native64_first_chance_fault(cpu, memory, thunk_registry,
                                         process_mgr, st, fault_history,
                                         fault_history_count);
    }
    // Same dispatch the interpreter runs, so a guest's __try/__except
    // and vectored handlers behave identically on both backends.
    if (!dispatch_guest_fault_native(
            cpu, memory, thunk_registry, process_mgr,
            static_cast<u32>(st.xfer->fault_status),
            st.xfer->fault_address,
            st.xfer->fault_write != 0)) {
        if (fault_history_enabled) {
            dump_native64_unhandled_fault(cpu, memory, thunk_registry,
                                          process_mgr, fault_history,
                                          fault_history_count);
        }
        // An unhandled exception ends the process, so this is the
        // last chance to see what the guest was doing. The ring is
        // opt-in (VITREO_HOSTCALL_RING) and says nothing otherwise.
        vitreo::diagnostics::dump_hostcalls(
            "native64-unhandled-exception");
        std::fprintf(stderr,
                     "[native64] unhandled guest exception 0x%08x at "
                     "0x%llx (fault addr 0x%llx)\n",
                     static_cast<unsigned>(st.xfer->fault_status),
                     static_cast<unsigned long long>(cpu.rip),
                     static_cast<unsigned long long>(
                         st.xfer->fault_address));
        stop = Native64Stop::Unhandled;
        return false;
    }
    if (process_mgr.has_exited()) {
        stop = Native64Stop::ProcessExit;
        return false;
    }
    return true;
}

/// Trace line for one dispatched thunk: its arguments, result and the
/// callee-saved registers it must have preserved.
void trace_native64_thunk_result(const std::string& traced_name, u64 arg0,
                                 u64 arg2, u64 arg3, cpu::CpuState& cpu,
                                 u64 traced_caller, u64 traced_rbx,
                                 u64 traced_rdi) {
    std::fprintf(stderr,
                 "[native64]   %s(0x%llx, 0x%llx, 0x%llx) -> 0x%llx "
                 "resume=0x%llx caller=0x%llx teb=0x%llx "
                 "rbx=0x%llx->0x%llx rdi=0x%llx->0x%llx\n",
                 traced_name.c_str(),
                 static_cast<unsigned long long>(arg0),
                 static_cast<unsigned long long>(arg2),
                 static_cast<unsigned long long>(arg3),
                 static_cast<unsigned long long>(cpu.gpr.get64(0)),
                 static_cast<unsigned long long>(cpu.rip),
                 static_cast<unsigned long long>(traced_caller),
                 static_cast<unsigned long long>(cpu.seg.gs_desc.base),
                 static_cast<unsigned long long>(traced_rbx),
                 static_cast<unsigned long long>(cpu.gpr.get64(3)),
                 static_cast<unsigned long long>(traced_rdi),
                 static_cast<unsigned long long>(cpu.gpr.get64(7)));
}

/// A thunk returned with an exception pending (RaiseException). Returns true
/// when the guest resumes where the handler chose, false with @p stop set.
[[nodiscard]] bool dispatch_native64_pending_raise(
    cpu::CpuState& cpu, GuestMemory& memory,
    winapi::ThunkRegistry& thunk_registry,
    winapi::ProcessManager& process_mgr, Native64Stop& stop) {
    const u32 raise_code = cpu.pending_raise.code;
    if (!dispatch_pending_raise_native(cpu, memory, thunk_registry,
                                       process_mgr)) {
        if (process_mgr.has_exited()) {
            stop = Native64Stop::ProcessExit;
            return false;
        }
        vitreo::diagnostics::dump_hostcalls(
            "native64-unhandled-raise");
        std::fprintf(stderr,
                     "[native64] unhandled raised exception 0x%08x "
                     "(return 0x%llx)\n",
                     raise_code,
                     static_cast<unsigned long long>(cpu.rip));
        stop = Native64Stop::Unhandled;
        return false;
    }
    if (process_mgr.has_exited()) {
        stop = Native64Stop::ProcessExit;
        return false;
    }
    return true;
}

/// Drive the guest until it reaches @p sentinel, the process exits, or a thunk
/// cannot be dispatched.
///
/// The guest thread is left parked in `guest_request()` on return, so the next
/// call resumes the same thread with the same stack.
[[nodiscard]] Native64Stop run_until(cpu::CpuState& cpu,
                                     GuestMemory& memory,
                                     winapi::ThunkRegistry& thunk_registry,
                                     winapi::ProcessManager& process_mgr,
                                     Native64Thread& st,
                                     u64 sentinel,
                                     EventPumpCallback event_pump,
                                     u64* thunks_out,
                                     bool trace,
                                     int callback_level = -1) {
    winapi::Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);
    auto suspend_guard = winapi::ThreadSuspendRegistry::instance().publish(
        winapi::ThreadManager::get_current_thread_id_static(), &cpu);
    std::array<std::pair<GuestAddr, GuestAddr>, kFaultHistorySize>
        fault_history{};
    usize fault_history_count = 0;
    static const bool fault_history_enabled =
        switches::runtime_execution::native64_fault_ring.enabled();
    static const char* const trace_thunk_filter =
        switches::runtime_execution::native64_trace_thunk.c_str();
    static const char* const trace_after_filter =
        switches::runtime_execution::native64_trace_after_thunk.c_str();
    static const u32 trace_after_count = [] {
        const char* configured =
            switches::runtime_execution::native64_trace_after_count.c_str();
        if (configured == nullptr || *configured == '\0') return 32u;
        const unsigned long parsed = std::strtoul(configured, nullptr, 0);
        return static_cast<u32>(std::min(parsed, 1024ul));
    }();
    u32 trace_after_remaining = 0;

    if (!st.handshaken) {
        Native64Stop stop{};
        if (st.inline_port == 0 && !native64_handshake(st, trace, stop)) return stop;
        // Start with the Win64 control words published in the TEB, before
        // the first software-to-hardware transfer overwrites the image.
        cpu::fx_image_restore_registers(cpu, st.fx_image, /*wide=*/true,
                                        /*xmm_count=*/16);
        st.handshaken = true;
    }

    substitute_return_sentinel(memory, cpu, sentinel);

    u64 pumps = 0;
    for (;;) {
        if (callback_level >= 0 && callback_level_being_left(callback_level)) {
            return Native64Stop::ControlTransferred;
        }
        if (!native64_hop_round_trip(cpu, st)) {
            return Native64Stop::Wedged;
        }

        const auto why = static_cast<Native64Exit>(st.xfer->reason);
        unpack(*st.xfer, cpu);

        // TerminateThread: leave guest code at the next host hop, matching
        // the interpreter/callback loops. A target that never thunks is still
        // interrupted by ntsync::interrupt_thread when it is parked in a wait.
        suspend_guard.checkpoint();
        if (suspend_guard.terminate_requested()) {
            cpu.rip = sentinel;
            return Native64Stop::Sentinel;
        }

        if (why == Native64Exit::ReturnedToSentinel || cpu.rip == sentinel) {
            cpu.rip = sentinel;
            return Native64Stop::Sentinel;
        }
        if (why == Native64Exit::Fault) {
            Native64Stop stop{};
            if (!handle_native64_fault(cpu, memory, thunk_registry, process_mgr,
                                       st, fault_history, fault_history_count,
                                       fault_history_enabled, stop)) {
                return stop;
            }
            continue;
        }
        if (why != Native64Exit::ThunkCall) {
            return Native64Stop::Fatal;
        }

        if (thunks_out) ++*thunks_out;
        if (fault_history_enabled) {
            const auto caller = memory.read_u64(
                static_cast<GuestAddr>(cpu.gpr.get64(4)));
            fault_history[fault_history_count % kFaultHistorySize] = {
                static_cast<GuestAddr>(cpu.rip), caller.value_or(0)};
            ++fault_history_count;
        }
        if (trace && thunks_out != nullptr && *thunks_out <= 5000) {
            std::fprintf(stderr, "[native64] thunk #%llu @0x%llx %s\n",
                         static_cast<unsigned long long>(*thunks_out),
                         static_cast<unsigned long long>(cpu.rip),
                         thunk_registry.resolve_name(
                             static_cast<GuestAddr>(cpu.rip)).c_str());
        }

        const std::string traced_name =
            (trace || (trace_thunk_filter != nullptr &&
                       *trace_thunk_filter != '\0') ||
             (trace_after_filter != nullptr && *trace_after_filter != '\0'))
                ? thunk_registry.resolve_name(static_cast<GuestAddr>(cpu.rip))
                : std::string{};
        const bool direct_trace_match = trace_thunk_filter != nullptr &&
            *trace_thunk_filter != '\0' &&
            traced_name.find(trace_thunk_filter) != std::string::npos;
        if (trace_after_filter != nullptr && *trace_after_filter != '\0' &&
            traced_name.find(trace_after_filter) != std::string::npos) {
            trace_after_remaining = trace_after_count;
        }
        const bool trace_this_thunk = direct_trace_match ||
            trace_after_remaining != 0;
        const u64 traced_caller = trace_this_thunk
            ? memory.read_u64(static_cast<GuestAddr>(cpu.gpr.get64(4)))
                  .value_or(0)
            : 0;
        const u64 traced_rbx = cpu.gpr.get64(3);
        const u64 traced_rdi = cpu.gpr.get64(7);
        const u64 arg0 = cpu.gpr.get64(1);   // RCX
        const u64 arg2 = cpu.gpr.get64(2);   // RDX
        const u64 arg3 = cpu.gpr.get64(8);   // R8

        const auto d = dispatch_api_thunk_native(
            cpu, memory, thunk_registry, marshaler, suspend_guard);

        if (trace || trace_this_thunk) {
            trace_native64_thunk_result(traced_name, arg0, arg2, arg3, cpu,
                                        traced_caller, traced_rbx, traced_rdi);
        }
        if (trace_after_remaining != 0) --trace_after_remaining;
        if (d == NativeThunkDispatch::Unresolved) return Native64Stop::Unresolved;
        if (d == NativeThunkDispatch::Fatal) return Native64Stop::Fatal;

        // ExitProcess and friends are noreturn: the handler has already torn
        // the process down and the guest's return address points at the int3
        // the CRT parks after such a call. Resuming would execute it.
        if (process_mgr.has_exited()) return Native64Stop::ProcessExit;

        // Resume transfers within this callback. An unwind can also leave
        // the level, in which case its enclosing dispatcher takes over.
        if (d == NativeThunkDispatch::ControlTransferred) {
            if (callback_level < 0) return Native64Stop::ControlTransferred;
            switch (continue_control_transfer_native(
                cpu, memory, thunk_registry, process_mgr, callback_level)) {
                case NativeTransferAction::Resume:
                    continue;
                case NativeTransferAction::LeaveLevel:
                    return Native64Stop::ControlTransferred;
                case NativeTransferAction::Exit:
                    return Native64Stop::ProcessExit;
                case NativeTransferAction::Unhandled:
                    return Native64Stop::Unhandled;
            }
        }

        // RaiseException (a C++ throw, the MSVC thread-name exception, ...)
        // returns with the exception pending and RIP still at its gateway:
        // resuming there executes the guard INT3. Dispatch it the way the
        // interpreter does, then resume wherever the handler chose.
        if (cpu.pending_raise.active) {
            Native64Stop stop{};
            if (!dispatch_native64_pending_raise(cpu, memory, thunk_registry,
                                                 process_mgr, stop)) {
                return stop;
            }
            continue;
        }

        if (event_pump && (++pumps & 0x3FFu) == 0) event_pump();
    }
}

} // namespace

bool native64_wanted() noexcept {
    // Native64 has guest-thread/callback and first-chance fault dispatch. CPUID
    // deliberately reports the real Intel CPU (documented in the backend
    // contract), because these instructions execute on that CPU. Keep the
    // environment switch as an explicit diagnostic opt-out, but do not make
    // every Win64 process silently fall back to the interpreter by default.
    return switches::runtime_execution::native64.read_now();
}

bool native64_is_prepared() noexcept { return g_prepared; }


void native64_report_hop_stats(const char* when) noexcept {
    if (std::getenv("VITREO_NATIVE64_HOP_STATS") == nullptr) return;
    std::fprintf(stderr, "[native64-hops] %s pid=%d round_trips=%llu\n",
                 when, static_cast<int>(::getpid()),
                 static_cast<unsigned long long>(
                     g_hop_round_trips.load(std::memory_order_relaxed)));
    std::fflush(stderr);
}

/// Registry the installed dispatch-alias resolver reads. Set once by
/// native64_prepare, before any guest thread can fault.
std::atomic<const winapi::ThunkRegistry*> g_alias_registry{nullptr};

VoidResult native64_prepare(GuestMemory& memory,
                            winapi::ThunkRegistry& thunk_registry) {
    if (g_prepared) return VoidResult::ok();

    const GuestAddr thunk_base = thunk_registry.thunk_base();
    if (thunk_base == 0) {
        std::fprintf(stderr, "[native64] no thunk region\n");
        return VoidResult::err(Error::InvalidArgument);
    }

    // The fault bridge lives in core/ and must not reach into winapi/, so the
    // registry lookup is installed from here instead. One registry per
    // process; the guest address space it names is this one.
    g_alias_registry.store(&thunk_registry, std::memory_order_release);
    cpu::x64::native64_set_dispatch_alias_resolver(
        [](u64 rip) noexcept -> u64 {
            const auto* registry =
                g_alias_registry.load(std::memory_order_acquire);
            return registry != nullptr
                ? static_cast<u64>(registry->alias_dispatch_gateway(
                      static_cast<GuestAddr>(rip)))
                : 0;
        });
    cpu::x64::native64_set_service_resolver(
        [](u32 service_id) noexcept -> u64 {
            const auto* registry =
                g_alias_registry.load(std::memory_order_acquire);
            if (registry == nullptr ||
                service_id > std::numeric_limits<u16>::max()) {
                return 0;
            }
            const auto thunk = registry->get_thunk_address(
                "ntdll.dll", static_cast<u16>(service_id));
            return thunk.is_ok() ? static_cast<u64>(thunk.value()) : 0;
        });

    (void)memory.protect_region(thunk_base, cpu::x64::kN64ThunkRegionMapSize,
                                MemoryProtection::ReadWrite);
    u8* host = memory.linear_host(thunk_base);
    if (host == nullptr) {
        std::fprintf(stderr, "[native64] thunk region has no host mapping\n");
        return VoidResult::err(Error::OutOfMemory);
    }
    for (u32 off = 0; off < cpu::x64::kN64ThunkRegionMapSize; off += 16) {
        cpu::x64::emit_thunk_stub(host + off);
    }

    // AMD64 CFG dispatch is not an ordinary API call. The Windows loader's
    // fallback contract takes the guarded target in RAX and tail-jumps to it.
    // Keeping this one slot native avoids a guest/host round trip on every
    // C++ virtual/indirect call while preserving the original CALL's return
    // address and all final-target argument registers.
    const auto guard_dispatch = thunk_registry.get_thunk_address(
        "vitreo-cfg.dll", "__guard_dispatch_icall");
    if (guard_dispatch.is_err() || guard_dispatch.value() < thunk_base ||
        guard_dispatch.value() + cpu::x64::thunk_stub_size() >
            thunk_base + cpu::x64::kN64ThunkRegionMapSize) {
        std::fprintf(stderr, "[native64] no valid CFG dispatch thunk\n");
        return VoidResult::err(Error::NotFound);
    }
    cpu::x64::emit_guard_dispatch_stub(
        host + static_cast<usize>(guard_dispatch.value() - thunk_base));
    // GetLastError/SetLastError are just TEB.LastErrorValue on Windows, and
    // FS already carries the guest TEB here, so the guest can service them
    // itself. Measured on launcher startup: those two were ~2.1M calls against
    // 2,061,916 total guest<->host round trips, i.e. essentially all of them.
    // Every trip is two context switches, which is why the Intel backend
    // loaded that launcher 5.8x slower than ARM despite running guest code
    // natively.
    const auto emit_teb_last_error = [&](const char* name, bool getter) {
        const auto slot = thunk_registry.get_thunk_address("kernel32.dll", name);
        if (slot.is_err() || slot.value() < thunk_base ||
            slot.value() + 9u > thunk_base + cpu::x64::kN64ThunkRegionMapSize) {
            std::fprintf(stderr,
                         "[native64] no valid thunk slot for %s; it keeps the "
                         "round-trip path\n", name);
            return;
        }
        u8* at = host + static_cast<usize>(slot.value() - thunk_base);
        if (getter) cpu::x64::emit_get_last_error_stub(at);
        else        cpu::x64::emit_set_last_error_stub(at);
    };
    emit_teb_last_error("GetLastError", true);
    emit_teb_last_error("SetLastError", false);

    // GetCurrentThreadId and the uncontended exclusive SRW lock operations are
    // likewise served inside the guest thread. Measured on an idle Chromium
    // renderer: TryAcquire/ReleaseSRWLockExclusive ~24,000 and
    // GetCurrentThreadId ~2,900 of ~34,000 calls/s, each otherwise a full
    // guest<->host thread round trip. The SRW bodies implement srw_word's
    // in-word protocol exactly and hop for everything else (contention,
    // waiters, recursion tolerance, unusual pointers).
    const auto slot_of = [&](const char* name) -> GuestAddr {
        const auto slot = thunk_registry.get_thunk_address("kernel32.dll", name);
        if (slot.is_err() || slot.value() < thunk_base ||
            slot.value() + 16u > thunk_base + cpu::x64::kN64ThunkRegionMapSize) {
            std::fprintf(stderr,
                         "[native64] no valid thunk slot for %s; it keeps the "
                         "round-trip path\n", name);
            return 0;
        }
        return slot.value();
    };
    if (const GuestAddr slot = slot_of("GetCurrentThreadId")) {
        cpu::x64::emit_get_current_thread_id_stub(
            host + static_cast<usize>(slot - thunk_base));
    }
    {
        static u8* bodies = nullptr;
        if (bodies == nullptr) {
            void* page = ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANON, -1, 0);
            bodies = page == MAP_FAILED ? nullptr : static_cast<u8*>(page);
        }
        const GuestAddr try_slot = slot_of("TryAcquireSRWLockExclusive");
        const GuestAddr rel_slot = slot_of("ReleaseSRWLockExclusive");
        if (bodies != nullptr && try_slot != 0 && rel_slot != 0) {
            (void)::mprotect(bodies, 4096, PROT_READ | PROT_WRITE);
            const void* recursion = winapi::srw_word::threads_with_recursion();
            u8* try_body = bodies;
            u8* rel_body = bodies + 256;
            (void)cpu::x64::emit_srw_try_acquire_exclusive_body(
                try_body, try_slot + 8, recursion);
            (void)cpu::x64::emit_srw_release_exclusive_body(
                rel_body, rel_slot + 8, recursion);
            (void)::mprotect(bodies, 4096, PROT_READ | PROT_EXEC);
            cpu::x64::emit_absolute_jump(
                host + static_cast<usize>(try_slot - thunk_base),
                reinterpret_cast<u64>(try_body));
            cpu::x64::emit_absolute_jump(
                host + static_cast<usize>(rel_slot - thunk_base),
                reinterpret_cast<u64>(rel_body));
        } else {
            std::fprintf(stderr,
                         "[native64] SRW stubs not installed; SRW calls keep "
                         "the round-trip path\n");
        }
    }

    (void)memory.protect_region(thunk_base, cpu::x64::kN64ThunkRegionMapSize,
                                MemoryProtection::ReadExecute);

    // Deliberately no install_guest_crt_accelerators() here, unlike
    // native32_prepare. The accelerators emit 32-bit x86 and reach the TEB
    // through fs:[0x24]/fs:[0], which is the 32-bit TEB layout; run.cpp gates
    // them on !pe.is_64bit for that reason. Re-applying them here sends the
    // guest into the 0xCC fill. Reproduced: a launcher died 22 thunks in at a
    // wild thunk-region address, the same shape as the 64-bit helper failure
    // recorded at that gate.
    if (std::getenv("VITREO_NATIVE64_HOP_STATS") != nullptr) {
        static const int armed = std::atexit([] {
            std::fprintf(stderr,
                         "[native64-hops] pid=%d round_trips=%llu\n",
                         static_cast<int>(::getpid()),
                         static_cast<unsigned long long>(
                             g_hop_round_trips.load(
                                 std::memory_order_relaxed)));
            std::fflush(stderr);
        });
        (void)armed;
    }
    if (switches::runtime_execution::native64_inline.enabled()) {
        g_inline_bridge_ready = cpu::x64::X64ExceptionBridge::start().is_ok();
        if (!g_inline_bridge_ready) {
            std::fprintf(stderr, "[native64] inline exception bridge unavailable; using carriers\n");
        }
    }
    g_prepared = true;
    std::fprintf(stderr, "[native64] guest GS boundary and native thunks ready\n");
    return VoidResult::ok();
}

RunResult run_native64_loop(cpu::CpuState& cpu,
                            GuestMemory& memory,
                            winapi::ThunkRegistry& thunk_registry,
                            winapi::ProcessManager& process_mgr,
                            const RunConfig& config,
                            EventPumpCallback event_pump) {
    (void)config;
    RunResult result{};
    const bool trace = env_flag("VITREO_NATIVE64_TRACE", false);

    Native64Thread* st =
        native64_thread_for_current(memory, cpu.seg.gs_desc.base);
    if (st == nullptr) {
        result.exit_code = 1;
        result.error_message = "native64 thread setup failed";
        return result;
    }

    if (trace) {
        std::fprintf(stderr,
                     "[native64] entering guest: rip=0x%llx rsp=0x%llx "
                     "teb=0x%llx tid=%u\n",
                     static_cast<unsigned long long>(cpu.rip),
                     static_cast<unsigned long long>(cpu.gpr.get64(4)),
                     static_cast<unsigned long long>(st->teb),
                     winapi::ThreadManager::get_current_thread_id_static());
    }

    u64 thunks = 0;
    Native64Stop stop =
        run_until(cpu, memory, thunk_registry, process_mgr, *st,
                  kProcessReturnSentinel, event_pump, &thunks, trace);
    // The top level has no enclosing dispatcher to own a control transfer:
    // it is that dispatcher. RtlUserThreadStart into an entry point (how a
    // launcher that injects a DLL into a suspended child resumes it), a
    // top-level unwind or a longjmp all continue where they put the CPU, as
    // the interpreter's top-level loop does.
    while (stop == Native64Stop::ControlTransferred) {
        const auto action = continue_control_transfer_native(
            cpu, memory, thunk_registry, process_mgr);
        if (action == NativeTransferAction::Exit) {
            stop = Native64Stop::ProcessExit;
            break;
        }
        if (action == NativeTransferAction::Unhandled) {
            stop = Native64Stop::Unhandled;
            break;
        }
        stop = run_until(cpu, memory, thunk_registry, process_mgr, *st,
                         kProcessReturnSentinel, event_pump, &thunks, trace);
    }
    result.instructions_executed = thunks;

    switch (stop) {
        case Native64Stop::ProcessExit:
            result.exit_code = static_cast<int>(process_mgr.exit_code());
            result.success = true;
            return result;
        case Native64Stop::Sentinel:
            result.exit_code =
                static_cast<int>(cpu.gpr.get64(0) & 0xFFFFFFFFull);
            result.success = true;
            return result;
        case Native64Stop::Unresolved:
            result.exit_code = -1;
            result.error_message =
                "Unresolved API call at thunk address 0x" +
                std::to_string(cpu.rip);
            return result;
        case Native64Stop::Wedged:
            result.exit_code = 1;
            result.error_message = "native64 guest thread wedged";
            return result;
        case Native64Stop::Unhandled:
            result.exit_code = -1;
            result.error_message = "unhandled guest exception";
            return result;
        case Native64Stop::ControlTransferred:
            result.exit_code = -1;
            result.error_message =
                "native64 control transfer escaped its dispatcher";
            return result;
        case Native64Stop::Fatal:
            break;
    }
    result.exit_code = -1;
    result.error_message = "native64 guest stopped without a handler";
    return result;
}

bool native64_run_until_sentinel(cpu::CpuState& cpu,
                                 GuestMemory& memory,
                                 winapi::ThunkRegistry& thunk_registry,
                                 winapi::ProcessManager& process_mgr,
                                 u64 sentinel,
                                 u64* result_rax,
                                 bool* completed_normally) {
    if (!g_prepared) return false;

    // Every guest thread must go native together. The thunk region holds one
    // encoding, and native64_prepare filled it with `call gs:[collect]` stubs
    // the interpreter cannot decode -- so a thread left on the interpreter
    // would mis-execute every import call rather than merely run slowly.
    Native64Thread* st =
        native64_thread_for_current(memory, cpu.seg.gs_desc.base);
    if (st == nullptr) {
        static thread_local bool logged = false;
        if (!logged) {
            logged = true;
            std::fprintf(stderr,
                         "[native64] no guest thread for tid=%u (TEB 0x%llx); "
                         "this thread cannot run natively and the thunk region "
                         "is not interpretable\n",
                         winapi::ThreadManager::get_current_thread_id_static(),
                         static_cast<unsigned long long>(cpu.seg.gs_desc.base));
        }
        return false;
    }

    static const bool trace = env_flag("VITREO_NATIVE64_TRACE", false);
    const Native64Stop stop =
        run_until(cpu, memory, thunk_registry, process_mgr, *st, sentinel,
                  nullptr, nullptr, trace, innermost_callback_level());

    if (stop != Native64Stop::Sentinel) {
        std::fprintf(
            stderr,
            "[native64-callback] abnormal stop=%s tid=%u teb=0x%llx "
            "rip=0x%llx rsp=0x%llx rax=0x%llx pending_unwind=%u\n",
            native64_stop_name(stop),
            winapi::ThreadManager::get_current_thread_id_static(),
            static_cast<unsigned long long>(st->teb),
            static_cast<unsigned long long>(cpu.rip),
            static_cast<unsigned long long>(cpu.gpr.get64(4)),
            static_cast<unsigned long long>(cpu.gpr.get64(0)),
            cpu.pending_unwind.active ? 1u : 0u);
    }

    if (result_rax) *result_rax = cpu.gpr.get64(0);
    if (completed_normally) {
        *completed_normally = (stop == Native64Stop::Sentinel);
    }
    return true;
}

} // namespace vitreo::cli

#endif // VITREO_ARCH_X86_64
