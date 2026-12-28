// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// Execution loop: guest callbacks (run_guest_callback). Split out of
// guest_run_loop.cpp as verbatim code motion.

#include "runtime/execution/guest_run_loop.hpp"
#include "runtime/execution/guest_run_loop_internal.hpp"
#if defined(VITREO_ARCH_X86_64)
#include "runtime/execution/native32_loop.hpp"
#include "runtime/execution/native64_loop.hpp"
#endif
#include "core/cpu/state/cpu_state.hpp"
#include "core/cpu/interpreter/interpreter.hpp"
#include "core/cpu/decode/decoder.hpp"
#include "core/cpu/jit/block_cache.hpp"
#include "core/cpu/jit/jit_compiler.hpp"
#include "core/cpu/jit/jit_helpers.hpp"
#include "core/cpu/jit/hot_block_dump.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/system/ntdll/thread/thread_diag.hpp"
#include "winapi/system/ntdll/thread/thread_suspend.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/kernel32/system/time.hpp"
#include "winapi/kernel32/system/kuser_shared_data.hpp"
#include "winapi/networking/networking_switches.hpp"
#include "winapi/media/winmm/winmm.hpp"
#include "graphics/common/autorelease_scope.hpp"
#include "graphics/common/perf_diag.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/memory/mem_watch.hpp"
#include "core/cpu/seh/seh32.hpp"
#include "core/cpu/lock_prefix.hpp"
#include "winapi/msvcrt/runtime/cxx_eh.hpp"
#include <vitreo/diagnostics.hpp>
#include "core/base/perf_window.hpp"
#include "runtime/diagnostics/pc_trace.hpp"
#include "runtime/diagnostics/hostcall_ring.hpp"
#include "runtime/diagnostics/callstream.hpp"
#include "runtime/execution/exception_dispatch.hpp"
#include "runtime/execution/block_decoder.hpp"
#include "runtime/execution/exception_dispatch32.hpp"
#include "runtime/execution/stack_guard_growth.hpp"
#include "runtime/execution/seh_dispatch32.hpp"
#include "runtime/diagnostics/fault_report.hpp"
#include "runtime/execution/thunk_fast_path.hpp"
#include "runtime/execution/thunk_direct.hpp"
#include "runtime/execution/thunk_inchain.hpp"
#include "runtime/execution/runtime_execution_switches.hpp"
#include <atomic>
#include <array>
#include <chrono>
#include <thread>
#include <cstdio>
#include <limits>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <algorithm>
#include <unordered_map>
#include <mutex>
#include <execinfo.h>
#include <unistd.h>
#include <vector>
#include <mach/mach_time.h>
#include <csignal>
#ifdef __aarch64__
#include <arm_neon.h>
#endif

namespace vitreo::cli {

// =============================================================================
// run_guest_callback -- execute a guest callback function (WndProc, etc.)
// =============================================================================

namespace {
thread_local bool t_seh32_handler_left_dispatcher = false;
} // namespace

void mark_seh32_handler_left_dispatcher() noexcept {
    t_seh32_handler_left_dispatcher = true;
}

bool consume_seh32_handler_left_dispatcher() noexcept {
    const bool left = t_seh32_handler_left_dispatcher;
    t_seh32_handler_left_dispatcher = false;
    return left;
}

namespace {
std::function<void()> g_thread_start_hook;
} // namespace

void set_thread_start_hook(std::function<void()> hook) {
    g_thread_start_hook = std::move(hook);
}

// =============================================================================
// run_guest_callback's steps. Each is a piece of that one function, kept in
// this translation unit; the ones on the per-instruction and per-API-call path
// are force-inlined into it.
// =============================================================================

namespace {

/// What a step of the callback loop asks its caller to do next.
enum class CbStep : u8 {
    Next,      ///< fall through to the following step
    Continue,  ///< start the next loop iteration
    Break,     ///< leave the loop and restore the caller's registers
    Return,    ///< return CallbackRun::return_value without restoring
};

constexpr usize CB_TRACE_SIZE = 32;

/// The interrupted host call's guest registers, saved at callback entry.
struct SavedCallbackRegisters {
    u64 rip;
    u64 rsp;
    u64 rax;
    u64 rcx;
    u64 rdx;
    u64 rbx;
    u64 rbp;
    u64 rsi;
    u64 rdi;
    u64 r8;
    u64 r9;
    u64 r10;
    u64 r11;
    u64 r12;
    u64 r13;
    u64 r14;
    u64 r15;
    decltype(cpu::CpuState::flags) flags;
    decltype(cpu::CpuState::flag_op) flag_op;
    u64 flag_src;
    u64 flag_dst;
    decltype(cpu::CpuState::sse) sse;
    decltype(cpu::CpuState::avx) avx;
};

[[gnu::always_inline]] inline SavedCallbackRegisters capture_callback_registers(
    cpu::CpuState& cpu) {
    return SavedCallbackRegisters{
        cpu.rip,
        cpu.sp(),
        cpu.gpr.get64(static_cast<u8>(cpu::RegIndex::RAX)),
        cpu.gpr.get64(static_cast<u8>(cpu::RegIndex::RCX)),
        cpu.gpr.get64(static_cast<u8>(cpu::RegIndex::RDX)),
        cpu.gpr.get64(static_cast<u8>(cpu::RegIndex::RBX)),
        cpu.gpr.get64(static_cast<u8>(cpu::RegIndex::RBP)),
        cpu.gpr.get64(static_cast<u8>(cpu::RegIndex::RSI)),
        cpu.gpr.get64(static_cast<u8>(cpu::RegIndex::RDI)),
        cpu.gpr.get64(static_cast<u8>(cpu::RegIndex::R8)),
        cpu.gpr.get64(static_cast<u8>(cpu::RegIndex::R9)),
        cpu.gpr.get64(static_cast<u8>(cpu::RegIndex::R10)),
        cpu.gpr.get64(static_cast<u8>(cpu::RegIndex::R11)),
        cpu.gpr.get64(static_cast<u8>(cpu::RegIndex::R12)),
        cpu.gpr.get64(static_cast<u8>(cpu::RegIndex::R13)),
        cpu.gpr.get64(static_cast<u8>(cpu::RegIndex::R14)),
        cpu.gpr.get64(static_cast<u8>(cpu::RegIndex::R15)),
        cpu.flags,
        cpu.flag_op,
        cpu.flag_src,
        cpu.flag_dst,
        cpu.sse,
        cpu.avx,
    };
}

void restore_callback_registers(cpu::CpuState& cpu,
                                const SavedCallbackRegisters& saved) {
    cpu.rip = saved.rip;
    cpu.set_sp(saved.rsp);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::RAX), saved.rax);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::RCX), saved.rcx);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::RDX), saved.rdx);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::RBX), saved.rbx);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::RBP), saved.rbp);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::RSI), saved.rsi);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::RDI), saved.rdi);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R8),  saved.r8);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R9),  saved.r9);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R10), saved.r10);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R11), saved.r11);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R12), saved.r12);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R13), saved.r13);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R14), saved.r14);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R15), saved.r15);
    cpu.flags = saved.flags;
    cpu.flag_op = saved.flag_op;
    cpu.flag_src = saved.flag_src;
    cpu.flag_dst = saved.flag_dst;
    cpu.sse = saved.sse;
    cpu.avx = saved.avx;
}

constexpr u32 kSeh32ChainEnd = 0xFFFFFFFFu;

/// Start this thread's record of the blocks it runs, when a diagnostic that
/// prints it is on.
void start_thread_trace() {
    static const bool wanted = ::vitreo::detail::g_trace_enabled ||
                               switches::networking::tls_ring.enabled();
    if (!wanted) return;
    static thread_local const auto ring = std::make_unique<ThreadTraceRing>();
    ring->idx = 0;
    t_thread_trace = ring.get();
}

/// One run_guest_callback on this thread (t_callback_levels, outermost
/// first).
struct CallbackLevel {
    CallbackExceptionPolicy policy;
    /// x86: fs:[0] at entry.
    u32 entry_seh_head;
    /// x86: the highest address of the callback's own frame (its
    /// arguments); guest code running with ESP above it is in a frame of a
    /// caller's. UINT64_MAX: a thread's start routine, the base of its
    /// thread.
    u64 frame_top;
    const SavedCallbackRegisters& interrupted;
};
thread_local std::vector<CallbackLevel> t_callback_levels;

/// Callback levels being left, because a frame below them took an exception
/// raised in them. On Windows those levels' host frames are simply
/// abandoned; here each returns normally to the host code that entered it
/// (its RAII state goes with it), that host code's own thunk return is a
/// control transfer, and no level it enters meanwhile runs any guest code.
struct CallbackLevelExit {
    bool active = false;
    /// Levels above this index leave; -1 is the thread's base loop.
    int keep = -1;
    /// True: a caller's frame took it, and the guest resumes at @c state
    /// once the host call level @c keep made returns. False: a system frame
    /// of level keep + 1 swallowed it, and that level returns 0.
    bool resume = false;
    SavedCallbackRegisters state{};
};
thread_local CallbackLevelExit t_level_exit;

[[nodiscard]] int current_callback_level() noexcept {
    return static_cast<int>(t_callback_levels.size()) - 1;
}

/// The level innermost on the thread whose frames hold @p sp.
[[nodiscard]] int callback_level_holding(u64 sp, int below) noexcept {
    for (int i = below - 1; i >= 0; --i) {
        if (sp <= t_callback_levels[static_cast<usize>(i)].frame_top) return i;
    }
    return -1;
}

/// x86: the guest went on in a caller's frame below the host code that
/// entered level @p level (a caller's registration took the exception, or
/// a longjmp left the callback).
void leave_callback_levels_resuming(int level, cpu::CpuState& cpu) {
    resume_at_callback_level(callback_level_holding(cpu.sp(), level), cpu);
}

[[nodiscard]] bool leaving_callback_level(int level) noexcept {
    return t_level_exit.active && level > t_level_exit.keep;
}

/// x86: ESP and @p frame_top lie on the stack the TEB names (NT_TIB
/// StackLimit..StackBase); after a fiber switch the callback's frame does
/// not.
[[nodiscard]] bool on_one_thread_stack32(GuestMemory& memory,
                                         const cpu::CpuState& cpu,
                                         u64 frame_top) {
    const GuestAddr teb = cpu.seg.fs_desc.base;
    const u32 stack_base = memory.read_u32(teb + 0x04).value_or(0);
    const u32 stack_limit = memory.read_u32(teb + 0x08).value_or(0);
    return cpu.sp() >= stack_limit && cpu.sp() <= stack_base &&
           frame_top >= stack_limit && frame_top <= stack_base;
}

struct ThreadDetachGuard {
    winapi::ModuleManager* modules;
    winapi::ProcessManager* process;
    winapi::ThreadSuspendRegistry::PublishGuard& control;
    ~ThreadDetachGuard() {
        // Windows sends DLL_PROCESS_DETACH, not one DLL_THREAD_DETACH per
        // worker, when process termination is already in progress.
        // Learn TerminateThread: DLLs are not notified.
        if (modules != nullptr && process != nullptr &&
            !process->has_exited() &&
            !winapi::ThreadSuspendRegistry::instance().is_terminating(
                winapi::ThreadManager::get_current_thread_id_static())) {
            {
                // It may wait for the loader lock. As in a call of FreeLibrary,
                // a thread that owns the lock can suspend this one meanwhile.
                const winapi::ThreadSuspendRegistry::HostCallScope host_call;
                winapi::ThreadManager::run_procedure_end();
            }
            auto& loader = modules->loader_mutex();
            for (;;) {
                control.checkpoint();
                if (control.terminate_requested() || process->has_exited()) return;
                if (loader.acquire([&] {
                        return control.suspend_pending() || process->has_exited();
                    })) {
                    break;
                }
            }
            std::unique_lock<winapi::ntdll::LoaderLock> loader_lock(
                loader, std::adopt_lock);
            modules->notify_thread_detach();
        }
    }
};

/// See run_guest_callback, where the one instance is declared.
struct UnhandledThreadEntryExit {
    const bool thread_entry;
    /// An exception the dispatch left unhandled ends the process from this
    /// callback (x86: every one; x64: a start routine, or a callback
    /// entered under CallbackExceptionPolicy::PassToCaller).
    const bool ends_process;
    /// The process then ends with STATUS_FATAL_USER_CALLBACK_EXCEPTION.
    const bool fatal_user_callback;
    winapi::ProcessManager& process;
    u32 code{0};
    bool armed{false};
    void arm(u32 exception_code) noexcept {
        code = exception_code;
        armed = true;
    }
    ~UnhandledThreadEntryExit() {
        if (!ends_process || !armed || process.has_exited()) return;
        if (fatal_user_callback) code = cpu::STATUS_FATAL_USER_CALLBACK_EXCEPTION;
        std::fprintf(stderr,
            "[callback] exception 0x%08x left %s unhandled: terminating "
            "the process with it\n", code,
            thread_entry ? "a thread's start routine" : "a guest callback");
        // Stop peer threads before publishing the fatal exit. Unlike
        // ExitProcess, this path does not run DLL process detach.
        if (process.begin_process_detach(code)) {
            process.exit_process(code);
        }
    }
};

/// One run_guest_callback call: its arguments, the objects it owns, and the
/// loop state its steps share.
struct CallbackRun {
    cpu::CpuState& cpu;
    GuestMemory& memory;
    winapi::ThunkRegistry& thunk_registry;
    winapi::ProcessManager& process_mgr;
    const u64 func_addr;
    const u64* const args;
    const usize arg_count;
    const bool is_64bit;
    bool* const completed_normally;
    const GuestCallbackKind kind;
    const u32 seh_abandon_ctx_addr;
    const u32 seh_abandon_esp_min;
    GuestCallbackReturnState* const return_state;
    const bool enter_at_context;
    /// run_guest_callback's per-thread nesting depth (its function-local
    /// thread_local).
    int& callback_depth;
    const SavedCallbackRegisters& saved;

    // x86: the highest stack address the callee's own frame reaches (its
    // arguments). A callee that has moved ESP above it can no longer return
    // here -- it has transferred control to a frame of its caller's.
    u64 x86_callback_frame_top{0};

    // The execution backend, chosen once per call.
    cpu::Interpreter* interp{nullptr};
    winapi::Marshaler* marshaler{nullptr};
    FastThunkAddrs* cb_fast_thunks{nullptr};
    cpu::jit::BlockCache* cb_block_cache{nullptr};
    cpu::jit::JitCompiler* cb_jit_compiler{nullptr};
    bool cb_block_cache_enabled{false};
    bool cb_jit_enabled{false};
    bool trace_selected{false};
    bool trace_jit{false};
    u64 sentinel_check{0};
    winapi::ThreadSuspendRegistry::PublishGuard* suspend_guard{nullptr};
    UnhandledThreadEntryExit* unhandled_exit{nullptr};
    InChainThunkEnv* inchain_env{nullptr};
    /// This call's index in t_callback_levels.
    int level{-1};
    bool callback_progress_diag{false};
    std::chrono::steady_clock::time_point callback_progress_last{};

    // Loop state.
    u64 result{0};
    /// The value a CbStep::Return step hands back.
    u64 return_value{0};
    const char* stop_stage{"entry"};
    cpu::ExecResult stop_result{cpu::ExecResult::Continue};
    u64 stop_rip{0};
    int stop_interrupt{-1};
    int stop_exception{-1};
    u64 cb_trace_rips[CB_TRACE_SIZE]{};
    usize cb_trace_idx{0};
};

[[gnu::cold]] void report_thread_entry_stop(const CallbackRun& run) {
    if ((run.kind != GuestCallbackKind::ThreadEntry && !run.enter_at_context) ||
        (run.sentinel_check != 0 && run.cpu.rip == run.sentinel_check) ||
        (run.suspend_guard != nullptr && run.suspend_guard->terminate_requested()) ||
        (run.process_mgr.has_exited() && run.stop_result == cpu::ExecResult::Continue) ||
        (!switches::runtime_execution::exception_diag.read_now() &&
         !winapi::thread_diag_enabled())) {
        return;
    }
    const u64 instruction = run.stop_rip != 0 ? run.stop_rip : run.cpu.rip;
    constexpr char hex[] = "0123456789abcdef";
    char bytes[17]{};
    for (usize index = 0; index < sizeof(bytes) / 2; ++index) {
        const auto byte = run.memory.read_u8(instruction + index);
        bytes[2 * index] = byte.is_ok() ? hex[byte.value() >> 4] : '?';
        bytes[2 * index + 1] = byte.is_ok() ? hex[byte.value() & 15] : '?';
    }
    std::fprintf(stderr,
        "[thread-entry-stop] pid=%d tid=%u stage=%s start=0x%llx "
        "rip=0x%llx instruction=0x%llx exec=%d interrupt=%d exception=%d "
        "bytes=%s process_exited=%d pending_unwind=%d depth=%d\n",
        static_cast<int>(::getpid()), winapi::ThreadManager::get_current_thread_id_static(),
        run.stop_stage, static_cast<unsigned long long>(run.func_addr),
        static_cast<unsigned long long>(run.cpu.rip),
        static_cast<unsigned long long>(instruction),
        run.stop_result == cpu::ExecResult::Continue ? -1 : static_cast<int>(run.stop_result),
        run.stop_interrupt, run.stop_exception, bytes,
        run.process_mgr.has_exited() ? 1 : 0, run.cpu.pending_unwind.active ? 1 : 0,
        run.callback_depth);
}

