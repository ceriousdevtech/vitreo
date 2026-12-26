#pragma once
/// @file seh_dispatch32.hpp
/// @brief The x86 `fs:[0]` registration-chain dispatch shared by every 32-bit
/// dispatch site (run loop, guest callbacks, native32).
///
/// Each site still owns what surrounds the dispatch -- the vectored handlers
/// that run first, the exception record it reports, and how the process or
/// callback ends when nothing resumed the thread. The record, the chain walk,
/// the top-level filter and the scratch they run on live here once.
///
/// Measured on Windows (tests/oracle_data/seh32_dispatch_contract_probe.expected):
/// - ExceptionNestedException sets EXCEPTION_NESTED_CALL in the record and
///   raises the nested frame to the larger of it and the DispatcherContext
///   the handler (or the protector) wrote. Every frame is still called; the
///   flag is cleared after the nested frame's handler returns.
/// - ContinueExecution of a noncontinuable exception raises
///   STATUS_NONCONTINUABLE_EXCEPTION, and any disposition other than 0..2
///   raises STATUS_INVALID_DISPOSITION; both are noncontinuable, chain the
///   original record, and are dispatched from the current `fs:[0]`. Their
///   ExceptionAddress and CONTEXT EIP are an ntdll address.
/// - The top-level filter runs only when the walk reaches the thread-start
///   frame, the inner of the two registrations each thread starts with. A
///   chain the guest emptied, replaced or corrupted ends without it; an
///   unwritable stack runs no handler at all. Both end the process with the
///   exception code.

#include <vitreo/common.hpp>
#include "runtime/execution/guest_run_loop.hpp"
#include "winapi/fwd.hpp"

namespace vitreo {
class GuestMemory;
namespace cpu { struct CpuState; }
} // namespace vitreo

namespace vitreo::cli {

/// Dispatcher scratch below the faulting ESP: the CONTEXT, then the
/// EXCEPTION_RECORD, then the DispatcherContext DWORD passed to each frame
/// handler. Frame handlers run on @c scratch_esp.
struct Seh32DispatchFrame {
    u32 scratch_esp;
    u32 ctx_addr;
    u32 erec_addr;
    u32 disp_ctx_addr;
};

[[nodiscard]] Seh32DispatchFrame seh32_dispatch_frame(u32 esp);

/// Write the EXCEPTION_RECORD, the CONTEXT of @p cpu, and a zero
/// DispatcherContext into @p frame. True when the record and the context were
/// both written.
bool write_seh32_dispatch_records(GuestMemory& memory, cpu::CpuState& cpu,
                                  const Seh32DispatchFrame& frame,
                                  u32 code, u32 flags, u32 address,
                                  u32 num_params, const u32* params);

/// A #BP trap left EIP past the instruction. Windows reports the breakpoint
/// address (end - 1) as ExceptionAddress and as the handlers' EIP, with one
/// parameter, 0 (int3_record_probe.x86.expected). Applies to a
/// STATUS_BREAKPOINT a JIT helper raised; other raises are left alone.
void adjust_seh32_helper_breakpoint(cpu::CpuState& cpu, bool from_helper,
                                    u32 code, u32& address, u32& num_params,
                                    u32* params);

/// Diagnostics of a dispatch; none of them changes what the guest sees.
struct Seh32ChainWalkOptions {
    /// Prefix for log lines and RtlUnwind/catch-entry traces.
    const char* site = "seh32";
    /// Warn when ContinueExecution resumes with the faulting EIP/EAX/ECX/EDX
    /// unchanged (a resume loop). Only meaningful for CPU faults.
    bool warn_unchanged_resume = false;
    /// Print the C++ throw and the per-frame catch search (VITREO_CXX_EH_DIAG).
    bool cxx_eh_diag = false;
};

struct Seh32ChainWalkResult {
    bool handled;
    /// Registrations visited, including skipped ones.
    u32 depth;
    /// The exception left unhandled and the scratch holding its record: the
    /// one walked, or one the dispatcher raised while walking it.
    u32 code;
    Seh32DispatchFrame frame;
    /// The walk stopped at the thread-start frame
    /// (cpu::seh32_thread_start_handler_addr), where the top-level filter
    /// runs.
    bool reached_thread_start = false;
    /// The walk stopped at the system frame of a callback level
    /// (seh32_callback_boundary_at) instead.
    Seh32CallbackBoundary boundary{};
    /// The registration it stopped at.
    u32 stop_frame = 0;
};

/// Walk the registration chain from @p first_frame for an exception already
/// written into @p frame. Each frame's handler is called under a nested
/// registration (invoke_seh32_frame_handler); a C++ exception whose frame
/// handler tail-jumps into the hosted `__CxxFrameHandler3` is dispatched by
/// that personality instead. Handled when a handler returned
/// ExceptionContinueExecution (CPU resumed from the CONTEXT), a catch was
/// entered, an RtlUnwind continuation was taken, or a handler ended the
/// process.
[[nodiscard]] Seh32ChainWalkResult walk_seh32_chain(
    cpu::CpuState& cpu, GuestMemory& memory,
    winapi::ThunkRegistry& thunk_registry,
    winapi::ProcessManager& process_mgr,
    u32 code, u32 first_frame,
    const Seh32DispatchFrame& frame,
    const Seh32ChainWalkOptions& options);

/// An exception to dispatch through the registration chain.
struct Seh32Exception {
    u32 code;
    u32 flags;
    u32 address;
    u32 num_params;
    const u32* params;
    /// ExceptionRecord: the record an unwinder raise is about, else 0.
    u32 record;
};

enum class Seh32DispatchOutcome : u8 {
    /// A frame handler, a catch, an unwind or the top-level filter resumed
    /// the thread, or a handler ended the process.
    Handled,
    /// The chain, and the top-level filter if the walk reached the
    /// thread-start frame, left it unhandled.
    Unhandled,
    /// The record or the CONTEXT could not be written below ESP; no handler
    /// ran.
    NoRecord,
    /// The system frame of callback level boundary_level took it
    /// (CallbackExceptionPolicy::Swallow) and the frames above it are
    /// unwound; that level returns its failure to the system call.
    Swallowed,
};

struct Seh32DispatchResult {
    Seh32DispatchOutcome outcome;
    /// The exception that ends the process when not handled.
    u32 code;
    /// Registrations visited.
    u32 depth;
    /// Where the record and CONTEXT of the exception dispatched were written.
    Seh32DispatchFrame frame;
    /// Swallowed: the callback level whose system frame took it.
    int boundary_level = -1;
};

/// Frame-based dispatch of one exception after the vectored handlers: write
/// the record and CONTEXT below ESP, walk `fs:[0]`, then the frame the walk
/// stopped at (seh_callback_unhandled_probe):
///  - the thread-start frame: the top-level filter; unless it resumes, every
///    registration above the start frame is unwound with STATUS_UNWIND and
///    the outcome is Unhandled, with the code;
///  - a callback's Swallow frame: no filter; the registrations above it are
///    unwound with STATUS_UNWIND (Swallowed);
///  - a callback's FatalUserCallback frame: the filter; unless it resumes,
///    Unhandled with STATUS_FATAL_USER_CALLBACK_EXCEPTION, nothing unwound.
[[nodiscard]] Seh32DispatchResult dispatch_seh32_exception(
    cpu::CpuState& cpu, GuestMemory& memory,
    winapi::ThunkRegistry& thunk_registry,
    winapi::ProcessManager& process_mgr,
    const Seh32Exception& exception,
    const Seh32ChainWalkOptions& options);

} // namespace vitreo::cli
