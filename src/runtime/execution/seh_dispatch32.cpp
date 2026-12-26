// SPDX-License-Identifier: LGPL-2.1-only

/// @file seh_dispatch32.cpp
/// @brief The shared x86 registration-chain walk. See seh_dispatch32.hpp.

#include "runtime/execution/seh_dispatch32.hpp"

#include "runtime/execution/exception_dispatch32.hpp"
#include "runtime/execution/guest_run_loop_internal.hpp"
#include "core/cpu/seh/seh32.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "runtime/diagnostics/hostcall_ring.hpp"
#include "runtime/execution/runtime_execution_switches.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/msvcrt/runtime/cxx_eh.hpp"
#include <vitreo/diagnostics.hpp>

#include <cstdio>
#include <string>

namespace vitreo::cli {

namespace {

constexpr u32 kCxxExceptionCode = 0xE06D7363u;
constexpr u32 kChainEnd = 0xFFFFFFFFu;
constexpr u32 kMaxChainDepth = 256;

enum class FrameOutcome : u8 {
    Invoke, Next, Stop, Handled, Nested, Noncontinuable, InvalidDisposition
};

// Windows reports an ntdll address for what the dispatcher raises itself;
// ntdll's exception-dispatch entry stands for it. 0 without a loaded ntdll.
u32 ntdll_exception_dispatch_address() {
    const winapi::ModuleManager* modules = module_manager();
    if (modules == nullptr) return 0;
    const GuestAddr ntdll = modules->get_module_handle("ntdll.dll");
    return ntdll == 0 ? 0
                      : static_cast<u32>(modules->get_proc_address(
                            ntdll, "KiUserExceptionDispatcher"));
}

// Raises from the dispatcher nest on the host stack; a guest whose handlers
// keep answering them runs out of guest stack on Windows long before this.
constexpr int kMaxDispatcherRaises = 64;

void report_bogus_handler(GuestMemory& memory, const cpu::CpuState& cpu,
                          const cpu::SehHandlerInfo& info, u32 code,
                          u32 depth, const char* site) {
    // The two words after {Next, Handler} tell an EH3/EH4 registration
    // (scope table, try level) apart from stale or zeroed stack.
    const auto head = cpu::read_seh_chain_head(memory, cpu);
    std::fprintf(stderr,
        "[%s] skipping bogus handler 0x%08x (frame=0x%08x depth=%u "
        "head=0x%08x) — chain may be corrupt; next=0x%08x [+8]=0x%08x "
        "[+12]=0x%08x code=0x%08x eip=0x%08x\n",
        site, info.handler_addr, info.frame_addr, depth,
        head.is_ok() ? head.value() : kChainEnd, info.next_frame,
        memory.read_u32(info.frame_addr + 8u).value_or(0xDEADBEEFu),
        memory.read_u32(info.frame_addr + 12u).value_or(0xDEADBEEFu),
        code, static_cast<u32>(cpu.rip));
}

void trace_frame_handler(GuestMemory& memory, const cpu::SehHandlerInfo& info,
                         const Seh32DispatchFrame& frame, u32 code,
                         const char* site) {
    u8 bytes[8] = {};
    const bool have_bytes =
        memory.read_bytes(static_cast<GuestAddr>(info.handler_addr), bytes,
                          sizeof(bytes)).is_ok();
    std::fprintf(stderr,
        "[%s] calling handler=0x%08x frame=0x%08x code=0x%08x erec=0x%08x "
        "ctx=0x%08x bytes=%02x %02x %02x %02x %02x %02x %02x %02x "
        "[+8]=0x%08x [+12]=0x%08x\n",
        site, info.handler_addr, info.frame_addr, code, frame.erec_addr,
        frame.ctx_addr,
        have_bytes ? bytes[0] : 0, have_bytes ? bytes[1] : 0,
        have_bytes ? bytes[2] : 0, have_bytes ? bytes[3] : 0,
        have_bytes ? bytes[4] : 0, have_bytes ? bytes[5] : 0,
        have_bytes ? bytes[6] : 0, have_bytes ? bytes[7] : 0,
        memory.read_u32(info.frame_addr + 8u).value_or(0),
        memory.read_u32(info.frame_addr + 12u).value_or(0));
}

// An exception whose frame handler is an `__ehhandler` stub into msvcrt's
// hosted __CxxFrameHandler3 is dispatched by that personality here: a C++
// exception, or any other code an /EHa catch(...) takes. A stub into guest
// code (vcruntime140, a static CRT) runs as the program's own handler, as on
// Windows.
FrameOutcome dispatch_hosted_cxx_frame(cpu::CpuState& cpu, GuestMemory& memory,
                                       winapi::ThunkRegistry& thunk_registry,
                                       winapi::ProcessManager& process_mgr,
                                       const cpu::SehHandlerInfo& info,
                                       u32 code, u32 depth,
                                       const Seh32DispatchFrame& frame,
                                       const Seh32ChainWalkOptions& options) {
    const bool diag = options.cxx_eh_diag && code == kCxxExceptionCode;
    const char* const site = options.site;
    const u32 fi = cxx_ehhandler_uses_host_personality(
                       memory, thunk_registry, info.handler_addr)
                       ? detect_cxx_ehhandler_funcinfo(memory, info.handler_addr)
                       : 0;
    if (fi == 0) {
        if (diag) {
            std::fprintf(stderr,
                "[cxx-diag]   depth=%u frame=0x%08x handler=0x%08x "
                "not-a-cxx-ehhandler\n",
                depth, info.frame_addr, info.handler_addr);
            std::fflush(stderr);
        }
        return FrameOutcome::Invoke;
    }
    const auto r = winapi::dispatch_cxx_exception_32(
        memory, fi, info.frame_addr, frame.erec_addr, frame.ctx_addr);
    if (diag) {
        std::fprintf(stderr,
            "[cxx-diag]   depth=%u frame=0x%08x fi=0x%08x match=%d %s\n",
            depth, info.frame_addr, fi, r.match ? 1 : 0,
            winapi::describe_cxx_frame_catches_32(
                memory, fi, info.frame_addr).c_str());
        std::fflush(stderr);
    }
    if (!r.match) {
        VITREO_TRACE("[%s] no C++ match in funcinfo=0x%08x — continuing chain\n",
                     site, fi);
        return FrameOutcome::Next;
    }
    VITREO_TRACE("[%s] C++ catch in frame=0x%08x handler=0x%08x dispCatchObj=%d\n",
                 site, info.frame_addr, r.handler_addr, r.disp_catch_obj);
    if (enter_cxx_catch_32(cpu, memory, thunk_registry, process_mgr, r,
                           info.frame_addr, frame.ctx_addr, frame.erec_addr,
                           site)) {
        return FrameOutcome::Handled;
    }
    // The search stops at the first matching catch, so this frame owns the
    // exception; resuming the walk would run a handler the program never
    // selected.
    std::fprintf(stderr,
        "[%s] C++ catch entry failed in frame=0x%08x handler=0x%08x — "
        "cannot deliver exception\n",
        site, info.frame_addr, r.handler_addr);
    std::fflush(stderr);
    return FrameOutcome::Stop;
}

void warn_if_unchanged_resume(const cpu::CpuState& cpu, u32 eip, u32 eax,
                              u32 ecx, u32 edx, u32 code, const char* site) {
    const bool unchanged = static_cast<u32>(cpu.rip) == eip &&
                           static_cast<u32>(cpu.gpr.rax) == eax &&
                           static_cast<u32>(cpu.gpr.rcx) == ecx &&
                           static_cast<u32>(cpu.gpr.rdx) == edx;
    if (!unchanged) {
        VITREO_TRACE("[%s] code 0x%08x at EIP=0x%08x resumed at EIP=0x%08x\n",
                     site, code, eip, static_cast<u32>(cpu.rip));
        return;
    }
    static int s_warnings = 0;
    if (s_warnings >= 16) return;
    ++s_warnings;
    std::fprintf(stderr,
        "[%s] WARNING: ContinueExecution left code 0x%08x state unchanged at "
        "EIP=0x%08x (eax=%08x ecx=%08x edx=%08x) — likely resume loop\n",
        site, code, eip, eax, ecx, edx);
}

FrameOutcome call_frame_handler(cpu::CpuState& cpu, GuestMemory& memory,
                                winapi::ThunkRegistry& thunk_registry,
                                winapi::ProcessManager& process_mgr,
                                const cpu::SehHandlerInfo& info, u32 code,
                                const Seh32DispatchFrame& frame,
                                const Seh32ChainWalkOptions& options) {
    if (::vitreo::detail::g_trace_enabled) {
        trace_frame_handler(memory, info, frame, code, options.site);
    }
    const u32 fault_eip = static_cast<u32>(cpu.rip);
    const u32 fault_eax = static_cast<u32>(cpu.gpr.rax);
    const u32 fault_ecx = static_cast<u32>(cpu.gpr.rcx);
    const u32 fault_edx = static_cast<u32>(cpu.gpr.rdx);

    const auto disposition = invoke_seh32_frame_handler(
        cpu, memory, thunk_registry, process_mgr, info.handler_addr,
        info.frame_addr, frame.erec_addr, frame.ctx_addr, frame.disp_ctx_addr,
        frame.scratch_esp);
    VITREO_TRACE("[%s] handler=0x%08x disposition=%llu exited=%d "
                 "pending_unwind=%d\n",
                 options.site, info.handler_addr,
                 static_cast<unsigned long long>(disposition.disposition),
                 process_mgr.has_exited() ? 1 : 0,
                 cpu.pending_unwind.active ? 1 : 0);

    if (process_mgr.has_exited()) return FrameOutcome::Handled;
    // The handler's code entered a callback whose exception a frame below
    // this dispatch took: the guest resumes there, not in this walk.
    if (settle_callback_level_exit(cpu)) return FrameOutcome::Handled;
    if (apply_pending_unwind_32(cpu, memory, frame.ctx_addr, options.site)) {
        return FrameOutcome::Handled;
    }
    switch (static_cast<u32>(disposition.disposition)) {
    case cpu::ExceptionContinueExecution:
        if (disposition.transferred) return FrameOutcome::Handled;
        break;
    case cpu::ExceptionContinueSearch:
        return FrameOutcome::Next;
    case cpu::ExceptionNestedException:
        return FrameOutcome::Nested;
    default:
        return FrameOutcome::InvalidDisposition;
    }
    const u32 flags =
        memory.read_u32(frame.erec_addr + cpu::EREC32_FLAGS).value_or(0);
    if ((flags & cpu::EXCEPTION_NONCONTINUABLE_32) != 0) {
        return FrameOutcome::Noncontinuable;
    }
    (void)resume_from_context_32(cpu, memory, thunk_registry, process_mgr,
                                 frame.erec_addr, frame.ctx_addr,
                                 frame.scratch_esp);
    if (options.warn_unchanged_resume) {
        warn_if_unchanged_resume(cpu, fault_eip, fault_eax, fault_ecx,
                                 fault_edx, code, options.site);
    }
    return FrameOutcome::Handled;
}

void set_record_flags(GuestMemory& memory, u32 erec_addr, u32 set, u32 clear) {
    const u32 flags =
        memory.read_u32(erec_addr + cpu::EREC32_FLAGS).value_or(0);
    (void)memory.write_u32(erec_addr + cpu::EREC32_FLAGS,
                           (flags | set) & ~clear);
}

Seh32ChainWalkResult stopped_at_boundary(u32 depth, u32 code,
                                         const Seh32DispatchFrame& frame,
                                         const Seh32CallbackBoundary& boundary,
                                         u32 frame_addr) {
    Seh32ChainWalkResult result{false, depth, code, frame};
    result.boundary = boundary;
    result.stop_frame = frame_addr;
    return result;
}

// The frame that took the exception unwinds the registrations above
// @p target_frame the way RtlUnwind(target_frame, ..., NULL, 0) does: each
// handler sees STATUS_UNWIND with EXCEPTION_UNWINDING, and fs:[0] ends at
// the target (seh_callback_unhandled_probe *+inner, *+outer). The handlers
// run below the dispatch scratch.
void unwind_seh32_above(cpu::CpuState& cpu, GuestMemory& memory,
                        winapi::ThunkRegistry& thunk_registry,
                        winapi::ProcessManager& process_mgr,
                        const Seh32DispatchFrame& frame, u32 target_frame,
                        const char* site) {
    const winapi::ModuleManager* modules = module_manager();
    const GuestAddr kernel32 =
        modules != nullptr ? modules->get_module_handle("kernel32.dll") : 0;
    const GuestAddr rtl_unwind =
        kernel32 != 0 ? modules->get_proc_address(kernel32, "RtlUnwind") : 0;
    if (rtl_unwind == 0) {
        std::fprintf(stderr,
            "[%s] no kernel32!RtlUnwind: the registrations above 0x%08x are "
            "not unwound\n", site, target_frame);
        return;
    }
    const u64 args[4] = {target_frame, 0, 0, 0};
    const u64 saved_sp = cpu.sp();
    cpu.set_sp(frame.scratch_esp);
    (void)run_guest_callback(cpu, memory, thunk_registry, process_mgr,
                             rtl_unwind, args, 4, /*is_64bit=*/false);
    cpu.set_sp(saved_sp);
}

Seh32ChainWalkResult walk_chain(cpu::CpuState& cpu, GuestMemory& memory,
                                winapi::ThunkRegistry& thunk_registry,
                                winapi::ProcessManager& process_mgr,
                                u32 code, u32 first_frame,
                                const Seh32DispatchFrame& frame,
                                const Seh32ChainWalkOptions& options,
                                int raise_level);

// The dispatcher raises @p status: noncontinuable, chaining the record it was
// dispatching, from the current fs:[0]. Its record sits below the one it
// chains, as RtlRaiseException's would below RtlDispatchException's frame.
Seh32ChainWalkResult raise_from_dispatcher(cpu::CpuState& cpu,
                                           GuestMemory& memory,
                                           winapi::ThunkRegistry& thunk_registry,
                                           winapi::ProcessManager& process_mgr,
                                           u32 status, u32 depth,
                                           const Seh32DispatchFrame& frame,
                                           const Seh32ChainWalkOptions& options,
                                           int raise_level) {
    std::fprintf(stderr,
        "[%s] dispatcher raises 0x%08x for the record at 0x%08x\n",
        options.site, status, frame.erec_addr);
    if (raise_level >= kMaxDispatcherRaises) {
        std::fprintf(stderr,
            "[%s] %d nested dispatcher raises -- leaving 0x%08x unhandled\n",
            options.site, raise_level, status);
        return {false, depth, status, frame};
    }
    const Seh32DispatchFrame raised = seh32_dispatch_frame(frame.scratch_esp);
    const u32 address = ntdll_exception_dispatch_address();
    if (!write_seh32_dispatch_records(memory, cpu, raised, status,
                                      cpu::EXCEPTION_NONCONTINUABLE_32,
                                      address, 0, nullptr) ||
        memory.write_u32(raised.erec_addr + cpu::EREC32_RECORD,
                         frame.erec_addr).is_err() ||
        memory.write_u32(raised.ctx_addr + cpu::CTX32_EIP, address).is_err()) {
        return {false, depth, status, raised};
    }
    const auto head = cpu::read_seh_chain_head(memory, cpu);
    Seh32ChainWalkResult result = walk_chain(
        cpu, memory, thunk_registry, process_mgr, status,
        head.is_ok() ? head.value() : kChainEnd, raised, options,
        raise_level + 1);
    result.depth += depth;
    return result;
}

Seh32ChainWalkResult walk_chain(cpu::CpuState& cpu, GuestMemory& memory,
                                winapi::ThunkRegistry& thunk_registry,
                                winapi::ProcessManager& process_mgr,
                                u32 code, u32 first_frame,
                                const Seh32DispatchFrame& frame,
                                const Seh32ChainWalkOptions& options,
                                int raise_level) {
    u32 frame_addr = first_frame;
    u32 depth = 0;
    u32 nested_frame = 0;
    while (frame_addr != kChainEnd && frame_addr != 0 &&
           depth < kMaxChainDepth) {
        if (const Seh32CallbackBoundary boundary =
                seh32_callback_boundary_at(frame_addr);
            boundary.level >= 0) {
            return stopped_at_boundary(depth, code, frame, boundary,
                                       frame_addr);
        }
        if (!cpu::seh32_registration_dispatchable(memory, cpu, frame_addr)) {
            std::fprintf(stderr,
                "[%s] registration 0x%08x is outside the thread stack "
                "(depth=%u) — chain corrupt, stopping dispatch\n",
                options.site, frame_addr, depth);
            break;
        }
        const auto handler_info = cpu::read_seh_handler(memory, frame_addr);
        if (handler_info.is_err()) break;
        const cpu::SehHandlerInfo info = handler_info.value();
        if (info.handler_addr != 0 &&
            info.handler_addr == cpu::seh32_thread_start_handler_addr()) {
            Seh32ChainWalkResult result{false, depth, code, frame, true};
            result.stop_frame = frame_addr;
            return result;
        }

        FrameOutcome outcome = FrameOutcome::Next;
        if (!seh_handler_looks_valid(memory, info.handler_addr)) {
            report_bogus_handler(memory, cpu, info, code, depth, options.site);
        } else {
            outcome = dispatch_hosted_cxx_frame(
                cpu, memory, thunk_registry, process_mgr, info, code, depth,
                frame, options);
            if (outcome == FrameOutcome::Invoke) {
                outcome = call_frame_handler(cpu, memory, thunk_registry,
                                             process_mgr, info, code, frame,
                                             options);
            }
            if (nested_frame == frame_addr) {
                set_record_flags(memory, frame.erec_addr, 0,
                                 cpu::EXCEPTION_NESTED_CALL_32);
                nested_frame = 0;
            }
        }
        switch (outcome) {
        case FrameOutcome::Handled:
            return {true, depth, code, frame};
        case FrameOutcome::Stop:
            return {false, depth, code, frame};
        case FrameOutcome::Nested: {
            set_record_flags(memory, frame.erec_addr,
                             cpu::EXCEPTION_NESTED_CALL_32, 0);
            const u32 reported =
                memory.read_u32(frame.disp_ctx_addr).value_or(0);
            if (reported > nested_frame) nested_frame = reported;
            break;
        }
        case FrameOutcome::Noncontinuable:
            return raise_from_dispatcher(
                cpu, memory, thunk_registry, process_mgr,
                cpu::STATUS_NONCONTINUABLE_EXCEPTION, depth, frame, options,
                raise_level);
        case FrameOutcome::InvalidDisposition:
            return raise_from_dispatcher(
                cpu, memory, thunk_registry, process_mgr,
                cpu::STATUS_INVALID_DISPOSITION, depth, frame, options,
                raise_level);
        default:
            break;
        }
        frame_addr = info.next_frame;
        ++depth;
    }
    if (frame_addr == kChainEnd) {
        if (const Seh32CallbackBoundary boundary =
                seh32_callback_boundary_at(frame_addr);
            boundary.level >= 0) {
            return stopped_at_boundary(depth, code, frame, boundary,
                                       frame_addr);
        }
    }
    return {false, depth, code, frame};
}

void trace_cxx_throw(GuestMemory& memory, u32 erec_addr) {
    static const char* s_cxx_eh_dump_type =
        switches::runtime_execution::cxx_eh_dump_type.c_str();
    const std::string desc = winapi::describe_cxx_throw_32(memory, erec_addr);
    std::fprintf(stderr, "[cxx-diag] throw %s\n", desc.c_str());
    std::fflush(stderr);
    if (s_cxx_eh_dump_type != nullptr &&
        desc.find(s_cxx_eh_dump_type) != std::string::npos) {
        hostcall_dump("cxx throw of watched type");
    }
}

}  // namespace

Seh32DispatchFrame seh32_dispatch_frame(u32 esp) {
    const u32 scratch_esp =
        (esp - (cpu::CTX32_SIZE + cpu::EREC32_SIZE + 16)) & ~0xFu;
    const u32 erec_addr = scratch_esp + cpu::CTX32_SIZE;
    return {scratch_esp, scratch_esp, erec_addr, erec_addr + cpu::EREC32_SIZE};
}

bool write_seh32_dispatch_records(GuestMemory& memory, cpu::CpuState& cpu,
                                  const Seh32DispatchFrame& frame,
                                  u32 code, u32 flags, u32 address,
                                  u32 num_params, const u32* params) {
    const auto wrote_record = cpu::write_exception_record_32(
        memory, frame.erec_addr, code, flags, address, num_params, params);
    const auto wrote_context = cpu::write_context_32(memory, frame.ctx_addr, cpu);
    const auto wrote_disp = memory.write_u32(frame.disp_ctx_addr, 0);
    return wrote_record.is_ok() && wrote_context.is_ok() && wrote_disp.is_ok();
}

void adjust_seh32_helper_breakpoint(cpu::CpuState& cpu, bool from_helper,
                                    u32 code, u32& address, u32& num_params,
                                    u32* params) {
    if (!from_helper || code != cpu::STATUS_BREAKPOINT || address == 0) return;
    --address;
    cpu.rip = address;
    if (num_params == 0) {
        num_params = 1;
        params[0] = 0;
    }
}

Seh32ChainWalkResult walk_seh32_chain(cpu::CpuState& cpu, GuestMemory& memory,
                                      winapi::ThunkRegistry& thunk_registry,
                                      winapi::ProcessManager& process_mgr,
                                      u32 code, u32 first_frame,
                                      const Seh32DispatchFrame& frame,
                                      const Seh32ChainWalkOptions& options) {
    return walk_chain(cpu, memory, thunk_registry, process_mgr, code,
                      first_frame, frame, options, 0);
}

Seh32DispatchResult dispatch_seh32_exception(
    cpu::CpuState& cpu, GuestMemory& memory,
    winapi::ThunkRegistry& thunk_registry,
    winapi::ProcessManager& process_mgr,
    const Seh32Exception& exception,
    const Seh32ChainWalkOptions& options) {
    const Seh32DispatchFrame frame =
        seh32_dispatch_frame(static_cast<u32>(cpu.gpr.rsp));
    if (!write_seh32_dispatch_records(memory, cpu, frame, exception.code,
                                      exception.flags, exception.address,
                                      exception.num_params,
                                      exception.params)) {
        std::fprintf(stderr,
            "[%s] cannot write the record for 0x%08x below ESP=0x%08x — "
            "no handler runs\n",
            options.site, exception.code, static_cast<u32>(cpu.gpr.rsp));
        return {Seh32DispatchOutcome::NoRecord, exception.code, 0, frame};
    }
    if (exception.record != 0) {
        (void)memory.write_u32(frame.erec_addr + cpu::EREC32_RECORD,
                               exception.record);
    }
    if (options.cxx_eh_diag && exception.code == kCxxExceptionCode) {
        trace_cxx_throw(memory, frame.erec_addr);
    }

    const auto head = cpu::read_seh_chain_head(memory, cpu);
    const Seh32ChainWalkResult walk = walk_seh32_chain(
        cpu, memory, thunk_registry, process_mgr, exception.code,
        head.is_ok() ? head.value() : kChainEnd, frame, options);
    if (walk.handled || process_mgr.has_exited()) {
        return {Seh32DispatchOutcome::Handled, walk.code, walk.depth, frame};
    }
    const CallbackExceptionPolicy boundary = walk.boundary.policy;
    if (walk.boundary.level >= 0 &&
        boundary == CallbackExceptionPolicy::Swallow) {
        std::fprintf(stderr,
            "[%s] 0x%08x swallowed by the system frame of callback level %d\n",
            options.site, walk.code, walk.boundary.level);
        unwind_seh32_above(cpu, memory, thunk_registry, process_mgr,
                           walk.frame, walk.stop_frame, options.site);
        if (process_mgr.has_exited()) {
            return {Seh32DispatchOutcome::Handled, walk.code, walk.depth, frame};
        }
        return {Seh32DispatchOutcome::Swallowed, walk.code, walk.depth, frame,
                walk.boundary.level};
    }
    if (walk.boundary.level < 0 && !walk.reached_thread_start) {
        return {Seh32DispatchOutcome::Unhandled, walk.code, walk.depth, frame};
    }
    hostcall_dump("before unhandled exception filter");
    if (invoke_unhandled_exception_filter_32(
            cpu, memory, thunk_registry, process_mgr, walk.frame.erec_addr,
            walk.frame.ctx_addr, walk.frame.scratch_esp) ||
        process_mgr.has_exited()) {
        return {Seh32DispatchOutcome::Handled, walk.code, walk.depth, frame};
    }
    if (walk.boundary.level >= 0) {
        return {Seh32DispatchOutcome::Unhandled,
                cpu::STATUS_FATAL_USER_CALLBACK_EXCEPTION, walk.depth, frame};
    }
    unwind_seh32_above(cpu, memory, thunk_registry, process_mgr, walk.frame,
                       walk.stop_frame, options.site);
    if (process_mgr.has_exited()) {
        return {Seh32DispatchOutcome::Handled, walk.code, walk.depth, frame};
    }
    return {Seh32DispatchOutcome::Unhandled, walk.code, walk.depth, frame};
}

}  // namespace vitreo::cli