// Validate the guest stack before touching CpuState. Wrapping subtraction
// here previously produced addresses near UINT64_MAX which the memory TLB
// then accepted (its bound formed addr + size, which overflows), yielding a
// wild host pointer and a host SIGBUS instead of a guest fault.
// False: the callback must not run (ExceptionContinueSearch).
[[gnu::always_inline]] inline bool callback_stack_usable(CallbackRun& run) {
    cpu::CpuState& cpu = run.cpu;
    GuestMemory& memory = run.memory;
    const u64 func_addr = run.func_addr;
    const u64* const args = run.args;
    const usize arg_count = run.arg_count;
    const bool is_64bit = run.is_64bit;
    int& s_callback_depth = run.callback_depth;
    const u64 saved_rsp = run.saved.rsp;
    const u64 arch_max = is_64bit ? std::numeric_limits<u64>::max()
                                  : static_cast<u64>(std::numeric_limits<u32>::max());
    const u64 x64_stack_arg_bytes = arg_count > 4
        ? static_cast<u64>(arg_count - 4) * sizeof(u64)
        : 0;
    // x64: 32B shadow + stack arguments + 16B alignment slack + 8B
    // sentinel. x86: one 32-bit word per physical ABI slot + sentinel.
    const u64 required = is_64bit
        ? (0x28ull + x64_stack_arg_bytes + 0x10ull + 8ull)
        : (static_cast<u64>(arg_count) * sizeof(u32) + sizeof(u32));

    const bool bad_sp =
        saved_rsp == 0 ||
        saved_rsp == std::numeric_limits<u64>::max() ||
        saved_rsp > arch_max ||
        saved_rsp < required;

    if (bad_sp) {
        std::fprintf(stderr,
            "[callback] invalid %s stack: func=0x%llx rsp=0x%llx required=%llu "
            "args=%zu depth=%d\n",
            is_64bit ? "x64" : "x86",
            static_cast<unsigned long long>(func_addr),
            static_cast<unsigned long long>(saved_rsp),
            static_cast<unsigned long long>(required),
            arg_count, s_callback_depth);
        return false;
    }

    const u64 stack_bottom = saved_rsp - required;
    if (!memory.is_range_writable(stack_bottom,
                                  static_cast<usize>(required), is_64bit)) {
        GuestAddr mapped_base = 0;
        usize mapped_size = 0;
        MemoryProtection mapped_protection = MemoryProtection::None;
        const bool mapped = memory.query_region(
            stack_bottom, mapped_base, mapped_size, mapped_protection);
        const GuestAddr teb = static_cast<GuestAddr>(
            is_64bit ? cpu.seg.gs_desc.base : cpu.seg.fs_desc.base);
        const u64 teb_stack_base =
            is_64bit ? memory.read_u64(teb + 0x08).value_or(0)
                     : memory.read_u32(teb + 0x04).value_or(0);
        const u64 teb_stack_limit =
            is_64bit ? memory.read_u64(teb + 0x10).value_or(0)
                     : memory.read_u32(teb + 0x08).value_or(0);
        std::fprintf(stderr,
            "[callback] callback stack not writable: func=0x%llx "
            "range=[0x%llx,0x%llx) depth=%d tid=%u teb=0x%llx "
            "teb_stack=[0x%llx,0x%llx) mapped=%d "
            "region=[0x%llx,+0x%zx) protection=0x%x "
            "argc=%zu args=[0x%llx,0x%llx,0x%llx,0x%llx]\n",
            static_cast<unsigned long long>(func_addr),
            static_cast<unsigned long long>(stack_bottom),
            static_cast<unsigned long long>(saved_rsp), s_callback_depth,
            winapi::ThreadManager::get_current_thread_id_static(),
            static_cast<unsigned long long>(teb),
            static_cast<unsigned long long>(teb_stack_limit),
            static_cast<unsigned long long>(teb_stack_base),
            mapped ? 1 : 0,
            static_cast<unsigned long long>(mapped_base), mapped_size,
            static_cast<unsigned>(mapped_protection), arg_count,
            static_cast<unsigned long long>(
                arg_count > 0 ? args[0] : 0),
            static_cast<unsigned long long>(
                arg_count > 1 ? args[1] : 0),
            static_cast<unsigned long long>(
                arg_count > 2 ? args[2] : 0),
            static_cast<unsigned long long>(
                arg_count > 3 ? args[3] : 0));
        return false;
    }
    return true;
}

// Restore everything saved above and bail out without entering guest code.
// Used when a stack write fails partway through argument construction.
u64 restore_and_fail(CallbackRun& run, const char* what, u64 target) {
    cpu::CpuState& cpu = run.cpu;
    const u64 func_addr = run.func_addr;
    bool* const completed_normally = run.completed_normally;
    int& s_callback_depth = run.callback_depth;
    const u64 saved_rip = run.saved.rip;
    const u64 saved_rsp = run.saved.rsp;
    const u64 saved_rax = run.saved.rax;
    const u64 saved_rcx = run.saved.rcx;
    const u64 saved_rdx = run.saved.rdx;
    const u64 saved_rbx = run.saved.rbx;
    const u64 saved_rbp = run.saved.rbp;
    const u64 saved_rsi = run.saved.rsi;
    const u64 saved_rdi = run.saved.rdi;
    const u64 saved_r8 = run.saved.r8;
    const u64 saved_r9 = run.saved.r9;
    const u64 saved_r10 = run.saved.r10;
    const u64 saved_r11 = run.saved.r11;
    const u64 saved_r12 = run.saved.r12;
    const u64 saved_r13 = run.saved.r13;
    const u64 saved_r14 = run.saved.r14;
    const u64 saved_r15 = run.saved.r15;
    const auto& saved_flags = run.saved.flags;
    const auto& saved_flag_op = run.saved.flag_op;
    const auto& saved_flag_src = run.saved.flag_src;
    const auto& saved_flag_dst = run.saved.flag_dst;
    const auto& saved_sse = run.saved.sse;
    const auto& saved_avx = run.saved.avx;
    std::fprintf(stderr,
        "[callback] %s failed: func=0x%llx rsp=0x%llx target=0x%llx depth=%d\n",
        what,
        static_cast<unsigned long long>(func_addr),
        static_cast<unsigned long long>(saved_rsp),
        static_cast<unsigned long long>(target), s_callback_depth);
    cpu.rip = saved_rip;
    cpu.set_sp(saved_rsp);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::RAX), saved_rax);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::RCX), saved_rcx);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::RDX), saved_rdx);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::RBX), saved_rbx);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::RBP), saved_rbp);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::RSI), saved_rsi);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::RDI), saved_rdi);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R8),  saved_r8);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R9),  saved_r9);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R10), saved_r10);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R11), saved_r11);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R12), saved_r12);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R13), saved_r13);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R14), saved_r14);
    cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R15), saved_r15);
    cpu.flags = saved_flags;
    cpu.flag_op = saved_flag_op;
    cpu.flag_src = saved_flag_src;
    cpu.flag_dst = saved_flag_dst;
    cpu.sse = saved_sse;
    cpu.avx = saved_avx;
    if (completed_normally != nullptr) *completed_normally = false;
    return cpu::ExceptionContinueSearch;
}

// Builds the callee's entry frame (arguments, return sentinel) on the guest
// stack. False: a stack write failed; run.return_value is the result.
[[gnu::always_inline]] inline bool build_callback_entry_frame(CallbackRun& run) {
    cpu::CpuState& cpu = run.cpu;
    GuestMemory& memory = run.memory;
    const u64 func_addr = run.func_addr;
    const u64* const args = run.args;
    const usize arg_count = run.arg_count;
    const bool is_64bit = run.is_64bit;
    const GuestCallbackKind kind = run.kind;
    const bool enter_at_context = run.enter_at_context;
    u64& x86_callback_frame_top = run.x86_callback_frame_top;
    const u64 saved_rsp = run.saved.rsp;
    if (enter_at_context) {
        // Exact-context entry: nothing is pushed and no register changes.
    } else if (is_64bit) {
        // Microsoft x64 calling convention: RCX, RDX, R8, R9, then
        // eight-byte stack slots after the 32-byte shadow store.
        const u64 stack_arg_count = arg_count > 4
            ? static_cast<u64>(arg_count - 4)
            : 0;
        const u64 stack_arg_bytes = stack_arg_count * sizeof(u64);
        u64 new_sp = saved_rsp - 0x28 - stack_arg_bytes;
        new_sp &= ~0xFULL;  // 16-byte align

        // Push return sentinel
        new_sp -= 8;
        if (memory.write_u64(new_sp, CALLBACK_RETURN_SENTINEL).is_err()) {
            run.return_value = restore_and_fail(run, "x64 sentinel push", new_sp);
            return false;
        }

        // Set up register arguments (WndProc: HWND, UINT, WPARAM, LPARAM)
        if (arg_count > 0) cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::RCX), args[0]);
        if (arg_count > 1) cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::RDX), args[1]);
        if (arg_count > 2) cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R8),  args[2]);
        if (arg_count > 3) cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R9),  args[3]);
        // Microsoft x64 ABI: a FLOAT/DOUBLE among the first four arguments
        // travels in XMM0-3 instead (IDWriteTextRenderer::DrawGlyphRun's
        // baseline origin). Load both, as an MSVC caller of an unprototyped
        // function does; XMM0-5 are volatile, so the callee owns them.
        for (usize index = 0; index < arg_count && index < 4; ++index) {
            cpu.sse.xmm[index].u64_[0] = args[index];
            cpu.sse.xmm[index].u64_[1] = 0;
        }

        for (usize index = 4; index < arg_count; ++index) {
            const u64 address = new_sp + 0x28 +
                static_cast<u64>(index - 4) * sizeof(u64);
            if (memory.write_u64(address, args[index]).is_err()) {
                run.return_value = restore_and_fail(run, "x64 stack argument write", address);
                return false;
            }
        }

        // Microsoft x64 ABI: a callee entered by CALL sees RSP ≡ 8 (mod 16).
        // Entering guest code on any other alignment makes every aligned XMM
        // spill the guest's compiler placed at a fixed frame offset #GP, so
        // this is a hard invariant of the frame built above, not a preference.
        if ((new_sp & 0xFu) != 8u) {
            std::fprintf(stderr,
                "[abi-align] VIOLATION x64 guest entry kind=%d func=0x%llx "
                "entry_rsp=0x%llx mod16=%llu (expected 8) caller_rsp=0x%llx\n",
                static_cast<int>(kind),
                static_cast<unsigned long long>(func_addr),
                static_cast<unsigned long long>(new_sp),
                static_cast<unsigned long long>(new_sp & 0xFu),
                static_cast<unsigned long long>(saved_rsp));
        }
        cpu.set_sp(new_sp);
    } else {
        // x86 cdecl/stdcall: push args right-to-left, then return address
        u64 new_sp = saved_rsp;

        // Push arguments in reverse order. The range was validated above, so a
        // failure here means the mapping changed underneath us -- bail out with
        // the CPU state restored rather than entering the guest on a half-built
        // frame.
        for (usize i = arg_count; i > 0; --i) {
            new_sp -= 4;
            if (memory.write_u32(new_sp, static_cast<u32>(args[i - 1])).is_err()) {
                run.return_value = restore_and_fail(run, "x86 argument push", new_sp);
                return false;
            }
        }

        // Push return sentinel (truncated to 32-bit)
        new_sp -= 4;
        if (memory.write_u32(new_sp,
                static_cast<u32>(CALLBACK_RETURN_SENTINEL & 0xFFFFFFFF)).is_err()) {
            run.return_value = restore_and_fail(run, "x86 sentinel push", new_sp);
            return false;
        }

        cpu.set_sp(new_sp);
        x86_callback_frame_top = new_sp + 4 + 4 * static_cast<u64>(arg_count);
    }
    return true;
}

// Picks the callback's execution backend: decoded-block cache, native JIT,
// or the interpreter for a selected entry.
[[gnu::always_inline]] inline void select_callback_backend(CallbackRun& run) {
    cpu::CpuState& cpu = run.cpu;
    const u64 func_addr = run.func_addr;
    const bool is_64bit = run.is_64bit;
    const GuestCallbackKind kind = run.kind;
    // Grab per-thread JIT state (set by run_execution_loop or worker thread init)
    auto* cb_block_cache  = t_block_cache;
    auto* cb_jit_compiler = t_jit_compiler;
    // Keep decoded-block reuse independent from native callback codegen so
    // the interpreter A/B path still avoids decoding hot blocks repeatedly.
    const bool cb_block_cache_enabled =
        t_jit_enabled && cb_block_cache != nullptr;
    // Native callback JIT is the production default for both x86 and x64.
    // VITREO_CALLBACK_JIT=0 remains available for correctness bisection.
    // The environment is read once: every guest callback enters here (a
    // worker thread's task, a timer, a window procedure), and getenv walks
    // the block under the C library's environment lock each time.
    // -1: variable not set; 0 / 1: its stated value.
    static const int cb_jit_env = [] {
        const char* v = switches::runtime_execution::callback_jit.c_str();
        if (v == nullptr) return -1;
        return (std::strcmp(v, "0") == 0 || std::strcmp(v, "false") == 0 ||
                std::strcmp(v, "FALSE") == 0 || std::strcmp(v, "off") == 0 ||
                std::strcmp(v, "OFF") == 0 || std::strcmp(v, "no") == 0 ||
                std::strcmp(v, "NO") == 0)
                   ? 0
                   : 1;
    }();
    static const bool jit_64bit_disabled =
        std::getenv("VITREO_JIT_64BIT_DISABLE") != nullptr;
    // Diagnose a callback against the interpreter without changing the
    // execution backend for startup or for unrelated callbacks.
    static const u64 interpret_entry = []() -> u64 {
        const char* value = switches::runtime_execution::callback_interpret_entry.c_str();
        if (value == nullptr) return 0;
        char* end = nullptr;
        const u64 entry = std::strtoull(value, &end, 0);
        return end != value && *end == '\0' ? entry : 0;
    }();
    bool cb_jit_requested = native_callback_jit_default(is_64bit, kind);
    if (cb_jit_env >= 0) cb_jit_requested = cb_jit_env != 0;
    const bool interpret_selected = interpret_entry != 0 && func_addr == interpret_entry;
    static const bool trace_selected_entry =
        switches::runtime_execution::callback_trace_interpreted.enabled();
    const bool trace_selected = interpret_selected && trace_selected_entry;
    static const u64 jit_trace_entry = [] {
        const char* value = switches::runtime_execution::callback_trace_jit_entry.c_str();
        if (value == nullptr) return u64{0};
        char* end = nullptr;
        const u64 entry = std::strtoull(value, &end, 0);
        return end != value && *end == '\0' ? entry : u64{0};
    }();
    const bool trace_jit = jit_trace_entry != 0 && func_addr == jit_trace_entry &&
                           pctrace_enabled();
    if (interpret_selected) {
        cb_jit_requested = false;
        std::fprintf(stderr, "[callback] interpreting entry=0x%llx sp=0x%llx\n",
                     static_cast<unsigned long long>(func_addr),
                     static_cast<unsigned long long>(cpu.gpr.rsp));
    }
    bool  cb_jit_enabled  = cb_jit_requested && t_jit_enabled && cb_block_cache && cb_jit_compiler
                            && !(is_64bit && jit_64bit_disabled);
                            // 64-bit blocks compile via universal interpreter-delegate
                            // stencil (see JitCompiler::compile_instruction). Set
                            // VITREO_JIT_64BIT_DISABLE=1 to force interpreter-only for
                            // 64-bit guests as a diagnostic escape hatch.

    u64 sentinel_check = is_64bit ? CALLBACK_RETURN_SENTINEL
                                   : (CALLBACK_RETURN_SENTINEL & 0xFFFFFFFF);

    run.cb_block_cache = cb_block_cache;
    run.cb_jit_compiler = cb_jit_compiler;
    run.cb_block_cache_enabled = cb_block_cache_enabled;
    run.cb_jit_enabled = cb_jit_enabled;
    run.trace_selected = trace_selected;
    run.trace_jit = trace_jit;
    run.sentinel_check = sentinel_check;
}

// A thread's start routine: wait for process initialization, send the
// thread-attach notifications, run the start hook. False: the thread was
// terminated or the process exited first.
bool initialize_thread_entry(
    winapi::ProcessManager& process_mgr,
    winapi::ThreadSuspendRegistry::PublishGuard& suspend_guard,
    ThreadDetachGuard& thread_detach_guard) {
    auto continue_initialization = [&] {
        suspend_guard.checkpoint();
        return !suspend_guard.terminate_requested() && !process_mgr.has_exited();
    };
    if (auto* modules = module_manager()) {
        // Publish the fully prepared entry context before blocking. Peer
        // thread-control requests can then park or redirect it safely.
        if (!modules->wait_for_process_initialization(continue_initialization))
            return false;
        if (!winapi::ThreadManager::current_thread_skips_thread_attach()) {
            auto& loader = modules->loader_mutex();
            for (;;) {
                if (!continue_initialization()) return false;
                // Never enter a suspension checkpoint with this lock held
                // merely because we were waiting to initialize.
                if (loader.acquire([&] {
                        return suspend_guard.suspend_pending() ||
                               process_mgr.has_exited();
                    })) {
                    break;
                }
            }
            std::unique_lock<winapi::ntdll::LoaderLock> loader_lock(
                loader, std::adopt_lock);
            thread_detach_guard.modules = modules;
            modules->notify_thread_attach();
        }
        // SKIP_THREAD_ATTACH waits for process startup, but deliberately
        // bypasses the loader lock during later dynamic DLL initialization.
    }
    if (!continue_initialization()) return false;
    if (g_thread_start_hook) g_thread_start_hook();
    return true;
}

void report_callback_progress(CallbackRun& run) {
    cpu::CpuState& cpu = run.cpu;
    const u64 func_addr = run.func_addr;
    auto& callback_progress_last = run.callback_progress_last;
    const auto now = std::chrono::steady_clock::now();
    if (now - callback_progress_last >= std::chrono::seconds(5)) {
        callback_progress_last = now;
        std::fprintf(
            stderr,
            "[callback-progress] tid=%u func=0x%08llx rip=0x%08llx "
            "eax=%08x ecx=%08x edx=%08x ebx=%08x esi=%08x edi=%08x "
            "ebp=%08x esp=%08x\n",
            winapi::ThreadManager::get_current_thread_id_static(),
            static_cast<unsigned long long>(func_addr),
            static_cast<unsigned long long>(cpu.rip),
            static_cast<u32>(cpu.gpr.rax),
            static_cast<u32>(cpu.gpr.rcx),
            static_cast<u32>(cpu.gpr.rdx),
            static_cast<u32>(cpu.gpr.rbx),
            static_cast<u32>(cpu.gpr.rsi),
            static_cast<u32>(cpu.gpr.rdi),
            static_cast<u32>(cpu.gpr.rbp),
            static_cast<u32>(cpu.gpr.rsp));
        std::fflush(stderr);
    }
}

