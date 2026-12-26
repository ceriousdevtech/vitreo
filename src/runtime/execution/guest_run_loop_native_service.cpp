// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// Execution loop: SYSCALL / SYSENTER / INT 2E native-service dispatch.
// Split out of guest_run_loop.cpp as verbatim code motion.

#include "runtime/execution/guest_run_loop_internal.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/pe/loader/teb_setup.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "graphics/common/autorelease_scope.hpp"
#include "winapi/core/marshaler.hpp"
#include "runtime/diagnostics/callstream.hpp"
#include "runtime/diagnostics/hostcall_ring.hpp"
#include "runtime/execution/runtime_execution_switches.hpp"
#include "core/math/host_fenv.hpp"
#include <array>
#include <iterator>
#include <atomic>
#include <limits>
#include <string>
#include <algorithm>
#include <cstdio>
#include <unistd.h>
#include <pthread.h>
#include <cstdlib>
#include <mutex>
#include <unordered_set>

namespace vitreo::cli {

namespace {

// Names a number that entered no service, once per number, with the x64
// native-service arguments it was called with (R10, RDX, R8, R9, then the
// stack past the return address and the four home slots): a guest that
// derived the number itself, and got it wrong, is recognizable only by the
// shape of the call.
void report_service_past_table(u32 service_number, const cpu::CpuState& cpu,
                               winapi::Marshaler& marshaler) {
    static std::mutex mutex;
    static std::unordered_set<u32> reported;
    std::lock_guard lock(mutex);
    if (reported.size() >= 64 || !reported.insert(service_number).second) {
        return;
    }
    const GuestAddr sp = static_cast<GuestAddr>(cpu.gpr.rsp);
    u64 stack_args[4] = {};
    for (u32 i = 0; i < 4; ++i) {
        stack_args[i] =
            marshaler.memory().read_u64(sp + 0x28 + i * 8).value_or(0);
    }
    std::fprintf(stderr,
                 "[vitreo] native service 0x%x is past its service table -> "
                 "STATUS_INVALID_SYSTEM_SERVICE (return rip=0x%llx args: "
                 "0x%llx 0x%llx 0x%llx 0x%llx | 0x%llx 0x%llx 0x%llx 0x%llx)\n",
                 service_number,
                 static_cast<unsigned long long>(cpu.gpr.rcx),
                 static_cast<unsigned long long>(cpu.gpr.r10),
                 static_cast<unsigned long long>(cpu.gpr.rdx),
                 static_cast<unsigned long long>(cpu.gpr.r8),
                 static_cast<unsigned long long>(cpu.gpr.r9),
                 static_cast<unsigned long long>(stack_args[0]),
                 static_cast<unsigned long long>(stack_args[1]),
                 static_cast<unsigned long long>(stack_args[2]),
                 static_cast<unsigned long long>(stack_args[3]));
}

// Names a raw SYSCALL that a service FAILED (an NTSTATUS error), once per
// (service, status), with the arguments it entered with. Such a call crosses
// no thunk, so the hostcall ring never records it, and code that issues its
// own system calls (rather than calling ntdll) usually does so precisely for
// the services whose answers it relies on.
void report_failed_native_service(u32 service_number, const std::string& name,
                                  u32 status, const u64 (&args)[4],
                                  u64 return_rip) {
    static std::mutex mutex;
    static std::unordered_set<u64> reported;
    std::lock_guard lock(mutex);
    const u64 key = (u64{service_number} << 32) | status;
    if (reported.size() >= 256 || !reported.insert(key).second) return;
    std::fprintf(stderr,
                 "[vitreo] raw syscall 0x%x %s(0x%llx, 0x%llx, 0x%llx, 0x%llx) "
                 "-> 0x%08x from 0x%llx (reported once)\n",
                 service_number, name.c_str(),
                 static_cast<unsigned long long>(args[0]),
                 static_cast<unsigned long long>(args[1]),
                 static_cast<unsigned long long>(args[2]),
                 static_cast<unsigned long long>(args[3]), status,
                 static_cast<unsigned long long>(return_rip));
}
// VITREO_SYSCALL_LOG: one line per raw SYSCALL / WoW64-gate service, with
// the guest and host thread ids, so a fault report ("[jit-av ... htid=N]")
// can be matched to the services that thread issued itself. Unlike the
// hostcall ring it takes no shared lock and leaves the direct API paths on,
// so it does not change the guest's timing beyond the line it prints.
bool native_service_log_enabled() {
    static const bool on = switches::runtime_execution::syscall_log.enabled();
    return on;
}

void log_native_service(u32 service_number, const std::string& name,
                        const u64* args, size_t arg_count, u64 status,
                        u64 return_rip) {
    u64 host_tid = 0;
    pthread_threadid_np(nullptr, &host_tid);
    char line[512];
    int n = std::snprintf(
        line, sizeof(line), "[syscall-log pid=%d tid=%u htid=%llu] 0x%x %s(",
        static_cast<int>(getpid()),
        winapi::ThreadManager::get_current_thread_id_static(),
        static_cast<unsigned long long>(host_tid), service_number,
        name.c_str());
    for (size_t i = 0; i < arg_count && n > 0 &&
                       static_cast<size_t>(n) < sizeof(line);
         ++i) {
        n += std::snprintf(line + n, sizeof(line) - static_cast<size_t>(n),
                           "%s0x%llx", i ? ", " : "",
                           static_cast<unsigned long long>(args[i]));
    }
    if (n > 0 && static_cast<size_t>(n) < sizeof(line)) {
        std::snprintf(line + n, sizeof(line) - static_cast<size_t>(n),
                      ") -> 0x%llx from 0x%llx\n",
                      static_cast<unsigned long long>(status),
                      static_cast<unsigned long long>(return_rip));
    }
    std::fputs(line, stderr);
}

// The volatile state a SYSCALL returns to user mode with, whatever the
// service did (syscall_return_registers_probe, Windows 11 10.0.26200, for a
// failing service and for numbers that name none): RDX, R9 and R10 are zero,
// R8 is the user stack pointer, and XMM0-XMM5 are zero. RAX is the status;
// RCX and R11 are SYSCALL's own return RIP and RFLAGS (Intel SDM). Code that
// issues system calls itself can read every one of them.
void leave_x64_native_service(cpu::CpuState& cpu) {
    cpu.gpr.rdx = 0;
    cpu.gpr.r8 = cpu.gpr.rsp;
    cpu.gpr.r9 = 0;
    cpu.gpr.r10 = 0;
    std::fill_n(cpu.sse.xmm, 6, cpu::XmmReg{});
}

NativeServiceDispatch dispatch_x64_native_service(
    cpu::CpuState& cpu,
    winapi::ThunkRegistry& thunk_registry,
    winapi::Marshaler& marshaler,
    winapi::ThreadSuspendRegistry::PublishGuard& suspend_guard) {
    const u32 service_number = cpu.gpr.get32(
        static_cast<u8>(cpu::RegIndex::RAX));
    const GuestAddr thunk =
        thunk_registry.native_service_thunk(service_number);
    if (thunk == 0) {
        // A number past its service table is not a fault: the kernel returns
        // STATUS_INVALID_SYSTEM_SERVICE in RAX (ntdll_service_layout_probe,
        // "service 0xfff"; syscall_return_registers_probe for both tables),
        // and SYSCALL has already left the return RIP in RCX and RFLAGS in
        // R11. Vitreo's tables are smaller than Windows', so name the number
        // once: it may be a service a guest hardcoded.
        report_service_past_table(service_number, cpu, marshaler);
        cpu.gpr.rax = winapi::nt_status::STATUS_INVALID_SYSTEM_SERVICE;
        leave_x64_native_service(cpu);
        return NativeServiceDispatch::Dispatched;
    }
    const auto handler_result = thunk_registry.resolve_handler(thunk);
    if (handler_result.is_err()) {
        return NativeServiceDispatch::UnknownService;
    }

    // SYSCALL has already captured the user return RIP in RCX and RFLAGS in
    // R11. Windows' x64 native-service ABI moves argument zero to R10 before
    // entering the kernel, so expose R10 as RCX only while the ordinary
    // Vitreo API marshaler invokes the NT implementation.
    const u64 syscall_return_rip = cpu.gpr.rcx;
    const u64 saved_rdi = cpu.gpr.rdi;
    const u64 saved_rsi = cpu.gpr.rsi;
    const u64 saved_rbx = cpu.gpr.rbx;
    const u64 saved_rbp = cpu.gpr.rbp;
    const u64 saved_r12 = cpu.gpr.r12;
    const u64 saved_r13 = cpu.gpr.r13;
    const u64 saved_r14 = cpu.gpr.r14;
    const u64 saved_r15 = cpu.gpr.r15;
    std::array<cpu::XmmReg, 10> saved_xmm_nonvolatile{};
    std::copy_n(cpu.sse.xmm + 6, saved_xmm_nonvolatile.size(),
                saved_xmm_nonvolatile.begin());
    const u32 saved_mxcsr_control = cpu.sse.mxcsr & 0xffc0u;

    const u64 entry_args[4] = {cpu.gpr.r10, cpu.gpr.rdx, cpu.gpr.r8,
                               cpu.gpr.r9};
    cpu.gpr.rcx = cpu.gpr.r10;
    const bool log_service = native_service_log_enabled();
    u64 log_args[6] = {entry_args[0], entry_args[1], entry_args[2],
                       entry_args[3], 0, 0};
    if (log_service) {
        const GuestAddr sp = static_cast<GuestAddr>(cpu.gpr.rsp);
        log_args[4] = marshaler.memory().read_u64(sp + 0x28).value_or(0);
        log_args[5] = marshaler.memory().read_u64(sp + 0x30).value_or(0);
    }
    // A raw SYSCALL crosses no thunk; put it in the hostcall ring too, so a
    // post-mortem dump shows the services a thread issued itself.
    const bool capture_hostcall = hostcall_capture_enabled();
    HostcallEntry hc{};
    if (capture_hostcall) {
        constexpr size_t kArgs = std::size(HostcallEntry{}.args);
        u64 ring_args[kArgs] = {entry_args[0], entry_args[1], entry_args[2],
                                entry_args[3]};
        // Arguments five and up sit above the stub's return slot and the
        // home space: [rsp+0x28], [rsp+0x30], ...
        const GuestAddr sp = static_cast<GuestAddr>(cpu.gpr.rsp);
        for (size_t i = 4; i < kArgs; ++i)
            ring_args[i] = marshaler.memory()
                               .read_u64(sp + 0x28 + (i - 4) * 8)
                               .value_or(0);
        hostcall_fill_native_service(hc, cpu, marshaler.memory(),
                                     thunk_registry.resolve_name(thunk),
                                     syscall_return_rip, ring_args, kArgs);
    }
    const bool cs_on = diagnostics::callstream_enabled();
    std::string cs_name;
    u64 cs_args[12] = {};
    u32 cs_argc = 0;
    u64 cs_caller = 0;
    if (cs_on && !cpu.is_64bit()) {
        cs_name = thunk_registry.resolve_name(static_cast<GuestAddr>(cpu.rip));
        const u16 ab = thunk_registry.resolve_stdcall_bytes(
            static_cast<GuestAddr>(cpu.rip));
        cs_argc = static_cast<u32>(ab / 4u);
        if (cs_argc > 12) cs_argc = 12;
        const GuestAddr sp = static_cast<GuestAddr>(cpu.gpr.rsp);
        cs_caller = marshaler.memory().read_u32(sp).value_or(0);
        for (u32 i = 0; i < cs_argc; ++i)
            cs_args[i] = marshaler.memory().read_u32(sp + 4 + i * 4).value_or(0);
    }
    suspend_guard.enter_host_call();
    {
        // The host call's own autorelease pool (dispatch_slow_api_thunk).
        graphics::AutoreleaseScope host_call_pool;
        // ...and the host FP environment: native code runs under the
        // platform default, the guest's mode is restored after it.
        math::HostFpEnvironmentScope host_call_fp(cpu.fpu.control_word, cpu.sse.mxcsr);
        (*handler_result.value())(marshaler);
    }
    suspend_guard.leave_host_call();
    if (cs_on && !cpu.is_64bit()) {
        diagnostics::callstream_record(
            cs_name, winapi::ThreadManager::get_current_thread_id_static(),
            cs_args, cs_argc, cpu.gpr.rax, marshaler.memory(), cpu, cs_caller);
    }
    if (capture_hostcall) {
        hostcall_fill_post(hc, cpu, marshaler.memory());
        hostcall_record(hc);
    }

    if (log_service) {
        log_native_service(service_number, thunk_registry.resolve_name(thunk),
                           log_args, 6, cpu.gpr.rax, syscall_return_rip);
    }
    if (const u32 status = static_cast<u32>(cpu.gpr.rax);
        status >= 0xC0000000u && !cpu.thunk_control_transfer) [[unlikely]] {
        report_failed_native_service(service_number,
                                     thunk_registry.resolve_name(thunk),
                                     status, entry_args, syscall_return_rip);
    }
    // A service entered by a raw SYSCALL crosses no thunk, so the API trace
    // never sees it; name it here with its first arguments and its status.
    VITREO_TRACE("[syscall] 0x%x %s(0x%llx, 0x%llx, 0x%llx, 0x%llx) -> 0x%llx from 0x%llx\n",
                 service_number, thunk_registry.resolve_name(thunk).c_str(),
                 static_cast<unsigned long long>(cpu.gpr.r10),
                 static_cast<unsigned long long>(cpu.gpr.rdx),
                 static_cast<unsigned long long>(cpu.gpr.r8),
                 static_cast<unsigned long long>(cpu.gpr.r9),
                 static_cast<unsigned long long>(cpu.gpr.rax),
                 static_cast<unsigned long long>(syscall_return_rip));

    const bool transferred_control = cpu.thunk_control_transfer;
    cpu.thunk_control_transfer = false;
    if (transferred_control) {
        return NativeServiceDispatch::ControlTransferred;
    }

    cpu.gpr.rcx = syscall_return_rip;
    leave_x64_native_service(cpu);
    cpu.gpr.rdi = saved_rdi;
    cpu.gpr.rsi = saved_rsi;
    cpu.gpr.rbx = saved_rbx;
    cpu.gpr.rbp = saved_rbp;
    cpu.gpr.r12 = saved_r12;
    cpu.gpr.r13 = saved_r13;
    cpu.gpr.r14 = saved_r14;
    cpu.gpr.r15 = saved_r15;
    std::copy(saved_xmm_nonvolatile.begin(), saved_xmm_nonvolatile.end(),
              cpu.sse.xmm + 6);
    // MXCSR control is callee-saved, except for the CRT functions whose
    // documented purpose is to change it (CpuState::thunk_sets_fp_control).
    if (!cpu.thunk_sets_fp_control) {
        cpu.sse.mxcsr = (cpu.sse.mxcsr & 0x3fu) | saved_mxcsr_control;
    }
    cpu.thunk_sets_fp_control = false;
    return NativeServiceDispatch::Dispatched;
}

NativeServiceDispatch dispatch_x86_native_service(
    cpu::CpuState& cpu,
    winapi::ThunkRegistry& thunk_registry,
    winapi::Marshaler& marshaler,
    winapi::ThreadSuspendRegistry::PublishGuard& suspend_guard) {
    // A number past the table stays UnknownService: WoW64 has no defined
    // result for one (ntdll_service_layout_probe measured 0xC000000D,
    // 0xC0000005 and 0 for numbers just past its table and far beyond it).
    const u32 service_number = cpu.gpr.get32(
        static_cast<u8>(cpu::RegIndex::RAX));
    // The WoW64 gate (pe::WOW64_GATE_ADDRESS): a service stub's `call edx`
    // arrives with the stub's return address on top of the caller's, so the
    // arguments sit one slot higher than a stdcall thunk reads them, and the
    // gate returns to the stub's `ret n` in the 32-bit code segment
    // (nt_debug_services_probe32.entry.expected, "entry gate").
    const bool wow64_gate =
        cpu.rip == pe::WOW64_GATE_SERVICE_ADDRESS + 2;
    u32 gate_return = 0;
    if (wow64_gate) {
        const GuestAddr sp = static_cast<GuestAddr>(cpu.gpr.get32(
            static_cast<u8>(cpu::RegIndex::RSP)));
        const auto stub_return = marshaler.memory().read_u32(sp);
        if (stub_return.is_err()) {
            return NativeServiceDispatch::UnknownService;
        }
        gate_return = stub_return.value();
        cpu.mode = cpu::CpuMode::Protected;
        cpu.gpr.set32(static_cast<u8>(cpu::RegIndex::RSP),
                      static_cast<u32>(sp) + 4u);
    }
    const auto leave_gate = [&] {
        cpu.rip = gate_return;
        cpu.seg.cs = pe::WOW64_CODE32_SELECTOR;
        cpu.seg.cs_desc = cpu::SegmentDescriptor::flat_code32();
        cpu.seg.cs_desc.dpl = 3;
    };
    const GuestAddr thunk =
        thunk_registry.native_service_thunk(service_number);
    const winapi::HostCall* handler = nullptr;
    if (thunk != 0) {
        const auto resolved = thunk_registry.resolve_handler(thunk);
        if (resolved.is_ok()) handler = resolved.value();
    }
    if (handler == nullptr) {
        if (wow64_gate) {
            // A number past the table comes back as a status
            // (ntdll_service_layout_probe.x86.expected, "service 0xfff").
            cpu.gpr.rax = 0xC0000005u;
            leave_gate();
            return NativeServiceDispatch::Dispatched;
        }
        return NativeServiceDispatch::UnknownService;
    }

    // SYSENTER (Intel SDM Vol. 2) does not save RIP in RCX or RFLAGS in R11.
    // Windows 32-bit KiFastSystemCall is `mov edx, esp; sysenter` with EAX as
    // the native service number and stdcall args on the user stack. Vitreo
    // does not load IA32_SYSENTER_CS/ESP/EIP; user ESP and the interpreter's
    // post-SYSENTER EIP (typically the ntdll `ret` / `ret n`) remain. Do not
    // apply the x64 R10→RCX argument shuffle.
    const u32 saved_ebx = cpu.gpr.get32(
        static_cast<u8>(cpu::RegIndex::RBX));
    const u32 saved_esi = cpu.gpr.get32(
        static_cast<u8>(cpu::RegIndex::RSI));
    const u32 saved_edi = cpu.gpr.get32(
        static_cast<u8>(cpu::RegIndex::RDI));
    const u32 saved_ebp = cpu.gpr.get32(
        static_cast<u8>(cpu::RegIndex::RBP));

    const bool log_service = native_service_log_enabled();
    u64 log_args[6] = {};
    u64 log_return = 0;
    if (log_service) {
        const GuestAddr sp = static_cast<GuestAddr>(cpu.gpr.get32(
            static_cast<u8>(cpu::RegIndex::RSP)));
        for (u32 i = 0; i < 6; ++i)
            log_args[i] =
                marshaler.memory().read_u32(sp + 4u + i * 4u).value_or(0);
        log_return = wow64_gate ? gate_return
                                : marshaler.memory().read_u32(sp).value_or(0);
    }
    // The 32-bit counterpart of the x64 ring capture above: the stdcall
    // arguments follow the stub's return address on the guest stack.
    const bool capture_hostcall = hostcall_capture_enabled();
    HostcallEntry hc{};
    if (capture_hostcall) {
        constexpr size_t kArgs = std::size(HostcallEntry{}.args);
        u64 ring_args[kArgs] = {};
        const GuestAddr sp = static_cast<GuestAddr>(cpu.gpr.get32(
            static_cast<u8>(cpu::RegIndex::RSP)));
        for (size_t i = 0; i < kArgs; ++i)
            ring_args[i] = marshaler.memory()
                               .read_u32(sp + 4u + static_cast<u32>(i) * 4u)
                               .value_or(0);
        const u64 return_rip = wow64_gate
            ? gate_return
            : marshaler.memory().read_u32(sp).value_or(0);
        hostcall_fill_native_service(hc, cpu, marshaler.memory(),
                                     thunk_registry.resolve_name(thunk),
                                     return_rip, ring_args, kArgs);
    }
    const bool cs_on = diagnostics::callstream_enabled();
    std::string cs_name;
    u64 cs_args[12] = {};
    u32 cs_argc = 0;
    u64 cs_caller = 0;
    if (cs_on && !cpu.is_64bit()) {
        cs_name = thunk_registry.resolve_name(static_cast<GuestAddr>(cpu.rip));
        const u16 ab = thunk_registry.resolve_stdcall_bytes(
            static_cast<GuestAddr>(cpu.rip));
        cs_argc = static_cast<u32>(ab / 4u);
        if (cs_argc > 12) cs_argc = 12;
        const GuestAddr sp = static_cast<GuestAddr>(cpu.gpr.rsp);
        cs_caller = marshaler.memory().read_u32(sp).value_or(0);
        for (u32 i = 0; i < cs_argc; ++i)
            cs_args[i] = marshaler.memory().read_u32(sp + 4 + i * 4).value_or(0);
    }
    suspend_guard.enter_host_call();
    {
        // The host call's own autorelease pool (dispatch_slow_api_thunk).
        graphics::AutoreleaseScope host_call_pool;
        // ...and the host FP environment: native code runs under the
        // platform default, the guest's mode is restored after it.
        math::HostFpEnvironmentScope host_call_fp(cpu.fpu.control_word, cpu.sse.mxcsr);
        (*handler)(marshaler);
    }
    suspend_guard.leave_host_call();
    if (cs_on && !cpu.is_64bit()) {
        diagnostics::callstream_record(
            cs_name, winapi::ThreadManager::get_current_thread_id_static(),
            cs_args, cs_argc, cpu.gpr.rax, marshaler.memory(), cpu, cs_caller);
    }
    if (capture_hostcall) {
        hostcall_fill_post(hc, cpu, marshaler.memory());
        hostcall_record(hc);
    }

    if (log_service) {
        log_native_service(service_number, thunk_registry.resolve_name(thunk),
                           log_args, 6,
                           cpu.gpr.get32(static_cast<u8>(cpu::RegIndex::RAX)),
                           log_return);
    }
    // The 32-bit counterpart of the x64 "[syscall]" line: a service entered
    // through the gate or SYSENTER crosses no thunk either.
    {
        const GuestAddr sp = static_cast<GuestAddr>(cpu.gpr.get32(
            static_cast<u8>(cpu::RegIndex::RSP)));
        const auto arg = [&](u32 index) {
            return marshaler.memory().read_u32(sp + 4u + index * 4u).value_or(0);
        };
        VITREO_TRACE("[syscall32] 0x%x %s(0x%x, 0x%x, 0x%x, 0x%x, 0x%x) -> 0x%x from 0x%x\n",
                     service_number, thunk_registry.resolve_name(thunk).c_str(),
                     arg(0), arg(1), arg(2), arg(3), arg(4),
                     cpu.gpr.get32(static_cast<u8>(cpu::RegIndex::RAX)),
                     marshaler.memory().read_u32(sp).value_or(0));
    }

    if (settle_callback_level_exit(cpu)) cpu.thunk_control_transfer = true;
    const bool transferred_control = cpu.thunk_control_transfer;
    cpu.thunk_control_transfer = false;
    if (transferred_control) {
        return NativeServiceDispatch::ControlTransferred;
    }

    cpu.gpr.set32(static_cast<u8>(cpu::RegIndex::RBX), saved_ebx);
    cpu.gpr.set32(static_cast<u8>(cpu::RegIndex::RSI), saved_esi);
    cpu.gpr.set32(static_cast<u8>(cpu::RegIndex::RDI), saved_edi);
    cpu.gpr.set32(static_cast<u8>(cpu::RegIndex::RBP), saved_ebp);
    if (wow64_gate) leave_gate();
    return NativeServiceDispatch::Dispatched;
}

} // namespace

NativeServiceDispatch dispatch_native_service(
    cpu::CpuState& cpu,
    winapi::ThunkRegistry& thunk_registry,
    winapi::Marshaler& marshaler,
    winapi::ThreadSuspendRegistry::PublishGuard& suspend_guard) {
    if (cpu.is_64bit() &&
        cpu.rip != pe::WOW64_GATE_SERVICE_ADDRESS + 2) {
        // 64-bit code in a 32-bit process (the WoW64 side) enters the same
        // services: a service's index is the same in the 32-bit and the
        // 64-bit ntdll, and its implementation reads its arguments by the
        // CPU's current mode.
        return dispatch_x64_native_service(
            cpu, thunk_registry, marshaler, suspend_guard);
    }
    return dispatch_x86_native_service(
        cpu, thunk_registry, marshaler, suspend_guard);
}

} // namespace vitreo::cli