// Top of an iteration: suspension checkpoint, then every way the callback
// ends before more guest code runs.
[[gnu::always_inline]] inline CbStep callback_loop_head(CallbackRun& run) {
    cpu::CpuState& cpu = run.cpu;
    winapi::ProcessManager& process_mgr = run.process_mgr;
    const u64 func_addr = run.func_addr;
    const usize arg_count = run.arg_count;
    const bool is_64bit = run.is_64bit;
    bool* const completed_normally = run.completed_normally;
    const u32 seh_abandon_ctx_addr = run.seh_abandon_ctx_addr;
    const u32 seh_abandon_esp_min = run.seh_abandon_esp_min;
    GuestCallbackReturnState* const return_state = run.return_state;
    const u64 x86_callback_frame_top = run.x86_callback_frame_top;
    const u64 sentinel_check = run.sentinel_check;
    winapi::ThreadSuspendRegistry::PublishGuard& suspend_guard = *run.suspend_guard;
    const bool callback_progress_diag = run.callback_progress_diag;
    u64& result = run.result;
    suspend_guard.checkpoint();
    if (suspend_guard.terminate_requested()) cpu.rip = sentinel_check;
    if (callback_progress_diag) {
        report_callback_progress(run);
    }
    if (leaving_callback_level(run.level)) {
        result = 0;
        return CbStep::Break;
    }
    // Every callback level returns to the same sentinel. An x86 SEH
    // handler's own return leaves ESP at or below its frame top (cdecl or
    // stdcall). Reaching the sentinel above it is an enclosing level's
    // return: the handler entered a continuation (MSVC's CallCatchBlock
    // __except taking a rethrow) that ran out to a caller's callback
    // without this loop observing ESP in between. It left the dispatcher.
    if (cpu.rip == sentinel_check && seh_abandon_ctx_addr != 0 &&
        !is_64bit && x86_callback_frame_top != 0 &&
        cpu.sp() > x86_callback_frame_top) {
        std::fprintf(stderr,
            "[seh32] handler left dispatcher to an enclosing callback "
            "return: func=0x%llx esp=0x%llx frame_top=0x%llx "
            "-> ExceptionContinueExecution\n",
            static_cast<unsigned long long>(func_addr),
            static_cast<unsigned long long>(cpu.sp()),
            static_cast<unsigned long long>(x86_callback_frame_top));
        mark_seh32_handler_left_dispatcher();
        result = cpu::ExceptionContinueExecution;
        if (completed_normally != nullptr) {
            *completed_normally = true;
        }
        return CbStep::Break;
    }

    // Check if we've returned to the sentinel
    if (cpu.rip == sentinel_check) {
        // Callback has returned -- result is in RAX/EAX
        result = is_64bit ? cpu.gpr.get64(static_cast<u8>(cpu::RegIndex::RAX))
                          : cpu.gpr.get32(static_cast<u8>(cpu::RegIndex::RAX));
        if (completed_normally != nullptr) {
            *completed_normally = true;
        }
        if (return_state != nullptr) {
            return_state->rax = result;
            return_state->rdx = is_64bit
                ? cpu.gpr.get64(static_cast<u8>(cpu::RegIndex::RDX))
                : cpu.gpr.get32(static_cast<u8>(cpu::RegIndex::RDX));
            return_state->xmm0_low = cpu.sse.xmm[0].u64_[0];
            if (!is_64bit && x86_callback_frame_top != 0) {
                // The sentinel RET left ESP just above the return
                // address; anything beyond that the callee removed.
                const u64 after_ret = x86_callback_frame_top -
                    4 * static_cast<u64>(arg_count);
                return_state->callee_popped =
                    cpu.sp() > after_ret ? cpu.sp() - after_ret : 0;
            }
            if (return_state->want_st0) {
                // The caller's FSTP: read ST(0) and pop it.
                return_state->st0 = cpu.fpu.pop_src().to_double();
            }
        }
        VITREO_TRACE( "[callback] Callback returned: 0x%llx\n",
                     static_cast<unsigned long long>(result));
        return CbStep::Break;
    }

    // SEH frame handlers may abandon RtlpExecuteHandlerForException's
    // call frame (a packed executable's wipe stub: popal/popfw/add esp,0xC /
    // jmp to the original entry point).
    // Detect: ESP has been restored to/above the establisher frame AND
    // RIP has left the handler's page (not the mid-handler stack pivot).
    // Strict > establisher: equal means still inside wipe-stub cleanup
    // (popfw lands on the registration record; add esp,0xC finishes).
    //
    // The general form: ESP above the handler's own argument area. MSVC's
    // x86 catch continuation (_JumpToContinuation) and __except entry
    // both reload the target frame's ESP -- which sits BELOW that frame's
    // registration record, so the establisher test above never sees them
    // -- and then jump; neither returns to RtlpExecuteHandlerForException.
    const bool left_handler_frame =
        x86_callback_frame_top != 0 && cpu.sp() > x86_callback_frame_top;
    if (seh_abandon_ctx_addr != 0 && seh_abandon_esp_min != 0 &&
        !is_64bit &&
        cpu.rip != sentinel_check && cpu.rip != 0 &&
        (left_handler_frame ||
         (cpu.sp() > seh_abandon_esp_min &&
          (cpu.rip & ~0xFFFull) != (func_addr & ~0xFFFull)))) {
        std::fprintf(stderr,
            "[seh32] handler abandoned dispatcher stack: "
            "func=0x%llx rip=0x%llx esp=0x%llx establisher=0x%08x "
            "-> ExceptionContinueExecution\n",
            static_cast<unsigned long long>(func_addr),
            static_cast<unsigned long long>(cpu.rip),
            static_cast<unsigned long long>(cpu.sp()),
            seh_abandon_esp_min);
        mark_seh32_handler_left_dispatcher();
        result = cpu::ExceptionContinueExecution;
        if (completed_normally != nullptr) {
            *completed_normally = true;
        }
        return CbStep::Break;
    }

    // x86: guest code running above the callback's own frame is in a frame
    // of its caller's -- a caller's registration took an exception raised
    // here, or a longjmp left the callback. The system code in between is
    // abandoned (seh_callback_unhandled_probe *+catch).
    if (!is_64bit && seh_abandon_ctx_addr == 0 &&
        run.kind == GuestCallbackKind::Nested && left_handler_frame &&
        leave_if_resumed_in_caller32(run.memory, cpu, run.level,
                                     x86_callback_frame_top)) {
        result = 0;
        return CbStep::Break;
    }

    // Early exit if the process has exited (prevents accessing freed memory)
    if (process_mgr.has_exited()) {
        return CbStep::Break;
    }
    return CbStep::Next;
}

    // Same VITREO_PC_WATCH_ADDR probe as run_execution_loop. IOCP/Channel
    // completion runs here; without this, Ping-path traps looked silent.
[[gnu::always_inline]] inline void callback_pc_watch(CallbackRun& run) {
    cpu::CpuState& cpu = run.cpu;
    GuestMemory& memory = run.memory;
    static int s_cb_custom_watch_n = 0;
    static const bool s_after_ping =
        switches::runtime_execution::pc_watch_after_ping.enabled();
    static const bool s_pc_watch_enabled = !pc_watch_addrs().empty();
    static const int s_watch_limit = s_after_ping ? 5000 : 2000;
    if (s_pc_watch_enabled && pc_watch_hit(cpu.rip) &&
        s_cb_custom_watch_n < s_watch_limit &&
        (!s_after_ping || vitreo::diagnostics::trace_milestone_reached())) {
        const GuestAddr sp = static_cast<GuestAddr>(cpu.sp());
        u32 stack[4]{};
        for (int i = 0; i < 4; ++i) {
            stack[i] = memory.read_u32(sp + static_cast<GuestAddr>(i * 4))
                           .value_or(0);
        }
        const bool long_mode = cpu.mode == cpu::CpuMode::Long;
        const u64 ret = long_mode ? memory.read_u64(sp).value_or(0)
                                  : stack[0];
        const u64 arg0 = long_mode ? cpu.gpr.rcx : stack[1];
        const u64 arg1 = long_mode ? cpu.gpr.rdx : stack[2];
        const u64 arg2 = long_mode ? cpu.gpr.r8 : stack[3];
        std::fprintf(
            stderr,
            "[pcwatch-custom] pid=%d rip=0x%llx tid=%u ret=0x%llx "
            "eax=0x%x ecx=0x%x edx=0x%x ebx=0x%x esi=0x%x edi=0x%x "
            "esp=0x%llx arg0=0x%llx arg1=0x%llx arg2=0x%llx",
            static_cast<int>(::getpid()),
            static_cast<unsigned long long>(cpu.rip),
            winapi::ThreadManager::get_current_thread_id_static(),
            static_cast<unsigned long long>(ret),
            cpu.gpr.get32(0), cpu.gpr.get32(1), cpu.gpr.get32(2),
            cpu.gpr.get32(3), cpu.gpr.get32(6), cpu.gpr.get32(7),
            static_cast<unsigned long long>(sp),
            static_cast<unsigned long long>(arg0),
            static_cast<unsigned long long>(arg1),
            static_cast<unsigned long long>(arg2));
        append_pc_watch_memory(cpu, memory);
        std::fprintf(stderr, " (#cb%d)\n", s_cb_custom_watch_n++);
        std::fflush(stderr);
    }
}

// x86: frame-based dispatch of a raise pending at a thunk gateway, after the
// vectored handlers. CbStep::Next: nothing took it and execution goes on.
CbStep callback_raise_chain_32(CallbackRun& run, u32 raise_code,
                               u32 raise_flags, u32 raise_nargs,
                               u32* raise_args, u32 raise_exception_addr,
                               u32 raise_record) {
    cpu::CpuState& cpu = run.cpu;
    GuestMemory& memory = run.memory;
    winapi::ThunkRegistry& thunk_registry = run.thunk_registry;
    winapi::ProcessManager& process_mgr = run.process_mgr;
    const u64 func_addr = run.func_addr;
    bool* const completed_normally = run.completed_normally;
    UnhandledThreadEntryExit& unhandled_exit = *run.unhandled_exit;

    // A bare `throw;` arrives as a C++ exception with a NULL
    // ThrowInfo; give it back the exception the enclosing
    // catch is handling so it can match an outer handler.
    (void)winapi::resolve_cxx_rethrow_32(
        memory, raise_code, raise_nargs, raise_args);

    static const bool s_cxx_eh_diag =
        std::getenv("VITREO_CXX_EH_DIAG") != nullptr;
    Seh32ChainWalkOptions walk_options;
    walk_options.site = "seh32/cb";
    walk_options.cxx_eh_diag = s_cxx_eh_diag;
    const Seh32DispatchResult dispatch = dispatch_seh32_exception(
        cpu, memory, thunk_registry, process_mgr,
        {raise_code, raise_flags, raise_exception_addr, raise_nargs,
         raise_args, raise_record},
        walk_options);

    if (dispatch.outcome == Seh32DispatchOutcome::Handled) {
        // Outer C++ catch was entered from inside this catch
        // funclet (rethrow). CPU already holds that catch's
        // continuation -- exit without restoring the saved
        // callback registers so the transfer sticks.
        if (cxx_catch_transfer_active()) {
            VITREO_TRACE(
                "[seh32/cb] abandoning callback 0x%08x — "
                "outer C++ catch owns CPU (rip=0x%08x)\n",
                static_cast<u32>(func_addr),
                static_cast<u32>(cpu.rip));
            if (completed_normally != nullptr) {
                *completed_normally = true;
            }
            run.return_value = cpu.gpr.get64(
                static_cast<u8>(cpu::RegIndex::RAX));
            return CbStep::Return;
        }
        return CbStep::Continue;
    }
    if (dispatch.outcome == Seh32DispatchOutcome::Swallowed) {
        leave_callback_levels_swallowed(dispatch.boundary_level);
        run.result = 0;
        return CbStep::Break;
    }

    VITREO_TRACE("[seh32/cb] RaiseException: no handler caught 0x%08x\n",
                 dispatch.code);

    if (s_cxx_eh_diag && raise_code == 0xE06D7363u) {
        std::fprintf(stderr,
            "[cxx-diag] UNCAUGHT 0x%08x depth=%u eip=0x%08x "
            "(callback)\n",
            raise_code, dispatch.depth,
            static_cast<u32>(cpu.rip));
        std::fflush(stderr);
        hostcall_dump("uncaught C++ exception (callback)");
    }

    // Nothing took it, and the start frame (or the callback boundary) has
    // run the filter and unwound: the process ends with the code, from
    // whichever callback raised it (seh_callback_unhandled_probe).
    if (raise_code == 0xC0000005u) {
        hostcall_dump("STATUS_ACCESS_VIOLATION (callback)");
    }
    unhandled_exit.arm(dispatch.code);
    if (unhandled_exit.thread_entry) {
        run.return_value = 0;
        return CbStep::Return;
    }
    run.result = 0;
    return CbStep::Break;
}

// x86: an exception a thunk (RaiseException) or a JIT helper left pending.
CbStep callback_pending_raise_32(CallbackRun& run) {
    cpu::CpuState& cpu = run.cpu;
    GuestMemory& memory = run.memory;
    winapi::ThunkRegistry& thunk_registry = run.thunk_registry;
    winapi::ProcessManager& process_mgr = run.process_mgr;
    const u64 func_addr = run.func_addr;
    u64& result = run.result;
    // A touch of a PAGE_GUARD page (stack_guard_growth.hpp).
    if (vitreo::runtime::absorb_guard_page_fault(cpu, memory)) return CbStep::Continue;
    const bool raise_from_helper = cpu.pending_raise.from_helper;
    std::fprintf(stderr,
        "[seh32/cb] pending exception code=0x%08x flags=0x%08x "
        "rip=0x%08x address=0x%08x helper=%s callback=0x%08x\n",
        cpu.pending_raise.code,
        cpu.pending_raise.flags,
        static_cast<u32>(cpu.rip),
        cpu.pending_raise.num_args >= 2
            ? static_cast<u32>(cpu.pending_raise.args[1])
            : 0u,
        raise_from_helper ? "yes" : "no",
        static_cast<u32>(func_addr));
    static std::atomic_bool first_cxx_callback_trace_dumped{false};
    if (cpu.pending_raise.code == 0xE06D7363u &&
        std::getenv("VITREO_CXX_EH_DIAG") != nullptr &&
        !first_cxx_callback_trace_dumped.exchange(true)) {
        vitreo_pctrace_dump_ring("first-cxx-callback-exception");
    }
    // If the raise originated from a Win32 RaiseException thunk,
    // simulate RET from the thunk so cpu.rip/sp reflect the caller.
    // For raises from JIT slow-path helpers (e.g. STATUS_ACCESS_VIOLATION
    // from an unmapped guest read), cpu.rip/sp already point at the
    // faulting block so we MUST NOT pop the return address.
    if (!raise_from_helper) {
        auto thunk_addr_re = cpu.rip;
        auto ret_re = memory.read_u32(cpu.sp());
        if (ret_re.is_ok()) {
            cpu.rip = static_cast<u64>(ret_re.value());
            u16 cleanup_re = thunk_registry.resolve_stdcall_bytes(thunk_addr_re);
            cpu.set_sp(cpu.sp() + 4 + cleanup_re);
        }
    }

    const u32 raise_record = cpu.pending_raise.record;
    if (cpu.pending_raise.address != 0) cpu.rip = cpu.pending_raise.address;
    u32 raise_code = cpu.pending_raise.code;
    u32 raise_flags = cpu.pending_raise.flags;
    u32 raise_nargs = cpu.pending_raise.num_args;
    u32 raise_exception_addr = static_cast<u32>(cpu.rip);
    u32 raise_args[15] = {};
    for (u32 ri = 0; ri < raise_nargs; ++ri)
        raise_args[ri] = cpu.pending_raise.args[ri];
    cpu.pending_raise.clear();
    adjust_seh32_helper_breakpoint(cpu, raise_from_helper, raise_code,
                                   raise_exception_addr, raise_nargs,
                                   raise_args);

    // Learn: /cpp/intrinsics/fastfail -- user-mode INT 0x29 is
    // STATUS_STACK_BUFFER_OVERRUN and "no exception handlers
    // are invoked". Do not walk VEH/SEH.
    if (raise_code == cpu::STATUS_STACK_BUFFER_OVERRUN) {
        dump_fastfail_context(cpu, memory, raise_args[0]);
        process_mgr.exit_process(cpu::STATUS_STACK_BUFFER_OVERRUN);
        result = 0;
        return CbStep::Break;
    }

    // Learn: VEH is first-chance -- it runs before any frame
    // handler, and it runs even when the thread has no
    // registration record at all. Both facts matter: gating this
    // on a non-empty fs:[0] chain would reproduce the bug it
    // fixes.
    if (cli::invoke_vectored_handlers_32(
            cpu, memory, thunk_registry, process_mgr,
            raise_code, raise_flags, raise_nargs, raise_args,
            raise_exception_addr, raise_record)) {
        return CbStep::Continue;
    }

    const CbStep step = callback_raise_chain_32(
        run, raise_code, raise_flags, raise_nargs, raise_args,
        raise_exception_addr, raise_record);
    return step == CbStep::Next ? CbStep::Continue : step;
}

// x64: an exception a thunk (RaiseException) or a JIT helper left pending.
CbStep callback_pending_raise_64(CallbackRun& run) {
    cpu::CpuState& cpu = run.cpu;
    GuestMemory& memory = run.memory;
    winapi::ThunkRegistry& thunk_registry = run.thunk_registry;
    winapi::ProcessManager& process_mgr = run.process_mgr;
    const u64 func_addr = run.func_addr;
    UnhandledThreadEntryExit& unhandled_exit = *run.unhandled_exit;
    u64& result = run.result;
    const bool raise_from_helper = cpu.pending_raise.from_helper;
    VITREO_TRACE(
        "[seh64/cb] pending exception code=0x%08x flags=0x%08x "
        "rip=0x%llx helper=%s callback=0x%llx\n",
        cpu.pending_raise.code, cpu.pending_raise.flags,
        static_cast<unsigned long long>(cpu.rip),
        raise_from_helper ? "yes" : "no",
        static_cast<unsigned long long>(func_addr));

    // A RaiseException thunk still has its return address on the
    // stack; a JIT slow-path helper raise already points at the
    // faulting instruction and must not be popped.
    if (!raise_from_helper) {
        auto ret_re = memory.read_u64(cpu.sp());
        if (ret_re.is_ok()) {
            cpu.rip = ret_re.value();
            cpu.set_sp(cpu.sp() + 8);
        }
    }

    const u32 raise_code = cpu.pending_raise.code;
    const u32 raise_flags = cpu.pending_raise.flags;
    const u32 raise_nargs = cpu.pending_raise.num_args;
    u64 raise_exception_addr = cpu.rip;
    if (raise_from_helper &&
        raise_code == cpu::STATUS_BREAKPOINT &&
        raise_exception_addr > 0) {
        --raise_exception_addr;
    }
    u64 raise_args[15] = {};
    for (u32 ri = 0; ri < raise_nargs; ++ri)
        raise_args[ri] = cpu.pending_raise.args[ri];
    const u64 record_address = cpu.pending_raise.address;
    cpu.pending_raise.clear();

    if (raise_code == cpu::STATUS_STACK_BUFFER_OVERRUN) {
        dump_fastfail_context(cpu, memory, raise_args[0]);
        process_mgr.exit_process(cpu::STATUS_STACK_BUFFER_OVERRUN);
        result = 0;
        return CbStep::Break;
    }

    const bool stack_overflow =
        raise_code == cpu::STATUS_STACK_OVERFLOW;
    if (stack_overflow) ++cpu.stack_overflow_dispatch_depth;
    const bool handled = dispatch_x64_exception(
        cpu, memory, thunk_registry, process_mgr, raise_code,
        raise_flags, raise_nargs, raise_args,
        raise_exception_addr, module_manager(), record_address);
    if (stack_overflow) --cpu.stack_overflow_dispatch_depth;
    if (handled) {
        // cpu now resumes inside the handler.
        return CbStep::Continue;
    }

    VITREO_TRACE(
        "[seh64/cb] no handler caught 0x%08x in callback 0x%llx\n",
        raise_code, static_cast<unsigned long long>(func_addr));
    if (process_mgr.has_exited()) return CbStep::Break;
    // Nothing claimed it, and dispatch_x64_exception has run the
    // top-level filter. A start routine ends the process;
    // otherwise returning to the hostcall that invoked this
    // callback is the only non-spinning option: re-executing
    // would loop on the same throw forever.
    unhandled_exit.arm(raise_code);
    return CbStep::Break;
}

// A thunk dispatch gateway: runs the API handler, then whatever it left
// pending (unwind, raise, process exit). Never falls through.
[[gnu::always_inline]] inline CbStep callback_thunk_gateway(CallbackRun& run) {
    cpu::CpuState& cpu = run.cpu;
    GuestMemory& memory = run.memory;
    winapi::ThunkRegistry& thunk_registry = run.thunk_registry;
    winapi::ProcessManager& process_mgr = run.process_mgr;
    const bool is_64bit = run.is_64bit;
    winapi::Marshaler& marshaler = *run.marshaler;
    FastThunkAddrs& cb_fast_thunks = *run.cb_fast_thunks;
    winapi::ThreadSuspendRegistry::PublishGuard& suspend_guard = *run.suspend_guard;
    // Fast path for hot kernel32 thunks (x86 and x64).
    if (maybe_fast_thunk_call(cpu, memory, cb_fast_thunks)) {
        const auto thunk_addr = cpu.rip;
        if (!finish_thunk_ret(cpu, memory, thunk_registry, thunk_addr)) {
            return CbStep::Break;
        }
        return CbStep::Continue;
    }

    const bool skip_slow_body = t_chain_slow_thunk_pending_raise &&
                                cpu.pending_raise.active;
    t_chain_slow_thunk_pending_raise = false;
    // The chain already ran this gateway's handler and it requested
    // an unwind: leave as its ControlTransferred exit would.
    const bool chain_unwinding = t_chain_slow_thunk_unwinding &&
                                 cpu.pending_unwind.active;
    t_chain_slow_thunk_unwinding = false;
    // x64: an unwind still in flight either leaves this level (its
    // frames are walked) or goes on here from the thunk's caller;
    // a raise it ends in takes the pending-raise path below.
    bool unwind_raised = false;
    if (chain_unwinding) {
        if (!is_64bit) return CbStep::Break;
        const auto action = apply_pending_unwind_64(
            cpu, memory, module_manager(), process_mgr,
            /*in_callback=*/true);
        if (action == PendingUnwind64Action::Resume) return CbStep::Continue;
        if (action != PendingUnwind64Action::Raise) return CbStep::Break;
        unwind_raised = true;
    }

    if (!skip_slow_body && !unwind_raised) {
        const auto slow = dispatch_slow_api_thunk(
            cpu, memory, thunk_registry, marshaler, suspend_guard,
            cb_fast_thunks, module_manager(), /*chain_lease=*/nullptr,
            /*slow_hostcall_diag=*/false,
            /*slow_hostcall_threshold_ms=*/0);
        if (slow == SlowThunkDispatch::Unresolved) {
            VITREO_TRACE("[callback] Unresolved thunk at 0x%llx\n",
                         static_cast<unsigned long long>(cpu.rip));
            return CbStep::Break;
        }
        if (slow == SlowThunkDispatch::Fatal) {
            return CbStep::Break;
        }
        if (slow == SlowThunkDispatch::ControlTransferred) {
            // pending_unwind / longjmp -- leave without RET.
            if (process_mgr.has_exited()) {
                return CbStep::Break;
            }
            if (cpu.pending_unwind.active) {
                if (!is_64bit) return CbStep::Break;
                const auto action = apply_pending_unwind_64(
                    cpu, memory, module_manager(), process_mgr,
                    /*in_callback=*/true);
                if (action == PendingUnwind64Action::Resume) return CbStep::Continue;
                if (action != PendingUnwind64Action::Raise) return CbStep::Break;
                unwind_raised = true;
            } else {
                return CbStep::Continue;
            }
        }
    }

    // Check ExitProcess
    if (process_mgr.has_exited()) {
        return CbStep::Break;
    }

    // Check for pending RaiseException inside callback
    if (!is_64bit && cpu.pending_raise.active) {
        return callback_pending_raise_32(run);
    }

    // Same contract on x64. Without this the raise stayed pending, the
    // callback loop fell through to "simulate RET from thunk", and the
    // JIT re-entered the throwing block forever (observed: a C++ throw
    // (0xE06D7363) from a guest callback nested inside a LoadLibraryExW
    // hostcall spun at 100% CPU with no dispatch attempted at all).
    if (is_64bit && cpu.pending_raise.active) {
        return callback_pending_raise_64(run);
    }

    // Normal / guard-dispatch: helper already applied RET or rewrote rip.
    return CbStep::Continue;
}

// Pre-execute logging for chain-spin diagnosis.
// VITREO_BLOCK_TRACE_LO/HI=hex range. Logs every Nth
// entry of a block in the range.
[[gnu::always_inline]] inline void callback_trace_block_entry(cpu::CpuState& cpu,
                                const cpu::jit::BasicBlock* cb_block) {
    static const u32 trace_lo =
        switches::runtime_execution::block_trace_lo.value_u32();
    static const u32 trace_hi =
        switches::runtime_execution::block_trace_hi.value_u32();
    static const u64 trace_every =
        switches::runtime_execution::block_trace_every.value();
    if (trace_lo && trace_every) {
        u32 sa = static_cast<u32>(cb_block->start_addr);
        if (sa >= trace_lo && sa < trace_hi) {
            thread_local u64 bt_count = 0;
            if ((++bt_count % trace_every) == 0) {
                u32 tid = winapi::ThreadManager::get_current_thread_id_static();
                fprintf(stderr,
                    "[block-trace] T%u entering block=0x%x rip_pre=0x%llx\n",
                    tid, sa, (unsigned long long)cpu.rip);
                fflush(stderr);
            }
        }
    }
}

// VITREO_EXCEPTION_DIAG: the faulting bytes, registers and stack of a
// helper-raised fault in callback JIT code.
void callback_dump_fault_context(cpu::CpuState& cpu, GuestMemory& memory,
                                 const cpu::jit::BasicBlock* cb_block,
                                 const u32 diag_code) {
    if (diag_code != 0xc0000005u) {
        std::fprintf(stderr, "[av-cb-ctx] code=0x%08x bytes@rip:",
                     diag_code);
        for (u32 i = 0; i < 16; ++i) {
            std::fprintf(stderr, " %02x",
                         memory.read_u8(cpu.rip + i).value_or(0));
        }
        std::fprintf(stderr, "\n");
        // The operands come from earlier in the
        // block: dump it from its entry.
        const u64 block_start = cb_block->start_addr;
        if (block_start != 0 && block_start < cpu.rip &&
            cpu.rip - block_start <= 0x400) {
            std::fprintf(stderr, "[av-cb-ctx] block 0x%llx bytes:",
                         static_cast<unsigned long long>(block_start));
            for (u64 a = block_start; a < cpu.rip + 3; ++a) {
                std::fprintf(stderr, "%02x",
                             memory.read_u8(a).value_or(0));
            }
            std::fprintf(stderr, "\n");
        }
        // A PCTRACE ring (VITREO_PCTRACE_RING) holds the
        // instructions that produced the operands.
        vitreo_pctrace_dump_ring("divide-fault");
        // VITREO_EXCEPTION_DIAG_DUMP=<hex addr>,<hex len>:
        // any other guest range (a caller's code).
        if (const char* spec =
                switches::runtime_execution::exception_diag_dump.read_now()) {
            char* end = nullptr;
            const u64 at = std::strtoull(spec, &end, 16);
            const u64 len = (end && *end == ',')
                ? std::strtoull(end + 1, nullptr, 16) : 0x80;
            std::fprintf(stderr, "[av-cb-ctx] dump 0x%llx:",
                         static_cast<unsigned long long>(at));
            for (u64 a = at; a < at + std::min<u64>(len, 0x1000); ++a) {
                // "--": not readable (unmapped or no access).
                const auto byte = memory.read_u8(a);
                if (byte) std::fprintf(stderr, "%02x", byte.value());
                else std::fprintf(stderr, "--");
            }
            std::fprintf(stderr, "\n");
        }
    }
    // Bitness matters here. This dump used to be
    // unconditionally 32-bit, so on an x64 guest
    // every register printed truncated and the
    // stack scan read from a wrapped address --
    // which is worse than no dump, because the
    // truncated values look like plausible small
    // pointers. An AV that cannot name its caller
    // is the hardest kind of bring-up failure, so
    // the x64 path reports full registers and
    // walks qwords.
    if (cpu.is_64bit()) {
        std::fprintf(
            stderr,
            "[av-cb-ctx] rax=%016llx rbx=%016llx "
            "rcx=%016llx rdx=%016llx rsi=%016llx "
            "rdi=%016llx rbp=%016llx rsp=%016llx\n"
            "[av-cb-ctx] r8=%016llx r9=%016llx "
            "r10=%016llx r11=%016llx r12=%016llx "
            "r13=%016llx r14=%016llx r15=%016llx\n",
            (unsigned long long)cpu.gpr.rax,
            (unsigned long long)cpu.gpr.rbx,
            (unsigned long long)cpu.gpr.rcx,
            (unsigned long long)cpu.gpr.rdx,
            (unsigned long long)cpu.gpr.rsi,
            (unsigned long long)cpu.gpr.rdi,
            (unsigned long long)cpu.gpr.rbp,
            (unsigned long long)cpu.gpr.rsp,
            (unsigned long long)cpu.gpr.r8,
            (unsigned long long)cpu.gpr.r9,
            (unsigned long long)cpu.gpr.r10,
            (unsigned long long)cpu.gpr.r11,
            (unsigned long long)cpu.gpr.r12,
            (unsigned long long)cpu.gpr.r13,
            (unsigned long long)cpu.gpr.r14,
            (unsigned long long)cpu.gpr.r15);
        std::fprintf(stderr, "[av-cb-stack]");
        for (u64 offset = 0; offset < 0x100;
             offset += 8) {
            auto value = memory.read_u64(
                static_cast<GuestAddr>(
                    cpu.gpr.rsp + offset));
            if (!value.is_ok()) break;
            std::fprintf(stderr, " +%02llx=%llx",
                         (unsigned long long)offset,
                         (unsigned long long)
                             value.value());
        }
        std::fprintf(stderr, "\n");
    } else {
        std::fprintf(
            stderr,
            "[av-cb-ctx] eax=%08x ebx=%08x ecx=%08x "
            "edx=%08x esi=%08x edi=%08x ebp=%08x "
            "esp=%08x\n",
            static_cast<u32>(cpu.gpr.rax),
            static_cast<u32>(cpu.gpr.rbx),
            static_cast<u32>(cpu.gpr.rcx),
            static_cast<u32>(cpu.gpr.rdx),
            static_cast<u32>(cpu.gpr.rsi),
            static_cast<u32>(cpu.gpr.rdi),
            static_cast<u32>(cpu.gpr.rbp),
            static_cast<u32>(cpu.gpr.rsp));
        std::fprintf(stderr, "[av-cb-stack]");
        for (u32 offset = 0; offset < 32;
             offset += 4) {
            auto value = memory.read_u32(
                static_cast<u32>(cpu.gpr.rsp) +
                offset);
            if (!value.is_ok()) break;
            std::fprintf(stderr, " +%02x=%08x",
                         offset, value.value());
        }
        std::fprintf(stderr, "\n");
    }
}

// A short guest stack and the registers at a STATUS_BREAKPOINT.
void callback_dump_breakpoint_stack(cpu::CpuState& cpu, GuestMemory& memory,
                                    winapi::ThunkRegistry& thunk_registry) {
    std::fprintf(stderr,
        "[int3-ctx] rip=0x%llx rax=0x%llx rcx=0x%llx"
        " rsi=0x%llx rdi=0x%llx rsp=0x%llx\n",
        static_cast<unsigned long long>(cpu.rip),
        static_cast<unsigned long long>(cpu.gpr.rax),
        static_cast<unsigned long long>(cpu.gpr.rcx),
        static_cast<unsigned long long>(cpu.gpr.rsi),
        static_cast<unsigned long long>(cpu.gpr.rdi),
        static_cast<unsigned long long>(cpu.gpr.rsp));
    std::fprintf(stderr,
        "[int3-regs] rdx=0x%llx rbx=0x%llx rbp=0x%llx"
        " r8=0x%llx r9=0x%llx r10=0x%llx r11=0x%llx"
        " r12=0x%llx r13=0x%llx r14=0x%llx r15=0x%llx\n",
        static_cast<unsigned long long>(cpu.gpr.rdx),
        static_cast<unsigned long long>(cpu.gpr.rbx),
        static_cast<unsigned long long>(cpu.gpr.rbp),
        static_cast<unsigned long long>(cpu.gpr.r8),
        static_cast<unsigned long long>(cpu.gpr.r9),
        static_cast<unsigned long long>(cpu.gpr.r10),
        static_cast<unsigned long long>(cpu.gpr.r11),
        static_cast<unsigned long long>(cpu.gpr.r12),
        static_cast<unsigned long long>(cpu.gpr.r13),
        static_cast<unsigned long long>(cpu.gpr.r14),
        static_cast<unsigned long long>(cpu.gpr.r15));
    for (auto [name, rv] :
         {std::pair<const char*, u64>{"rcx",
                                      cpu.gpr.rcx},
          {"rsi", cpu.gpr.rsi}}) {
        auto slot = memory.read_u32(rv + 0x18);
        auto pages = memory.read_u32(rv + 0x1c);
        auto recip = memory.read_u64(rv + 0x20);
        if (slot.is_ok() && pages.is_ok()) {
            std::fprintf(
                stderr,
                "[int3-obj] %s+0x18 slot=%u "
                "pages=%u recip=0x%llx\n",
                name, slot.value(), pages.value(),
                static_cast<unsigned long long>(
                    recip.is_ok() ? recip.value()
                                  : 0));
        }
    }
    const u32 slot_stride =
        cpu.is_64bit() ? 8u : 4u;
    std::fprintf(stderr,
        "[jit/cb] breakpoint stack (esp slots):\n");
    std::string ascii;
    for (u32 slot = 0; slot < 96; ++slot) {
        const GuestAddr slot_addr =
            static_cast<GuestAddr>(
                cpu.gpr.rsp +
                slot * slot_stride);
        if (cpu.is_64bit()) {
            const auto word =
                memory.read_u64(slot_addr);
            if (word.is_err()) {
                std::fprintf(stderr,
                    "  [%u] <unreadable>\n", slot);
                break;
            }
            std::fprintf(
                stderr, "  [%u] 0x%llx\n", slot,
                static_cast<unsigned long long>(
                    word.value()));
            continue;
        }
        const auto word =
            memory.read_u32(slot_addr);
        if (word.is_err()) {
            std::fprintf(stderr,
                "  [%u] <unreadable>\n", slot);
            break;
        }
        const GuestAddr ret =
            static_cast<GuestAddr>(word.value());
        const std::string thunk_name =
            thunk_registry.is_in_thunk_region(ret)
                ? thunk_registry.resolve_name(ret)
                : std::string{};
        std::fprintf(
            stderr, "  [%u] 0x%08x%s%s\n", slot,
            word.value(),
            thunk_name.empty() ? "" : " ",
            thunk_name.c_str());
        const u32 v = word.value();
        for (u32 b = 0; b < 4; ++b) {
            const char c = static_cast<char>(
                (v >> (8 * b)) & 0xff);
            ascii.push_back(
                (c >= 32 && c < 127) ? c : '.');
        }
    }
    if (!ascii.empty()) {
        std::fprintf(stderr,
            "[jit/cb] breakpoint stack ascii: %s\n",
            ascii.c_str());
    }
}

// Diagnostics for a fault a JIT helper raised inside the callback's chain.
void callback_report_jit_helper_fault(CallbackRun& run,
                                      const cpu::jit::BasicBlock* cb_block) {
    cpu::CpuState& cpu = run.cpu;
    GuestMemory& memory = run.memory;
    winapi::ThunkRegistry& thunk_registry = run.thunk_registry;
    const u64 func_addr = run.func_addr;
    const bool trace_jit = run.trace_jit;
    auto& cb_trace_rips = run.cb_trace_rips;
    usize& cb_trace_idx = run.cb_trace_idx;
    cpu::jit::jit_flush_pending_av_dump();
    if (trace_jit) vitreo_pctrace_dump_ring("callback-jit-fault");
    // VITREO_STORE_RING_DUMP=<lo>-<hi>: the recorded
    // stores (VITREO_STORE_RING) into that range,
    // to see what wrote, or never wrote, a value.
    if (const char* ring = switches::runtime_execution::store_ring_dump.read_now()) {
        char* sep = nullptr;
        const u64 lo = std::strtoull(ring, &sep, 16);
        const u64 hi = (sep && *sep == '-')
            ? std::strtoull(sep + 1, nullptr, 16) : lo + 0x100;
        store_ring_dump(lo, hi, 256);
    }
    std::fprintf(stderr,
        "[jit/cb] pending exception code=0x%08x "
        "block=0x%llx rip=0x%llx address=0x%llx "
        "callback=0x%llx esp=0x%llx — dispatching SEH\n",
        cpu.pending_raise.code,
        static_cast<unsigned long long>(
            cb_block->start_addr),
        static_cast<unsigned long long>(cpu.rip),
        cpu.pending_raise.num_args >= 2
            ? static_cast<unsigned long long>(
                  cpu.pending_raise.args[1])
            : 0ull,
        static_cast<unsigned long long>(func_addr),
        static_cast<unsigned long long>(cpu.gpr.rsp));
    // Integer divide faults name their operands only
    // through the registers, so they get the same dump.
    const u32 diag_code = cpu.pending_raise.code;
    if ((diag_code == 0xc0000005u || diag_code == 0xc0000094u ||
         diag_code == 0xc0000095u || diag_code == 0x80000003u) &&
        switches::runtime_execution::exception_diag.read_now()) {
        callback_dump_fault_context(cpu, memory, cb_block, diag_code);
    }
    // STATUS_BREAKPOINT (guest abort): always
    // dump a short guest stack so the abort site is
    // attributable without VITREO_EXCEPTION_DIAG.
    if (cpu.pending_raise.code == 0x80000003u) {
        callback_dump_breakpoint_stack(cpu, memory, thunk_registry);
    }
    if (switches::runtime_execution::exception_diag.read_now()) {
        vitreo_hostcall_dump(
            "jit-callback-exception");
        const usize trace_count =
            std::min(cb_trace_idx, CB_TRACE_SIZE);
        const usize trace_start =
            cb_trace_idx - trace_count;
        std::fprintf(
            stderr,
            "[jit/cb] last %zu callback blocks:\n",
            trace_count);
        for (usize trace_i = trace_start;
             trace_i < cb_trace_idx; ++trace_i) {
            const GuestAddr trace_rip =
                cb_trace_rips[
                    trace_i % CB_TRACE_SIZE];
            const std::string thunk_name =
                thunk_registry.is_in_thunk_region(
                    trace_rip)
                    ? thunk_registry.resolve_name(
                          trace_rip)
                    : std::string{};
            std::fprintf(
                stderr, "  [%zu] 0x%llx%s%s\n", trace_i,
                static_cast<unsigned long long>(
                    trace_rip),
                thunk_name.empty() ? "" : " ",
                thunk_name.c_str());
        }
    }
}

// Heartbeat (callback dispatch path): VITREO_HEARTBEAT
// Maintains a ring buffer of recent block starts +
// post-execute rips so we can see the actual chain trace
// during spin loops.
[[gnu::always_inline]] inline void callback_chain_heartbeat(cpu::CpuState& cpu,
                                     const cpu::jit::BasicBlock* cb_block) {
    static const u64 cb_hb_interval = []() -> u64 {
        const char* e = switches::runtime_execution::heartbeat.c_str();
        if (!e || !*e) return 0;
        u64 v = std::strtoull(e, nullptr, 0);
        return v ? v : 100000ULL;
    }();
    if (cb_hb_interval) {
        thread_local u64 cb_hb_count = 0;
        constexpr size_t RING_N = 32;
        thread_local u32 ring_block[RING_N] = {};
        thread_local u64 ring_rip[RING_N] = {};
        thread_local size_t ring_idx = 0;
        ring_block[ring_idx % RING_N] = static_cast<u32>(cb_block->start_addr);
        ring_rip[ring_idx % RING_N] = cpu.rip;
        ++ring_idx;
        if ((++cb_hb_count % cb_hb_interval) == 0) {
            u32 tid = winapi::ThreadManager::get_current_thread_id_static();
            fprintf(stderr,
                "[heartbeat/cb] T%u rip=0x%llx blocks=%llu (last=0x%x len=%u) — recent chain:\n",
                tid,
                (unsigned long long)cpu.rip,
                (unsigned long long)cb_hb_count,
                (unsigned)cb_block->start_addr,
                (unsigned)cb_block->byte_length);
            size_t start = (ring_idx >= RING_N) ? ring_idx - RING_N : 0;
            for (size_t i = start; i < ring_idx; ++i) {
                size_t s = i % RING_N;
                fprintf(stderr, "  [hb-ring] #%zu block=0x%x exit_rip=0x%llx\n",
                        i, ring_block[s],
                        (unsigned long long)ring_rip[s]);
            }
            fflush(stderr);
        }
    }
}

// The chain left its block: serve a thunk inline or look the successor up.
// False: leave the chain.
[[gnu::always_inline]] inline bool callback_chain_successor(
    CallbackRun& run, cpu::jit::BasicBlock*& cb_block,
    cpu::jit::JitCodeArena::ArenaReadLease& chain_lease) {
    cpu::CpuState& cpu = run.cpu;
    GuestMemory& memory = run.memory;
    winapi::ThunkRegistry& thunk_registry = run.thunk_registry;
    winapi::ProcessManager& process_mgr = run.process_mgr;
    winapi::Marshaler& marshaler = *run.marshaler;
    FastThunkAddrs& cb_fast_thunks = *run.cb_fast_thunks;
    cpu::jit::BlockCache* const cb_block_cache = run.cb_block_cache;
    winapi::ThreadSuspendRegistry::PublishGuard& suspend_guard = *run.suspend_guard;
    const auto thunk_out = try_chain_thunk_inline(
        cpu, memory, thunk_registry, marshaler,
        suspend_guard, cb_fast_thunks, *cb_block_cache,
        cb_block, module_manager(), &chain_lease,
        /*slow_hostcall_diag=*/false,
        /*slow_hostcall_threshold_ms=*/0);
    if (thunk_out == ChainThunkOutcome::Fatal ||
        thunk_out == ChainThunkOutcome::BreakOuter) {
        return false;
    }
    if (thunk_out == ChainThunkOutcome::Handled) {
        if (cpu.pending_raise.active ||
            cpu.pending_unwind.active) {
            return false;
        }
        // ExitProcess from in-chain slow thunk must stop
        // before the next native hop (same as outer).
        if (process_mgr.has_exited()) {
            return false;
        }
        if (!cb_block) {
            diagnostics::perf_note_chain_lookup_miss(
                cpu.rip);
            if (diagnostics::perf_window_active() &&
                cb_block_cache->find_covering(cpu.rip)) {
                diagnostics::perf_note_chain_miss_mid_block();
            }
            return false;
        }
    } else {
        cb_block = cb_block_cache->lookup_fast(cpu.rip);
        if (!cb_block) {
            diagnostics::perf_note_chain_lookup_miss(
                cpu.rip);
            if (thunk_registry.is_in_thunk_region(
                    cpu.rip)) {
                diagnostics::perf_note_chain_miss_thunk();
                if (follow_thunk_sled_jump(
                        cpu, memory, thunk_registry)) {
                    cb_block = cb_block_cache->lookup_fast(cpu.rip);
                }
                if (!cb_block) {
                    maybe_skip_thunk_nop_sled(
                        cpu, memory, thunk_registry);
                    return false;
                }
            } else {
                if (diagnostics::perf_window_active() &&
                    cb_block_cache->find_covering(cpu.rip)) {
                    diagnostics::perf_note_chain_miss_mid_block();
                }
                return false;
            }
        }
    }
    return true;
}

// The chain reached a block with no native code yet. False: leave the chain.
bool callback_compile_chain_successor(CallbackRun& run,
                                      cpu::jit::BasicBlock*& cb_block) {
    GuestMemory& memory = run.memory;
    winapi::ThunkRegistry& thunk_registry = run.thunk_registry;
    cpu::jit::BlockCache* const cb_block_cache = run.cb_block_cache;
    cpu::jit::JitCompiler* const cb_jit_compiler = run.cb_jit_compiler;
    if (thunk_registry.is_in_thunk_region(
            cb_block->start_addr)) {
        return false;
    }
    if (cb_block->compile_failed) return false;
    // Cold successor: back to the dispatcher, which
    // interprets and counts it (see the main loop).
    if (!cpu::jit::JitCompiler::
            execution_reaches_hot_threshold(
                *cb_block)) {
        return false;
    }
    cb_block->execution_count++;
    if (cb_block->instructions.size() !=
            cb_block->instruction_count &&
        (cb_block_cache == nullptr ||
         !ensure_block_decoded(
             memory, *cb_block_cache, *cb_block))) {
        cb_block = nullptr;
        return false;
    }
    (void)compile_and_publish_dispatch_block(
        *cb_block, *cb_jit_compiler);
    if (!cb_block->compiled_code) return false;
    return true;
}

// Runs the block at RIP: looks it up, compiles it when hot, and follows the
// native chain from it.
//
// run_guest_callback has its OWN chain loop and block cache; like the
// main loop it never dispatches a thunk-region address as a block.
// With EFLAGS.TF set only Interpreter::step() raises the single-step
// trap that follows each instruction.
[[gnu::always_inline]] inline void callback_jit_dispatch(CallbackRun& run,
                                  cpu::jit::BasicBlock*& cb_block,
                                  bool& cb_jit_handled, bool& cb_inchain_exited,
                                  const bool have_pctrace_result) {
    cpu::CpuState& cpu = run.cpu;
    GuestMemory& memory = run.memory;
    winapi::ThunkRegistry& thunk_registry = run.thunk_registry;
    winapi::ProcessManager& process_mgr = run.process_mgr;
    const bool is_64bit = run.is_64bit;
    cpu::jit::BlockCache* const cb_block_cache = run.cb_block_cache;
    cpu::jit::JitCompiler* const cb_jit_compiler = run.cb_jit_compiler;
    const bool cb_block_cache_enabled = run.cb_block_cache_enabled;
    const bool cb_jit_enabled = run.cb_jit_enabled;
    const bool trace_jit = run.trace_jit;
    const u64 sentinel_check = run.sentinel_check;
    winapi::ThreadSuspendRegistry::PublishGuard& suspend_guard = *run.suspend_guard;
    InChainThunkEnv& inchain_env = *run.inchain_env;
    if (!have_pctrace_result && cb_block_cache_enabled &&
        !cpu.flags.tf() &&
        cpu.is_64bit() == is_64bit &&
        !thunk_registry.is_in_thunk_region(cpu.rip)) {
        // VITREO_JIT_DISABLE_RANGE=<begin>-<end>, as in the main loop:
        // guest code in the range is interpreted, to place a JIT fault.
        static const std::pair<u64, u64> jit_disable_range = [] {
            std::pair<u64, u64> range{0, 0};
            if (const char* spec = std::getenv("VITREO_JIT_DISABLE_RANGE")) {
                char* separator = nullptr;
                range.first = std::strtoull(spec, &separator, 0);
                if (separator != spec && *separator == '-') {
                    range.second = std::strtoull(separator + 1, nullptr, 0);
                }
            }
            return range;
        }();
        const bool jit_here = cb_jit_enabled &&
            !(cpu.rip >= jit_disable_range.first &&
              cpu.rip < jit_disable_range.second);
        cb_block = prepare_dispatch_block(
            cpu, memory, *cb_block_cache,
            jit_here ? cb_jit_compiler : nullptr,
            thunk_registry);

        if (cb_block) {
            (void)compile_dispatch_block(
                *cb_block, jit_here ? cb_jit_compiler : nullptr);

            if (jit_here && cb_block->compiled_code) {
                // JIT block chain in callback -- same as main loop
                cpu::jit::JitCodeArena::ArenaReadLease chain_lease{
                    cpu::jit::JitCodeArena::ArenaReadLease::StableExecution{}};
                if (!chain_lease) {
                    (void)cb_jit_compiler->synchronize_arena_generation();
                } else {
                u32 chain_len = 0;
                bool cb_jit_deopt = false;
                const bool pctrace_on = pctrace_enabled();
                // L3: the lease an in-chain crossing parks (as in the
                // main loop).
                inchain_env.chain_lease = &chain_lease;
                struct InChainLeaseLend {
                    InChainThunkEnv& env;
                    ~InChainLeaseLend() {
                        env.chain_lease = nullptr;
                        env.thread.pool.drain();
                    }
                } inchain_lease_lend{inchain_env};
                do {
                    const GuestAddr executed_block_start =
                        cb_block->start_addr;
                    cpu::jit::CompiledBlock ccb =
                        cpu::jit::compiled_from_cache(*cb_block);

                    callback_trace_block_entry(cpu, cb_block);

                    cpu.jit_iters = 1;
                    if (trace_jit) pctrace_capture(cpu, memory);
                    auto jresult = cb_jit_compiler->execute(ccb, cpu);
                    const auto cb_inchain_break =
                        cb_jit_compiler->take_inchain_break();
                    if (jresult == cpu::jit::JitExecResult::StaleCode) {
                        (void)cb_jit_compiler->synchronize_arena_generation();
                        cb_block = nullptr;
                        break;
                    }
                    if (jresult == cpu::jit::JitExecResult::Unsupported) {
                        // Match the main dispatcher: resume with one
                        // interpreter step at the target's published RIP.
                        cb_block = nullptr;
                        cb_jit_deopt = true;
                        break;
                    }
                    // L3: an in-chain crossing that must leave the chain
                    // (this loop's try_chain_thunk_inline breaks on both
                    // BreakOuter and Fatal). Ahead of any use of
                    // cb_block, which a nested dispatch may have freed.
                    // A crossing that saw the process exit leaves here
                    // too (serve_in_chain_thunk answers BreakOuter): the
                    // callback loop then stops before any more guest
                    // code -- no SEH dispatch of a raise the crossing
                    // left pending -- the stop the main loop makes in
                    // its own branch and this loop's "Early exit if the
                    // process has exited" makes at its top.
                    if (cb_inchain_break != cpu::jit::InChainBreak::None) {
                        cb_block = nullptr;
                        cb_inchain_exited = process_mgr.has_exited();
                        break;
                    }

                    // Helper-delegated faults (e.g. STATUS_ACCESS_VIOLATION
                    // on RO PE headers) must leave the JIT chain so the
                    // callback loop can run SEH -- same as the main loop.
                    // Returning here would abandon the guest at the callback
                    // sentinel (0xDEADC0DE) and mark DllMain as failed
                    // (a packed executable may fault on purpose while it
                    // unpacks, and continue).
                    if (cpu.pending_raise.active &&
                        cpu.pending_raise.from_helper) {
                        callback_report_jit_helper_fault(run, cb_block);
                        break;
                    }

                    if (jresult == cpu::jit::JitExecResult::Halt) {
                        // Callback execution halted; unwind to caller.
                        break;
                    }

                    callback_chain_heartbeat(cpu, cb_block);

                    // Check sentinel after each block
                    if (cpu.rip == sentinel_check) break;
                    // Check process exit (prevents accessing freed memory)
                    if (process_mgr.has_exited()) break;

                    ++chain_len;
                    // Same as the main loop: a pending SuspendThread must
                    // be able to park this thread. The callback loop runs
                    // every thread start routine, so without this a
                    // spinning worker could not be suspended at all.
                    if (suspend_guard.suspend_pending()) break;
                    if ((chain_len & 0xFu) == 0) {
                        // Give the chain lease back so a pending arena
                        // rollover can drain. A closed gate or a retired
                        // slot means `cb_block` may name recycled code, so
                        // leave and re-look-up at RIP.
                        cpu::jit::JitCodeArena::HostCallSafepoint
                            lease_safepoint{&chain_lease};
                        lease_safepoint.park();
                        if (lease_safepoint.unpark() !=
                            cpu::jit::JitCodeArena::HostCallSafepoint::
                                Resume::Continue) {
                            break;
                        }
                    }

                    if (cpu.is_64bit() != is_64bit || cpu.flags.tf()) {
                        cb_block = nullptr;
                        break;
                    }
                    if (cb_jit_compiler->synchronize_executable_writes()) {
                        cb_block = nullptr;
                        break;
                    }
                    if (executed_block_start != cpu.rip) {
                        if (!callback_chain_successor(run, cb_block,
                                                      chain_lease)) {
                            break;
                        }
                    }
                    if (pctrace_on && pctrace_overlaps(
                            cb_block->start_addr,
                            cb_block->byte_length)) {
                        break;
                    }

                    if (!cb_block->compiled_code) {
                        if (!callback_compile_chain_successor(run, cb_block)) {
                            break;
                        }
                    }
                } while (true);

                // See main-loop note: do not settle lazy flags after every
                // callback JIT chain. Dispatch entry materializes.
                cb_jit_handled = !cb_jit_deopt;
                }
            }
        }
    }
}

// No native code ran this iteration: interpret the decoded block at RIP, or
// one instruction. CbStep::Next: exec_result holds a result to act on.
[[gnu::always_inline]] inline CbStep callback_interpret(CallbackRun& run,
                                 cpu::jit::BasicBlock*& cb_block,
                                 const bool cb_jit_handled,
                                 const bool have_pctrace_result,
                                 cpu::ExecResult& exec_result) {
    cpu::CpuState& cpu = run.cpu;
    GuestMemory& memory = run.memory;
    winapi::ThunkRegistry& thunk_registry = run.thunk_registry;
    cpu::Interpreter& interp = *run.interp;
    cpu::jit::BlockCache* const cb_block_cache = run.cb_block_cache;
    const u64 sentinel_check = run.sentinel_check;
    // Pre-decoded block interpreter path (no JIT compiled code)
    const bool have_jit_exception =
        !have_pctrace_result && cb_jit_handled &&
        cpu::consume_pending_helper_raise(
            cpu, interp.context(), exec_result);
    if (cb_jit_handled && !have_jit_exception) {
        return CbStep::Continue;
    }

    // The guest has already returned to the host: the callback loop's
    // top-of-iteration check is the only consumer of the sentinel, and
    // nothing below may fetch it as code. A thunk tail-called from the
    // callback (a window procedure that does `jmp DefWindowProcW`) returns
    // straight to the sentinel from inside this iteration.
    if (!have_pctrace_result && !have_jit_exception &&
        cpu.rip == sentinel_check) {
        return CbStep::Continue;
    }
    // A decoded block is only ever interpreted from its own start; a
    // block that lookup_fast handed back for some other RIP (a thunk
    // stub, or a stale entry) must go back to the top of the loop, where
    // the sled skip and the dispatch check own thunk-region addresses.
    if (!have_pctrace_result && !have_jit_exception && cb_block &&
        (cb_block->start_addr != cpu.rip ||
         thunk_registry.is_in_thunk_region(cb_block->start_addr))) {
        static std::atomic<int> s_reports{0};
        if (s_reports.fetch_add(1, std::memory_order_relaxed) < 4) {
            std::fprintf(stderr,
                "[callback] refusing to interpret block 0x%llx at rip=0x%llx"
                " (thunk-region=%d); re-dispatching\n",
                static_cast<unsigned long long>(cb_block->start_addr),
                static_cast<unsigned long long>(cpu.rip),
                thunk_registry.is_in_thunk_region(cb_block->start_addr) ? 1 : 0);
        }
        cb_block = nullptr;
        return CbStep::Continue;
    }
    // See the main loop: a released decoded array must be rebuilt before
    // the interpreter walks it.
    if (!have_pctrace_result && !have_jit_exception && cb_block &&
        cb_block->instruction_count > 0 &&
        cb_block->instructions.size() != cb_block->instruction_count) {
        if (cb_block_cache == nullptr ||
            !ensure_block_decoded(memory, *cb_block_cache, *cb_block)) {
            cb_block = nullptr;
        }
    }

    if (!have_pctrace_result && !have_jit_exception && cb_block &&
        cb_block->instruction_count > 0) {
        cpu.materialize_lazy_flags();
        auto& bctx = interp.context();
        exec_result = cpu::ExecResult::Continue;
        u32 cb_insns_run = 0;
        const u64 smc_mark_before =
            GuestMemory::thread_executable_write_mark().count;
        const GuestAddr smc_block_start = cb_block->start_addr;
        const GuestAddr smc_block_end =
            cb_block->start_addr + cb_block->byte_length;
        for (u32 bi = 0; bi < cb_block->instruction_count; ++bi) {
            const auto& instr = cb_block->instructions[bi];
            bctx.instr_length = instr.length;
            if (instr.prefixes.lock) {
                cpu::LockPrefixGuard guard;
                exec_result = cpu::execute_instruction(bctx, instr);
            } else {
                exec_result = cpu::execute_instruction(bctx, instr);
            }
            if (exec_result == cpu::ExecResult::Continue) {
                cpu.advance_ip(instr.length);
                ++cb_insns_run;
            } else {
                break;
            }
            // The instruction rewrote bytes of this block: the decoded
            // remainder is stale (Intel SDM Vol. 3A "Self-Modifying
            // Code"; self_modifying_code_probe "patch_ahead"). Go back to
            // the dispatcher, which decodes the new bytes.
            if (const auto& mark = GuestMemory::thread_executable_write_mark();
                mark.count != smc_mark_before &&
                mark.addr < smc_block_end &&
                mark.addr + mark.size > smc_block_start) {
                break;
            }
        }
        diagnostics::perf_add_interp_insns(cb_insns_run);
        if (exec_result == cpu::ExecResult::Continue ||
            exec_result == cpu::ExecResult::Branch) {
            return CbStep::Continue;
        }
    } else if (!have_pctrace_result && !have_jit_exception) {
        cpu.materialize_lazy_flags();
        exec_result = interp.step();
        diagnostics::perf_add_interp_insns(1);
    }
    return CbStep::Next;
}

template <typename DumpObj, typename ReadU32>
void callback_trace_fault_av_frames_32(cpu::CpuState& cpu, GuestMemory& memory,
                                       DumpObj& dump_obj, ReadU32& read_u32_at,
                                       const GuestAddr klass_edi) {
    {
        const GuestAddr teb =
            static_cast<GuestAddr>(
                cpu.seg.fs_desc.base);
        const u32 stack_base =
            read_u32_at(teb + 4);
        const u32 stack_limit =
            read_u32_at(teb + 8);
        const GuestAddr edi =
            static_cast<GuestAddr>(cpu.gpr.rdi);
        GuestAddr edi_base = 0;
        usize edi_size = 0;
        MemoryProtection edi_prot{};
        const bool edi_mapped = memory.query_region(
            edi, edi_base, edi_size, edi_prot);
        GuestAddr esp_base = 0;
        usize esp_size = 0;
        MemoryProtection esp_prot{};
        const bool esp_mapped = memory.query_region(
            static_cast<GuestAddr>(cpu.gpr.rsp),
            esp_base, esp_size, esp_prot);
        const u32 fo_head = read_u32_at(0xf0ec18);
        const u32 fo_count = read_u32_at(0xf0ec14);
        std::fprintf(
            stderr,
            "[seh-cb] teb=0x%08x stack=%08x..%08x "
            "edi-region mapped=%d base=0x%llx "
            "size=0x%zx esp-region base=0x%llx "
            "size=0x%zx fo_count=%u fo_head=0x%08x\n",
            static_cast<unsigned>(teb),
            stack_limit, stack_base,
            edi_mapped ? 1 : 0,
            static_cast<unsigned long long>(edi_base),
            edi_size,
            static_cast<unsigned long long>(esp_base),
            esp_size, fo_count, fo_head);
        if (fo_head > 0x10000u) {
            std::fprintf(stderr, "[seh-cb] fo_head=");
            for (u32 i = 0; i < 8; ++i) {
                std::fprintf(
                    stderr, " %08x",
                    read_u32_at(
                        static_cast<GuestAddr>(
                            fo_head) +
                        i * 4u));
            }
            std::fputc('\n', stderr);
        }
    }
    {
        const GuestAddr ebp =
            static_cast<GuestAddr>(cpu.gpr.rbp);
        const u32 table = read_u32_at(ebp - 0x14);
        const u32 frame = read_u32_at(ebp - 0x2c);
        std::fprintf(
            stderr,
            "[seh-cb] ebp-0x14=0x%08x ebp-0x10=0x%08x "
            "ebp-0x0c=0x%08x ebp-0x08=0x%08x "
            "ebp-0x24=0x%08x ebp-0x28=0x%08x "
            "ebp-0x2c=0x%08x\n",
            table,
            read_u32_at(ebp - 0x10),
            read_u32_at(ebp - 0x0c),
            read_u32_at(ebp - 0x08),
            read_u32_at(ebp - 0x24),
            read_u32_at(ebp - 0x28),
            frame);
        const u32 ldfld_obj = read_u32_at(ebp - 0x28);
        if (ldfld_obj > 0x10000u) {
            dump_obj("ldfld-obj", ldfld_obj);
            const u32 vt = read_u32_at(
                static_cast<GuestAddr>(ldfld_obj));
            std::fprintf(
                stderr,
                "[seh-cb] ldfld-vt=0x%08x vt-klass=0x%08x\n",
                vt,
                vt > 0x10000u
                    ? read_u32_at(
                        static_cast<GuestAddr>(vt))
                    : 0u);
        }
        std::fprintf(
            stderr,
            "[seh-cb] edi+0x34=0x%08x edi+0x38=0x%08x\n",
            read_u32_at(klass_edi + 0x34),
            read_u32_at(klass_edi + 0x38));
        if (table > 0x10000u) {
            dump_obj("interp-table", table);
        }
        if (frame > 0x10000u) {
            dump_obj("interp-frame", frame);
            std::fprintf(
                stderr,
                "[seh-cb] frame+0x10=0x%08x\n",
                read_u32_at(
                    static_cast<GuestAddr>(frame) +
                    0x10));
        }
    }
    u32 page_table = 0;
    Byte table_bytes[4] = {};
    const GuestAddr table_addr =
        static_cast<GuestAddr>(cpu.gpr.rdi) + 0xc4;
    if (memory.read_bytes(table_addr, table_bytes,
                          sizeof(table_bytes)).is_ok()) {
        std::memcpy(&page_table, table_bytes, 4);
        std::fprintf(stderr,
            "[seh-cb] edi+0xc4=0x%08x\n", page_table);
    }
    u32 esi8 = 0;
    Byte esi8_bytes[4] = {};
    if (memory.read_bytes(
            static_cast<GuestAddr>(cpu.gpr.rsi) + 8,
            esi8_bytes, 4).is_ok()) {
        std::memcpy(&esi8, esi8_bytes, 4);
    }
    if (esi8 > 0x10000) {
        dump_obj("esi+8", esi8);
        char name[64] = {};
        if (memory.read_bytes(esi8,
                reinterpret_cast<Byte*>(name),
                sizeof(name) - 1).is_ok()) {
            std::fprintf(stderr, "[seh-cb] esi+8-ascii=");
            for (char c : name) {
                if (c == 0) break;
                std::fputc((c >= 0x20 && c < 0x7f) ? c : '.',
                           stderr);
            }
            std::fputc('\n', stderr);
        }
    }
}

// VITREO_TRACE: the object graph around a 32-bit access violation.
void callback_trace_fault_av_32(cpu::CpuState& cpu, GuestMemory& memory,
                                const cpu::ExecContext& cbctx) {
    vitreo::diagnostics::dump_hostcalls(
        "seh-cb-av-before-dispatch");
    auto dump_obj = [&](const char* label, u64 addr) {
        Byte bytes[32] = {};
        const bool ok = memory.read_bytes(
            static_cast<GuestAddr>(addr), bytes,
            sizeof(bytes)).is_ok();
        std::fprintf(stderr, "[seh-cb] %s%s=",
                     label, ok ? "" : " <unmapped>");
        if (ok) {
            for (usize i = 0; i < sizeof(bytes); i += 4) {
                u32 w = 0;
                std::memcpy(&w, bytes + i, 4);
                std::fprintf(stderr, " %08x", w);
            }
        }
        std::fputc('\n', stderr);
        return ok;
    };
    dump_obj("esi-obj", cpu.gpr.rsi);
    dump_obj("ebx-obj", cpu.gpr.rbx);
    dump_obj("ebp-obj", cpu.gpr.rbp);
    dump_obj("ecx-obj", cpu.gpr.rcx);
    dump_obj("edx-obj", cpu.gpr.rdx);
    dump_obj("edi-obj", cpu.gpr.rdi);
    auto dump_ascii = [&](const char* label,
                          GuestAddr addr) {
        char name[64] = {};
        if (addr < 0x10000u ||
            memory.read_bytes(
                addr,
                reinterpret_cast<Byte*>(name),
                sizeof(name) - 1).is_err()) {
            return;
        }
        std::fprintf(stderr, "[seh-cb] %s=", label);
        for (char c : name) {
            if (c == 0) break;
            std::fputc((c >= 0x20 && c < 0x7f) ? c
                                               : '.',
                       stderr);
        }
        std::fputc('\n', stderr);
    };
    auto read_u32_at = [&](GuestAddr addr) -> u32 {
        Byte b[4] = {};
        if (memory.read_bytes(addr, b, 4).is_err()) {
            return 0;
        }
        u32 w = 0;
        std::memcpy(&w, b, 4);
        return w;
    };
    {
        const GuestAddr imethod =
            static_cast<GuestAddr>(cpu.gpr.rsi);
        const u32 method = read_u32_at(imethod);
        std::fprintf(
            stderr,
            "[seh-cb] imethod+0x14=0x%08x +0x24=0x%08x "
            "+0x148=0x%08x method=0x%08x sig=0x%08x\n",
            read_u32_at(imethod + 0x14),
            read_u32_at(imethod + 0x24),
            read_u32_at(imethod + 0x148),
            method,
            method > 0x10000u
                ? read_u32_at(
                    static_cast<GuestAddr>(method) +
                    0xc)
                : 0u);
    }
    // Managed class object: +0x34 name, +0x38
    // namespace, +0x14 init flags, +0x24 parent,
    // +0xb0 related-class wrapper (parent at +4).
    // Field helpers pass the class in EDI; the
    // interpreter frame is in EBP.
    const GuestAddr klass_edi =
        static_cast<GuestAddr>(cpu.gpr.rdi);
    dump_ascii("edi-class-ns",
               read_u32_at(klass_edi + 0x38));
    dump_ascii("edi-class-name",
               read_u32_at(klass_edi + 0x34));
    std::fprintf(stderr,
        "[seh-cb] edi+0x14=0x%08x +0x24=0x%08x "
        "+0xc4=0x%08x\n",
        read_u32_at(klass_edi + 0x14),
        read_u32_at(klass_edi + 0x24),
        read_u32_at(klass_edi + 0xc4));
    const GuestAddr image =
        static_cast<GuestAddr>(
            read_u32_at(
                static_cast<GuestAddr>(
                    cpu.gpr.rsi) + 8));
    if (image > 0x10000u) {
        std::fprintf(stderr,
            "[seh-cb] image=0x%08x +0x60=0x%08x\n",
            static_cast<unsigned>(image),
            read_u32_at(image + 0x60));
        dump_ascii("image-name",
                   read_u32_at(image + 8));
    }
    const GuestAddr klass =
        static_cast<GuestAddr>(cpu.gpr.rbp);
    dump_ascii("ebp-class-ns",
               read_u32_at(klass + 0x38));
    dump_ascii("ebp-class-name",
               read_u32_at(klass + 0x34));
    const u32 related = read_u32_at(klass + 0xb0);
    std::fprintf(stderr,
        "[seh-cb] ebp+0x14=0x%08x +0xb0=0x%08x "
        "related+4=0x%08x\n",
        read_u32_at(klass + 0x14), related,
        related ? read_u32_at(
            static_cast<GuestAddr>(related) + 4)
                : 0u);
    if (related) {
        dump_obj("related-obj", related);
    }
    {
        const GuestAddr fault =
            static_cast<GuestAddr>(
                cbctx.exception_addr);
        GuestAddr rbase = 0;
        usize rsize = 0;
        MemoryProtection rprot{};
        const bool mapped = memory.query_region(
            fault, rbase, rsize, rprot);
        const GuestAddr next =
            memory.next_region_base(fault);
        std::fprintf(
            stderr,
            "[seh-cb] fault-region mapped=%d "
            "base=0x%llx size=0x%zx next=0x%llx\n",
            mapped ? 1 : 0,
            static_cast<unsigned long long>(rbase),
            rsize,
            static_cast<unsigned long long>(next));
    }
    {
        std::fprintf(stderr, "[seh-cb] stack=");
        for (u32 i = 0; i < 24; ++i) {
            std::fprintf(
                stderr, " %08x",
                read_u32_at(
                    static_cast<GuestAddr>(
                        cpu.gpr.rsp) +
                    i * 4u));
        }
        std::fputc('\n', stderr);
    }
    callback_trace_fault_av_frames_32(cpu, memory, dump_obj, read_u32_at,
                                      klass_edi);
}

// VITREO_TRACE: a 32-bit fault about to be dispatched from a callback.
void callback_trace_fault_32(CallbackRun& run, const cpu::ExecContext& cbctx,
                             const u32 status_code) {
    cpu::CpuState& cpu = run.cpu;
    GuestMemory& memory = run.memory;
    winapi::ThunkRegistry& thunk_registry = run.thunk_registry;
    const u64 func_addr = run.func_addr;
    int& s_callback_depth = run.callback_depth;
    u8 fault_bytes[8] = {};
    u8 this_bytes[16] = {};
    bool have_fault_bytes = memory.read_bytes(cpu.rip, fault_bytes, sizeof(fault_bytes)).is_ok();
    bool have_this_bytes = memory.read_bytes(cpu.gpr.rcx, this_bytes, sizeof(this_bytes)).is_ok();

    if (have_fault_bytes) {
        std::fprintf(stderr,
            "[seh-cb] func=0x%llx exception=%d status=0x%08x at RIP=0x%llx addr=0x%llx depth=%d EAX=%08x ECX=%08x EDX=%08x EBX=%08x ESI=%08x EDI=%08x EBP=%08x ESP=%08x bytes=%02x %02x %02x %02x %02x %02x %02x %02x\n",
            static_cast<unsigned long long>(func_addr),
            static_cast<int>(cbctx.exception), status_code,
            static_cast<unsigned long long>(cpu.rip),
            static_cast<unsigned long long>(cbctx.exception_addr),
            s_callback_depth,
            static_cast<unsigned>(cpu.gpr.rax),
            static_cast<unsigned>(cpu.gpr.rcx),
            static_cast<unsigned>(cpu.gpr.rdx),
            static_cast<unsigned>(cpu.gpr.rbx),
            static_cast<unsigned>(cpu.gpr.rsi),
            static_cast<unsigned>(cpu.gpr.rdi),
            static_cast<unsigned>(cpu.gpr.rbp),
            static_cast<unsigned>(cpu.gpr.rsp),
            static_cast<unsigned>(fault_bytes[0]),
            static_cast<unsigned>(fault_bytes[1]),
            static_cast<unsigned>(fault_bytes[2]),
            static_cast<unsigned>(fault_bytes[3]),
            static_cast<unsigned>(fault_bytes[4]),
            static_cast<unsigned>(fault_bytes[5]),
            static_cast<unsigned>(fault_bytes[6]),
            static_cast<unsigned>(fault_bytes[7]));
        // Name any register holding an import-thunk
        // address. Vitreo's thunks are an 8-NOP sled
        // followed by a dispatch gateway, so a register
        // pointing at one reads as `90 90 ... cc cc` in a
        // memory dump and looks like uninitialised
        // padding. The registry knows the API; printing it
        // turns an address in the thunk region into a name.
        {
            const u64 candidates[5] = {
                cpu.rip, cpu.gpr.rbx, cpu.gpr.rax,
                cpu.gpr.rcx, cpu.gpr.rdx};
            static const char* kRegNames[5] = {
                "RIP", "EBX", "EAX", "ECX", "EDX"};
            const auto exports =
                thunk_registry.enumerate_exports();
            for (int ci = 0; ci < 5; ++ci) {
                const auto want =
                    static_cast<GuestAddr>(candidates[ci]);
                if (want == 0) continue;
                for (const auto& e : exports) {
                    // A thunk is a NOP sled plus a
                    // gateway, so a register may point a
                    // few bytes into it.
                    if (want < e.thunk_address ||
                        want >= e.thunk_address + 16) {
                        continue;
                    }
                    std::fprintf(stderr,
                        "[seh-cb] %s=0x%08x is import "
                        "thunk %s!%s (+%u)\n",
                        kRegNames[ci],
                        static_cast<unsigned>(want),
                        e.dll_name.c_str(),
                        e.function_name.empty()
                            ? "<ordinal>"
                            : e.function_name.c_str(),
                        static_cast<unsigned>(
                            want - e.thunk_address));
                    break;
                }
            }
        }
        if (status_code == cpu::STATUS_ACCESS_VIOLATION) {
            callback_trace_fault_av_32(cpu, memory, cbctx);
        }
        if (have_this_bytes) {
            std::fprintf(stderr,
                "[seh-cb] this=0x%08x data=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
                static_cast<unsigned>(cpu.gpr.rcx),
                static_cast<unsigned>(this_bytes[0]),
                static_cast<unsigned>(this_bytes[1]),
                static_cast<unsigned>(this_bytes[2]),
                static_cast<unsigned>(this_bytes[3]),
                static_cast<unsigned>(this_bytes[4]),
                static_cast<unsigned>(this_bytes[5]),
                static_cast<unsigned>(this_bytes[6]),
                static_cast<unsigned>(this_bytes[7]),
                static_cast<unsigned>(this_bytes[8]),
                static_cast<unsigned>(this_bytes[9]),
                static_cast<unsigned>(this_bytes[10]),
                static_cast<unsigned>(this_bytes[11]),
                static_cast<unsigned>(this_bytes[12]),
                static_cast<unsigned>(this_bytes[13]),
                static_cast<unsigned>(this_bytes[14]),
                static_cast<unsigned>(this_bytes[15]));
        } else {
            std::fprintf(stderr,
                "[seh-cb] this=0x%08x <unmapped>\n",
                static_cast<unsigned>(cpu.gpr.rcx));
        }
    } else {
        std::fprintf(stderr,
            "[seh-cb] func=0x%llx exception=%d status=0x%08x at RIP=0x%llx addr=0x%llx depth=%d EAX=%08x ECX=%08x EDX=%08x EBX=%08x ESI=%08x EDI=%08x EBP=%08x ESP=%08x\n",
            static_cast<unsigned long long>(func_addr),
            static_cast<int>(cbctx.exception), status_code,
            static_cast<unsigned long long>(cpu.rip),
            static_cast<unsigned long long>(cbctx.exception_addr),
            s_callback_depth,
            static_cast<unsigned>(cpu.gpr.rax),
            static_cast<unsigned>(cpu.gpr.rcx),
            static_cast<unsigned>(cpu.gpr.rdx),
            static_cast<unsigned>(cpu.gpr.rbx),
            static_cast<unsigned>(cpu.gpr.rsi),
            static_cast<unsigned>(cpu.gpr.rdi),
            static_cast<unsigned>(cpu.gpr.rbp),
            static_cast<unsigned>(cpu.gpr.rsp));
        if (have_this_bytes) {
            std::fprintf(stderr,
                "[seh-cb] this=0x%08x data=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
                static_cast<unsigned>(cpu.gpr.rcx),
                static_cast<unsigned>(this_bytes[0]),
                static_cast<unsigned>(this_bytes[1]),
                static_cast<unsigned>(this_bytes[2]),
                static_cast<unsigned>(this_bytes[3]),
                static_cast<unsigned>(this_bytes[4]),
                static_cast<unsigned>(this_bytes[5]),
                static_cast<unsigned>(this_bytes[6]),
                static_cast<unsigned>(this_bytes[7]),
                static_cast<unsigned>(this_bytes[8]),
                static_cast<unsigned>(this_bytes[9]),
                static_cast<unsigned>(this_bytes[10]),
                static_cast<unsigned>(this_bytes[11]),
                static_cast<unsigned>(this_bytes[12]),
                static_cast<unsigned>(this_bytes[13]),
                static_cast<unsigned>(this_bytes[14]),
                static_cast<unsigned>(this_bytes[15]));
        } else {
            std::fprintf(stderr,
                "[seh-cb] this=0x%08x <unmapped>\n",
                static_cast<unsigned>(cpu.gpr.rcx));
        }
    }
}

// x86: dispatches an interpreter-reported fault to the vectored handlers, the
// fs:[0] chain and the top-level filter. Handled: execution resumes.
// Swallowed: a system frame of callback level @p boundary_level took it.
// Otherwise @p unhandled_code is the exception that ends the process.
Seh32DispatchOutcome callback_dispatch_fault_chain_32(CallbackRun& run,
                                                      u32& unhandled_code,
                                                      int& boundary_level) {
    cpu::CpuState& cpu = run.cpu;
    GuestMemory& memory = run.memory;
    winapi::ThunkRegistry& thunk_registry = run.thunk_registry;
    winapi::ProcessManager& process_mgr = run.process_mgr;
    cpu::Interpreter& interp = *run.interp;
    const auto& cbctx = interp.context();
    u32 status_code =
        cpu::cpu_exception_to_status(cbctx.exception);
    u32 params[2] = {
        static_cast<u32>(windows_exception_parameter0(cbctx)),
        static_cast<u32>(cbctx.exception_addr),
    };
    const u32 address = static_cast<u32>(
        windows_debug_service_breakpoint(cbctx) ? cbctx.exception_addr : cpu.rip);
    const u32 num_params =
        status_code == cpu::STATUS_ACCESS_VIOLATION ? 2u : cbctx.exception_num_params;
    // A touch of a PAGE_GUARD page (stack_guard_growth.hpp).
    if (status_code == cpu::STATUS_ACCESS_VIOLATION &&
        vitreo::runtime::resolve_guard_page_fault(cpu, memory, status_code, params[1]) ==
            vitreo::runtime::GuardPageFault::Resume) {
        return Seh32DispatchOutcome::Handled;
    }
    unhandled_code = status_code;

    // Microsoft Learn (Vectored Exception Handling): VEH is
    // first-chance and is not tied to a stack frame. The
    // callback's ordinary exception path used to gate all
    // dispatch on a non-empty FS:[0] chain, silently skipping
    // the guest's process-wide handler on worker threads with
    // no frame registration.
    if (cli::invoke_vectored_handlers_32(
            cpu, memory, thunk_registry, process_mgr,
            status_code, 0, num_params, params,
            address)) {
        return Seh32DispatchOutcome::Handled;
    }

    // Deep exception-path diagnostics. Every line below is
    // debug output, and building it walks guest memory
    // (fault bytes, object graphs, the stack, the TEB, the
    // hostcall ring) solely so it can be printed. Gate the
    // whole region -- the reads, not just the writes --
    // behind VITREO_TRACE; a counter or a printf gated
    // further in still charges the caller for the work.
    if (::vitreo::detail::g_trace_enabled) {
        callback_trace_fault_32(run, cbctx, status_code);
    }

    Seh32ChainWalkOptions walk_options;
    walk_options.site = "seh32/cb-fault";
    const Seh32DispatchResult dispatch = dispatch_seh32_exception(
        cpu, memory, thunk_registry, process_mgr,
        {status_code, 0, address, num_params, params, 0},
        walk_options);
    unhandled_code = dispatch.code;
    boundary_level = dispatch.boundary_level;
    return dispatch.outcome;
}

void callback_trace_crash(CallbackRun& run) {
    cpu::CpuState& cpu = run.cpu;
    GuestMemory& memory = run.memory;
    winapi::ThunkRegistry& thunk_registry = run.thunk_registry;
    const bool is_64bit = run.is_64bit;
    cpu::Interpreter& interp = *run.interp;
    auto& cb_trace_rips = run.cb_trace_rips;
    usize& cb_trace_idx = run.cb_trace_idx;
    // Unhandled -- dump instruction trace and break
    hostcall_dump("callback crash");
    VITREO_TRACE( "[callback] Last %zu EIPs before crash:\n",
                 cb_trace_idx < CB_TRACE_SIZE ? cb_trace_idx : CB_TRACE_SIZE);
    {
        usize start = cb_trace_idx >= CB_TRACE_SIZE ? cb_trace_idx - CB_TRACE_SIZE : 0;
        for (usize i = start; i < cb_trace_idx; ++i) {
            const u64 rip = cb_trace_rips[i % CB_TRACE_SIZE];
            if (thunk_registry.is_in_thunk_region(rip)) {
                const std::string name =
                    thunk_registry.resolve_name(static_cast<GuestAddr>(rip));
                VITREO_TRACE( "  [%zu] 0x%08x [%s]\n",
                             i, static_cast<unsigned>(rip), name.c_str());
            } else {
                VITREO_TRACE( "  [%zu] 0x%08x\n",
                             i, static_cast<unsigned>(rip));
            }
        }
    }
    const auto& ctx = interp.context();
    VITREO_TRACE( "[callback] Exception type: %s (%u)\n",
                 exception_name(ctx.exception),
                 static_cast<unsigned>(ctx.exception));

    if (is_64bit) {
        VITREO_TRACE(
            "[callback] Register dump at exception (64-bit):\n"
            "  RAX=%016llx  RCX=%016llx  RDX=%016llx  RBX=%016llx\n"
            "  RSP=%016llx  RBP=%016llx  RSI=%016llx  RDI=%016llx\n"
            "  R8 =%016llx  R9 =%016llx  R10=%016llx  R11=%016llx\n"
            "  R12=%016llx  R13=%016llx  R14=%016llx  R15=%016llx\n"
            "  RIP=%016llx\n",
            (unsigned long long)cpu.gpr.rax, (unsigned long long)cpu.gpr.rcx,
            (unsigned long long)cpu.gpr.rdx, (unsigned long long)cpu.gpr.rbx,
            (unsigned long long)cpu.gpr.rsp, (unsigned long long)cpu.gpr.rbp,
            (unsigned long long)cpu.gpr.rsi, (unsigned long long)cpu.gpr.rdi,
            (unsigned long long)cpu.gpr.r8,  (unsigned long long)cpu.gpr.r9,
            (unsigned long long)cpu.gpr.r10, (unsigned long long)cpu.gpr.r11,
            (unsigned long long)cpu.gpr.r12, (unsigned long long)cpu.gpr.r13,
            (unsigned long long)cpu.gpr.r14, (unsigned long long)cpu.gpr.r15,
            (unsigned long long)cpu.rip);
    } else {
        VITREO_TRACE(
            "[callback] Register dump at exception:\n"
            "  EAX=%08x  ECX=%08x  EDX=%08x  EBX=%08x\n"
            "  ESP=%08x  EBP=%08x  ESI=%08x  EDI=%08x\n"
            "  EIP=%08x\n",
            static_cast<unsigned>(cpu.gpr.rax),
            static_cast<unsigned>(cpu.gpr.rcx),
            static_cast<unsigned>(cpu.gpr.rdx),
            static_cast<unsigned>(cpu.gpr.rbx),
            static_cast<unsigned>(cpu.gpr.rsp),
            static_cast<unsigned>(cpu.gpr.rbp),
            static_cast<unsigned>(cpu.gpr.rsi),
            static_cast<unsigned>(cpu.gpr.rdi),
            static_cast<unsigned>(cpu.rip));
    }

    u8 bytes[16] = {};
    auto rd = memory.read_bytes(cpu.rip, bytes, sizeof(bytes));
    if (rd.is_ok()) {
        VITREO_TRACE( "[callback] Bytes at RIP: ");
        for (u8 b : bytes) {
            VITREO_TRACE( "%02x ", static_cast<unsigned>(b));
        }
        VITREO_TRACE( "\n");
    } else {
        VITREO_TRACE( "[callback] Bytes at RIP: <unmapped>\n");
    }
}

// A CPU exception from the interpreter: SEH dispatch, then the unhandled
// path. Never falls through.
CbStep callback_dispatch_fault(CallbackRun& run,
                               const cpu::ExecResult exec_result) {
    cpu::CpuState& cpu = run.cpu;
    GuestMemory& memory = run.memory;
    winapi::ThunkRegistry& thunk_registry = run.thunk_registry;
    winapi::ProcessManager& process_mgr = run.process_mgr;
    cpu::Interpreter& interp = *run.interp;
    UnhandledThreadEntryExit& unhandled_exit = *run.unhandled_exit;
    u64& result = run.result;
    // Hardware faults are dispatched through the same x64
    // VEH/.pdata path regardless of whether guest code is running
    // in the primary loop or inside a callback such as DllMain or
    // a TLS callback. Returning directly to the loader here
    // bypasses handlers that Windows invokes first-chance.
    if (cpu.is_64bit()) {
        const auto& cbctx = interp.context();
        const u32 status_code =
            cpu::cpu_exception_to_status(cbctx.exception);
        const bool debug_service = windows_debug_service_breakpoint(cbctx);
        const u64 params[2] = {
            windows_exception_parameter0(cbctx),
            cbctx.exception_addr,
        };
        const u32 num_params =
            status_code == cpu::STATUS_ACCESS_VIOLATION ? 2u : cbctx.exception_num_params;
        if (dispatch_x64_exception(
                cpu, memory, thunk_registry, process_mgr,
                status_code, 0, num_params,
                num_params != 0 ? params : nullptr,
                cpu.rip, module_manager(),
                debug_service ? cbctx.exception_addr : 0,
                /*unwind_unhandled_callback=*/true,
                /*preserve_context_rip=*/debug_service)) {
            if (process_mgr.has_exited()) {
                result = 0;
                return CbStep::Break;
            }
            return CbStep::Continue;
        }
    }

    u32 status_code =
        cpu::cpu_exception_to_status(interp.context().exception);
    if (!cpu.is_64bit()) {
        int boundary_level = -1;
        const Seh32DispatchOutcome outcome =
            callback_dispatch_fault_chain_32(run, status_code, boundary_level);
        if (outcome == Seh32DispatchOutcome::Handled) {
            return CbStep::Continue;
        }
        if (outcome == Seh32DispatchOutcome::Swallowed) {
            leave_callback_levels_swallowed(boundary_level);
            result = 0;
            return CbStep::Break;
        }
    }

    // An exception that nothing took ends the process (see
    // unhandled_exit), after the top-level filter
    // (dispatch_x64_exception or the x86 dispatch above ran it).
    if (exec_result == cpu::ExecResult::Exception) {
        const auto& cbctx = interp.context();
        if (cbctx.exception == cpu::CpuException::Debug ||
            cbctx.exception == cpu::CpuException::AssertionFailure) {
            std::fprintf(stderr,
                "[callback] unhandled exception 0x%08x at rip=0x%llx "
                "— terminating process\n", status_code,
                static_cast<unsigned long long>(cpu.rip));
            process_mgr.exit_process(status_code);
        } else {
            unhandled_exit.arm(status_code);
        }
    }

    callback_trace_crash(run);

    // If the handler crashed, signal ContinueSearch (1) so the
    // dispatch loop tries the next frame rather than treating
    // it as ContinueExecution.
    result = 1;
    return CbStep::Break;
}

// The instruction did not simply continue: an NT service call, a software
// interrupt or an exception. Never falls through.
[[gnu::always_inline]] inline CbStep callback_execution_stopped(CallbackRun& run,
                                         cpu::ExecResult& exec_result) {
    cpu::CpuState& cpu = run.cpu;
    GuestMemory& memory = run.memory;
    winapi::ThunkRegistry& thunk_registry = run.thunk_registry;
    winapi::ProcessManager& process_mgr = run.process_mgr;
    const u64 func_addr = run.func_addr;
    const bool is_64bit = run.is_64bit;
    bool* const completed_normally = run.completed_normally;
    const u32 seh_abandon_ctx_addr = run.seh_abandon_ctx_addr;
    const u32 seh_abandon_esp_min = run.seh_abandon_esp_min;
    const u64 x86_callback_frame_top = run.x86_callback_frame_top;
    cpu::Interpreter& interp = *run.interp;
    winapi::Marshaler& marshaler = *run.marshaler;
    winapi::ThreadSuspendRegistry::PublishGuard& suspend_guard = *run.suspend_guard;
    u64& result = run.result;
    if (exec_result == cpu::ExecResult::Syscall) {
        const auto dispatch = dispatch_native_service(
            cpu, thunk_registry, marshaler, suspend_guard);
        if (dispatch != NativeServiceDispatch::UnknownService) {
            return CbStep::Continue;
        }
        if (cpu.is_64bit()) {
            std::fprintf(stderr,
                "[callback] unknown x64 NT service number 0x%x\n",
                cpu.gpr.get32(static_cast<u8>(cpu::RegIndex::RAX)));
        } else {
            std::fprintf(stderr,
                "[callback] unknown x86 SYSENTER NT service "
                "number 0x%x\n",
                cpu.gpr.get32(static_cast<u8>(cpu::RegIndex::RAX)));
        }
        return CbStep::Break;
    }
    if (exec_result == cpu::ExecResult::Interrupt &&
        interp.context().interrupt_num == 0x2E && !cpu.is_64bit()) {
        cpu.rip += 2;
        const auto int2e_dispatch = dispatch_native_service(
            cpu, thunk_registry, marshaler, suspend_guard);
        if (int2e_dispatch != NativeServiceDispatch::UnknownService) {
            return CbStep::Continue;
        }
        std::fprintf(stderr,
            "[callback] unknown x86 INT 2E NT service "
            "number 0x%x\n",
            cpu.gpr.get32(static_cast<u8>(cpu::RegIndex::RAX)));
        return CbStep::Break;
    }
    if (exec_result == cpu::ExecResult::Interrupt &&
        interp.context().interrupt_num == 0x29) {
        dump_fastfail_context(cpu, memory, cpu.gpr.rcx);
        process_mgr.exit_process(cpu::STATUS_STACK_BUFFER_OVERRUN);
        result = 0;
        return CbStep::Break;
    }
    // JIT helper INT3 is consumed into Interrupt (same as the main
    // loop). seh64/cb only runs at a thunk gateway, so a CHECK
    // inside callback JIT never reached dispatch_x64_exception --
    // the callback returned 0 and the process died silently.
    // Intel SDM INT3 / Learn STATUS_BREAKPOINT: VEH/SEH first;
    // unhandled kills the process with 0x80000003.
    if (exec_result == cpu::ExecResult::Interrupt &&
        interp.context().interrupt_num == 3 && is_64bit) {
        const u64 breakpoint_addr = interp.context().exception_addr;
        const bool handled = dispatch_x64_exception(
            cpu, memory, thunk_registry, process_mgr,
            cpu::STATUS_BREAKPOINT, 0, 0, nullptr,
            breakpoint_addr, module_manager(), /*record_address=*/0,
            /*unwind_unhandled_callback=*/!vitreo::detail::g_int3_nop);
        if (handled) {
            return CbStep::Continue;
        }
        if (vitreo::detail::g_int3_nop) {
            return CbStep::Continue;
        }
        std::fprintf(stderr,
            "[vitreo] unhandled INT3 (STATUS_BREAKPOINT) at rip=0x%llx"
            " — terminating process (0x80000003)\n",
            static_cast<unsigned long long>(cpu.rip));
        vitreo_hostcall_dump("int3-unhandled");
        process_mgr.exit_process(0x80000003u);
        result = 0;
        return CbStep::Break;
    }

    VITREO_TRACE( "[callback] Execution stopped: %d at RIP=0x%llx\n",
                 static_cast<int>(exec_result),
                 static_cast<unsigned long long>(cpu.rip));

    // The handler-abandon rule again, at the point an exception is
    // about to be dispatched. A frame handler that unwinds to its own
    // frame, reloads that frame's ESP and jumps to its continuation
    // has left the dispatcher for good (the check near the top of
    // this loop). When the continuation raises its next exception
    // within the same compiled chain or decoded block, that check has
    // not run yet, and dispatching here would treat the new exception
    // as raised inside the still-running handler
    // (seh32_unwind_continue_probe "main again", "thread"). End the
    // handler's callback instead: the enclosing loop re-executes the
    // instruction and dispatches from the right depth. A breakpoint
    // is a trap, so its EIP goes back onto the INT3.
    {
        const bool breakpoint =
            exec_result == cpu::ExecResult::Interrupt &&
            interp.context().interrupt_num == 3;
        if (!is_64bit &&
            (exec_result == cpu::ExecResult::Exception || breakpoint) &&
            seh_abandon_ctx_addr != 0 && seh_abandon_esp_min != 0 &&
            x86_callback_frame_top != 0 &&
            cpu.sp() > x86_callback_frame_top) {
            if (breakpoint) {
                cpu.rip = static_cast<u32>(interp.context().exception_addr);
            }
            cpu.pending_raise.clear();
            VITREO_TRACE("[seh32] handler abandoned dispatcher stack "
                         "before a new exception: func=0x%llx rip=0x%llx "
                         "esp=0x%llx\n",
                         static_cast<unsigned long long>(func_addr),
                         static_cast<unsigned long long>(cpu.rip),
                         static_cast<unsigned long long>(cpu.sp()));
            mark_seh32_handler_left_dispatcher();
            result = cpu::ExceptionContinueExecution;
            if (completed_normally != nullptr) {
                *completed_normally = true;
            }
            return CbStep::Break;
        }
    }

    // A 32-bit INT3 inside a callback (a TLS callback, a thread's
    // start routine, a handler or filter) is STATUS_BREAKPOINT like
    // anywhere else: vectored handlers, the fs:[0] chain, then the
    // unhandled filter. Handlers see the breakpoint address
    // (instruction end - 1) as both the record address and EIP, and
    // one parameter, 0 (int3_record_probe.x86.expected,
    // x86_exception_context_probe "thread int3"). It used to end the
    // callback without any dispatch. The x86 exception path below
    // takes it from here.
    if (exec_result == cpu::ExecResult::Interrupt &&
        interp.context().interrupt_num == 3 && !cpu.is_64bit()) {
        auto& bp = interp.context();
        cpu.rip = static_cast<u32>(bp.exception_addr);
        bp.exception = cpu::CpuException::Breakpoint;
        bp.exception_error = 0;
        bp.exception_num_params = 1;
        exec_result = cpu::ExecResult::Exception;
    }

    if (exec_result == cpu::ExecResult::Exception) {
        return callback_dispatch_fault(run, exec_result);
    }
    return CbStep::Break;
}

// One iteration of the callback loop.
[[gnu::always_inline]] inline CbStep callback_iteration(CallbackRun& run) {
    cpu::CpuState& cpu = run.cpu;
    GuestMemory& memory = run.memory;
    winapi::ThunkRegistry& thunk_registry = run.thunk_registry;
    const u64 func_addr = run.func_addr;
    cpu::Interpreter& interp = *run.interp;
    const bool trace_selected = run.trace_selected;
    auto& cb_trace_rips = run.cb_trace_rips;
    usize& cb_trace_idx = run.cb_trace_idx;
    CbStep step = callback_loop_head(run);
    if (step != CbStep::Next) {
        run.stop_stage = "loop-head";
        return step;
    }

    callback_pc_watch(run);

    // Same as the main loop: the guest IAT points at the 8-byte NOP entry
    // stub, not the internal dispatch gateway. Worker threads run their
    // entire start routine inside this callback loop, so executing the
    // sled means single-stepping every NOP through interp.step() on each
    // import call. Skipping unmodified NOPs is architecturally identical
    // to running them (no flags or stack effect). A patched sled is left
    // alone so hook engines still see their bytes.
    maybe_skip_thunk_nop_sled(cpu, memory, thunk_registry);

    // Handle exact thunk gateways within the callback. Entry stubs execute
    // as guest code so installed hooks and original trampolines both work.
    if (thunk_registry.is_dispatch_address(cpu.rip)) {
        step = callback_thunk_gateway(run);
        if (step == CbStep::Break || step == CbStep::Return) {
            run.stop_stage = "thunk";
        }
        return step;
    }

    // Normal instruction execution -- use JIT when available
    cb_trace_rips[cb_trace_idx % CB_TRACE_SIZE] = cpu.rip;
    cb_trace_idx++;

    // Record to per-thread trace ring (accessible from thunk handlers)
    if (ThreadTraceRing* const ring = t_thread_trace) {
        ring->rips[ring->idx % THREAD_TRACE_SIZE] = cpu.rip;
        ring->idx++;
    }
    maybe_sample_worker_pc(cpu, func_addr, thunk_registry);

    // ---- JIT dispatch in callback ----
    bool cb_jit_handled = false;
    // L3-K: an in-chain crossing saw the process exit (below).
    bool cb_inchain_exited = false;
    cpu::jit::BasicBlock* cb_block = nullptr;
    cpu::ExecResult exec_result{};
    bool have_pctrace_result = false;
    // VITREO_PCTRACE: force interpreter for PCs in the trace range
    // inside callback/worker-thread dispatch too.
    if (trace_selected || pctrace_active(cpu.rip)) {
        pctrace_capture(cpu, memory);
        exec_result = interp.step();
        if (exec_result == cpu::ExecResult::Continue ||
            exec_result == cpu::ExecResult::Branch) {
            return CbStep::Continue;
        }
        have_pctrace_result = true;
        if (exec_result == cpu::ExecResult::Exception) {
            std::FILE* out = pctrace_output();
            std::fprintf(out,
                "[pctrace-cb] interp.step() exception at rip=%016llX address=%016llX error=%u\n",
                static_cast<unsigned long long>(cpu.rip),
                static_cast<unsigned long long>(interp.context().exception_addr),
                interp.context().exception_error);
            pctrace_dump_caller(out, cpu, memory);
            std::fflush(out);
        }
    }
    callback_jit_dispatch(run, cb_block, cb_jit_handled, cb_inchain_exited,
                          have_pctrace_result);
    if (cb_inchain_exited) {
        run.stop_stage = "in-chain-exit";
        return CbStep::Break;
    }
    step = callback_interpret(run, cb_block, cb_jit_handled,
                              have_pctrace_result, exec_result);
    if (step != CbStep::Next) {
        if (step == CbStep::Break || step == CbStep::Return) {
            run.stop_stage = "interpret";
        }
        return step;
    }
    normalize_windows_interrupt(interp.context(), exec_result);

    if (exec_result != cpu::ExecResult::Continue &&
        exec_result != cpu::ExecResult::Branch) {
        const auto stopped = exec_result;
        const auto& context = interp.context();
        const int interrupt = stopped == cpu::ExecResult::Interrupt
                                  ? context.interrupt_num : -1;
        const int exception = stopped == cpu::ExecResult::Exception
                                  ? static_cast<int>(context.exception) : -1;
        const u64 instruction = interrupt == 3 ? context.exception_addr : cpu.rip;
        step = callback_execution_stopped(run, exec_result);
        if (step == CbStep::Break || step == CbStep::Return) {
            run.stop_stage = "execution";
            run.stop_result = stopped;
            run.stop_rip = instruction;
            run.stop_interrupt = interrupt;
            run.stop_exception = exception;
        }
        return step;
    }
    return CbStep::Next;
}

// The loop is over: hand the caller its registers back, except where an
// unwind or an abandoned SEH dispatcher owns them.
[[gnu::always_inline]] inline u64 finish_guest_callback(CallbackRun& run) {
    cpu::CpuState& cpu = run.cpu;
    winapi::ProcessManager& process_mgr = run.process_mgr;
    const u64 func_addr = run.func_addr;
    const bool is_64bit = run.is_64bit;
    bool* const completed_normally = run.completed_normally;
    const u32 seh_abandon_ctx_addr = run.seh_abandon_ctx_addr;
    int& s_callback_depth = run.callback_depth;
    u64& result = run.result;
    const u64 saved_rip = run.saved.rip;
    const u64 saved_rsp = run.saved.rsp;
    const u64 saved_rbx = run.saved.rbx;
    const u64 saved_rbp = run.saved.rbp;
    const u64 saved_rsi = run.saved.rsi;
    const u64 saved_rdi = run.saved.rdi;
    const u64 saved_r12 = run.saved.r12;
    const u64 saved_r13 = run.saved.r13;
    const u64 saved_r14 = run.saved.r14;
    const u64 saved_r15 = run.saved.r15;
    // Learn _except_handler3: a selected __except continuation does not
    // return to the dispatcher. Its stack can overlap our former CONTEXT,
    // so neither serialize there nor restore the callback-entry registers.
    if (seh_abandon_ctx_addr != 0 && t_seh32_handler_left_dispatcher) {
        return result;
    }
    if (completed_normally != nullptr && !*completed_normally) {
        vitreo_pctrace_dump_ring("guest-callback-abnormal-termination");
        std::fprintf(stderr,
            "[callback] abnormal termination: func=0x%llx rip=0x%llx "
            "rsp=0x%llx process_exited=%d exit_code=0x%08x "
            "pending_unwind=%d depth=%d\n",
            static_cast<unsigned long long>(func_addr),
            static_cast<unsigned long long>(cpu.rip),
            static_cast<unsigned long long>(cpu.sp()),
            process_mgr.has_exited() ? 1 : 0,
            process_mgr.exit_code(),
            cpu.pending_unwind.active ? 1 : 0,
            s_callback_depth);
    }

    if (cpu.pending_unwind.active) {
        // RtlUnwind owns rip/rsp/rbp/rax via apply_pending_unwind_32, but the
        // frame handler must not permanently clobber the caller's nonvolatiles.
        // Restore them to callback-entry values (exception-time for SEH).
        cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::RBX), saved_rbx);
        cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::RSI), saved_rsi);
        cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::RDI), saved_rdi);
        cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R12), saved_r12);
        cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R13), saved_r13);
        cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R14), saved_r14);
        cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::R15), saved_r15);
        if (is_64bit) {
            // x64: the unwind left this callback level at its sentinel
            // (winapi/system/ntdll/thread/unwind64.hpp). The host code that made
            // the call is back at its own call state -- its thunk's entry --
            // which is where the enclosing level goes on with the unwind, or
            // the exception dispatcher picks it up. Those frames have not been
            // walked yet.
            cpu.rip = saved_rip;
            cpu.set_sp(saved_rsp);
            cpu.gpr.set64(static_cast<u8>(cpu::RegIndex::RBP), saved_rbp);
            cpu.pending_unwind.level_walked = false;
        }
        return result;
    }

    // Restore the complete CPU state (all GPRs), including callee-saved
    // registers that the nested callback may have modified.
    restore_callback_registers(cpu, run.saved);
    return result;
}

/// t_callback_levels' entry for one run_guest_callback, and the end of a
/// swallowed exception's level exit when that level returns.
struct CallbackLevelGuard {
    const int level;
    CallbackLevelGuard(CallbackExceptionPolicy policy, u32 entry_seh_head,
                       const SavedCallbackRegisters& interrupted)
        : level(static_cast<int>(t_callback_levels.size())) {
        t_callback_levels.push_back({policy, entry_seh_head, 0, interrupted});
    }
    ~CallbackLevelGuard() {
        t_callback_levels.pop_back();
        if (t_level_exit.active && !t_level_exit.resume &&
            t_level_exit.keep == level - 1) {
            t_level_exit.active = false;
        }
    }
    CallbackLevelGuard(const CallbackLevelGuard&) = delete;
    CallbackLevelGuard& operator=(const CallbackLevelGuard&) = delete;
};

} // namespace

bool seh64_interrupted_guest_frame(int level, cpu::CpuState& cursor) {
    if (level < 0 || level > current_callback_level()) return false;
    restore_callback_registers(
        cursor, t_callback_levels[static_cast<usize>(level)].interrupted);
    cursor.materialize_lazy_flags();
    return true;
}

Seh32CallbackBoundary seh32_callback_boundary_at(u32 frame_addr) noexcept {
    for (int i = current_callback_level(); i >= 0; --i) {
        const CallbackLevel& level = t_callback_levels[static_cast<usize>(i)];
        if (level.policy != CallbackExceptionPolicy::PassToCaller &&
            level.entry_seh_head == frame_addr) {
            return {i, level.policy};
        }
    }
    return {};
}

int innermost_callback_level() noexcept {
    return current_callback_level();
}

CallbackExceptionPolicy callback_exception_policy_at(int level) noexcept {
    if (level < 0 || level > current_callback_level()) {
        return CallbackExceptionPolicy::PassToCaller;
    }
    return t_callback_levels[static_cast<usize>(level)].policy;
}

void leave_callback_levels_swallowed(int level) noexcept {
    t_level_exit.active = true;
    t_level_exit.keep = level - 1;
    t_level_exit.resume = false;
}

void resume_at_callback_level(int level, cpu::CpuState& cpu) noexcept {
    t_level_exit.active = true;
    t_level_exit.keep = level;
    t_level_exit.resume = true;
    t_level_exit.state = capture_callback_registers(cpu);
}

bool callback_level_being_left(int level) noexcept {
    return leaving_callback_level(level);
}

bool leave_if_resumed_in_caller32(GuestMemory& memory, cpu::CpuState& cpu,
                                  int level, u64 frame_top) {
    if (frame_top == 0 || cpu.sp() <= frame_top ||
        !on_one_thread_stack32(memory, cpu, frame_top)) {
        return false;
    }
    std::fprintf(stderr,
        "[callback] guest resumed in a caller's frame: level=%d rip=0x%llx "
        "esp=0x%llx frame_top=0x%llx -- leaving the callback\n", level,
        static_cast<unsigned long long>(cpu.rip),
        static_cast<unsigned long long>(cpu.sp()),
        static_cast<unsigned long long>(frame_top));
    leave_callback_levels_resuming(level, cpu);
    return true;
}

const bool* leaving_callback_levels_flag() noexcept {
    return &t_level_exit.active;
}

bool settle_callback_level_exit(cpu::CpuState& cpu) noexcept {
    if (!t_level_exit.active) return false;
    const int level = current_callback_level();
    if (level > t_level_exit.keep) return true;
    if (!t_level_exit.resume || level < t_level_exit.keep) return false;
    restore_callback_registers(cpu, t_level_exit.state);
    t_level_exit.active = false;
    return true;
}

u64 run_guest_callback(cpu::CpuState& cpu,
                       GuestMemory& memory,
                       winapi::ThunkRegistry& thunk_registry,
                       winapi::ProcessManager& process_mgr,
                       u64 func_addr,
                       const u64* args,
                       usize arg_count,
                       bool is_64bit,
                       bool* completed_normally,
                       GuestCallbackKind kind,
                       u32 seh_abandon_ctx_addr,
                       u32 seh_abandon_esp_min,
                       GuestCallbackReturnState* return_state) {
    ActiveGuestCpuScope active_cpu_scope(cpu);
    // Guest code is about to run under a host call: an in-chain API crossing
    // that made this call must resume through the dispatcher (thunk_inchain).
    ++cpu.guest_callback_seq;

    // Windows initializes every loaded DLL on a newly-created thread after
    // provisioning that thread's static TLS and before calling its entry
    // point. This is where a ThreadEntry first has an active per-thread CPU,
    // so ModuleManager's guest-call bridge will execute the notifications on
    // the correct TEB/stack rather than the primary thread.
    const bool enter_at_context =
        kind == GuestCallbackKind::ThreadEntryAtContext;
    // A thread created with SKIP_THREAD_ATTACH runs neither the attach nor
    // the detach notifications, TLS callbacks included
    // (skip_thread_attach_probe: tls_attach=0 tls_detach=0).

    if (completed_normally != nullptr) {
        *completed_normally = false;
    }
    // A frame below the host code calling now took an exception: Windows
    // abandoned that code, which calls nothing more.
    if (t_level_exit.active) {
        return 0;
    }

    // Guard against infinite recursion (e.g. SEH handler triggers another
    // exception whose handler triggers another exception, etc).
    static thread_local int s_callback_depth = 0;
    if (s_callback_depth >= 16) {
        std::fprintf(stderr,
            "[callback] recursion depth %d exceeded for func=0x%llx — returning ContinueSearch\n",
            s_callback_depth, static_cast<unsigned long long>(func_addr));
        return cpu::ExceptionContinueSearch;
    }
    ++s_callback_depth;
    struct DepthGuard { ~DepthGuard() { --s_callback_depth; } } depth_guard;
    // Save the complete CPU state so we can restore after callback.
    // We must save ALL GPRs because nested callbacks (e.g. DllMain called from
    // inside a DlgProc callback) will freely modify callee-saved registers
    // (EBP, EBX, ESI, EDI / RBX, RBP, RSI, RDI, R12-R15).  Without restoring
    // them, the outer guest code resumes with a corrupted frame pointer and
    // reads wrong values from the stack (observed: g_hwnd = 0x5a instead of
    // 0x10000 because EBP was trashed by a nested DllMain).
    const SavedCallbackRegisters saved = capture_callback_registers(cpu);

    const CallbackExceptionPolicy policy = next_callback_exception_policy();
    const CallbackExceptionPolicyScope callee_policy(
        CallbackExceptionPolicy::PassToCaller);
    u32 entry_seh_head = kSeh32ChainEnd;
    if (!is_64bit) {
        const auto head = cpu::read_seh_chain_head(memory, cpu);
        if (head.is_ok()) entry_seh_head = head.value();
    }
    const CallbackLevelGuard level_guard(policy, entry_seh_head, saved);

    CallbackRun run{cpu, memory, thunk_registry, process_mgr, func_addr, args,
                    arg_count, is_64bit, completed_normally, kind,
                    seh_abandon_ctx_addr, seh_abandon_esp_min, return_state,
                    enter_at_context, s_callback_depth, saved};
    run.level = level_guard.level;

    VITREO_TRACE( "[callback] run_guest_callback: func=0x%llx args=%zu is_64bit=%d",
                 static_cast<unsigned long long>(func_addr),
                 arg_count, is_64bit);
    if (arg_count >= 4) {
        // WndProc(HWND, UINT msg, WPARAM, LPARAM)
        VITREO_TRACE( " [hwnd=0x%llx msg=0x%llx wp=0x%llx lp=0x%llx]",
                     static_cast<unsigned long long>(args[0]),
                     static_cast<unsigned long long>(args[1]),
                     static_cast<unsigned long long>(args[2]),
                     static_cast<unsigned long long>(args[3]));
    }
    VITREO_TRACE( "\n");
    // Validate the guest stack before touching CpuState (not for an
    // exact-context entry: that builds no frame).
    if (!enter_at_context) {
        if (!callback_stack_usable(run)) {
            return cpu::ExceptionContinueSearch;
        }
    }

    if (!build_callback_entry_frame(run)) {
        return run.return_value;
    }
    t_callback_levels.back().frame_top =
        kind == GuestCallbackKind::ThreadEntry || enter_at_context
            ? ~0ull
            : run.x86_callback_frame_top;

    // Set RIP to callback function
    cpu.rip = func_addr;

    // Create interpreter and marshaler for the callback execution
    cpu::Interpreter interp(cpu, memory);
    winapi::Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);

    // Hot-thunk fast-path address cache.
    FastThunkAddrs cb_fast_thunks;
    resolve_fast_thunks(cb_fast_thunks, thunk_registry);

    run.interp = &interp;
    run.marshaler = &marshaler;
    run.cb_fast_thunks = &cb_fast_thunks;

    // Activate per-thread trace ring for worker threads
    start_thread_trace();

    select_callback_backend(run);

    // Worker threads (and nested guest callbacks) run here; publish the live
    // register file so a peer's SuspendThread + GetThreadContext can capture it.
    auto suspend_guard = winapi::ThreadSuspendRegistry::instance().publish(
        winapi::ThreadManager::get_current_thread_id_static(), &cpu);
    ThreadDetachGuard thread_detach_guard{nullptr, &process_mgr, suspend_guard};

    // Learn "Exception Dispatching" and SetUnhandledExceptionFilter, measured
    // by tools/oracle_probe/unhandled_thread_probe on Windows, x64 and x86:
    // an exception no handler takes on a thread's START ROUTINE -- once the
    // top-level filter has run and not returned EXCEPTION_CONTINUE_EXECUTION
    // -- ends the whole process, exit code the exception code, and delivers
    // neither DLL_THREAD_DETACH nor DLL_PROCESS_DETACH (so exit_process, not
    // the ExitProcess API). A Windows thread has no frame above its start
    // routine to return to; returning here instead ran the thread's detach
    // callbacks, freed its stack and let the process run on with whatever the
    // dead thread had linked into shared state (a browser renderer then
    // walked a list node on that freed stack). Declared after
    // thread_detach_guard so it runs first, and that guard sees the exit. Any
    // other callback's exception goes on to its caller's frames or to a
    // system frame (CallbackExceptionPolicy); one that nothing took ends the
    // process the same way (seh_callback_unhandled_probe). On x64 a
    // swallowing system frame is not modelled yet: that callback returns to
    // its host call.
    const bool thread_entry =
        kind == GuestCallbackKind::ThreadEntry || enter_at_context;
    UnhandledThreadEntryExit unhandled_exit{
        thread_entry,
        thread_entry || !is_64bit || policy != CallbackExceptionPolicy::Swallow,
        is_64bit && policy == CallbackExceptionPolicy::FatalUserCallback,
        process_mgr};
    if (kind == GuestCallbackKind::ThreadEntry || enter_at_context) {
        if (!initialize_thread_entry(process_mgr, suspend_guard,
                                     thread_detach_guard)) {
            return 0;
        }
    }

    // L3: this callback loop's own lend to an in-chain API crossing (the
    // enclosing loop's comes back when this one returns).
    InChainThunkEnv inchain_env{&thunk_registry, &memory, &marshaler,
                                &suspend_guard, nullptr, false};
    inchain_env.fast_thunks = &cb_fast_thunks;
    inchain_env.process = &process_mgr;
    const cpu::jit::JitCompiler::InChainScope inchain_scope{
        run.cb_jit_compiler, &serve_in_chain_thunk, &inchain_env};
    static const bool callback_progress_diag =
        switches::runtime_execution::callback_progress.enabled();
    run.callback_progress_diag = callback_progress_diag;
    run.callback_progress_last = std::chrono::steady_clock::now();
    run.suspend_guard = &suspend_guard;
    run.unhandled_exit = &unhandled_exit;
    run.inchain_env = &inchain_env;

#if defined(VITREO_ARCH_X86_64)
    // Win64: every guest thread must run natively once native64_prepare has
    // filled the thunk region, because that region holds one encoding and the
    // interpreter cannot decode the native stubs. A thread that cannot be set
    // up natively is a hard error rather than a slow fallback.
    if (is_64bit && native64_is_prepared()) {
        u64 native_rax = 0;
        if (native64_run_until_sentinel(
                cpu, memory, thunk_registry, process_mgr, run.sentinel_check,
                &native_rax, completed_normally)) {
            run.result = native_rax;
            goto callback_restore;
        }
    }
    if (!is_64bit && native32_is_prepared()) {
        u64 native_eax = 0;
        Native32CallbackLevel native_level;
        native_level.level = run.level;
        if (kind == GuestCallbackKind::Nested && seh_abandon_ctx_addr == 0) {
            native_level.frame_top = run.x86_callback_frame_top;
        }
        if (native32_run_until_sentinel(
                cpu, memory, thunk_registry, process_mgr,
                static_cast<u32>(run.sentinel_check),
                seh_abandon_ctx_addr, seh_abandon_esp_min, func_addr,
                &native_eax, completed_normally, native_level)) {
            if (native_level.unhandled) {
                unhandled_exit.arm(native_level.unhandled_code);
            }
            run.result = native_eax;
            goto callback_restore;
        }
    }
#endif

    for (;;) {
        const CbStep step = callback_iteration(run);
        if (step == CbStep::Break) break;
        if (step == CbStep::Return) {
            report_thread_entry_stop(run);
            return run.return_value;
        }
    }

callback_restore:
    report_thread_entry_stop(run);
    return finish_guest_callback(run);
}

} // namespace vitreo::cli
