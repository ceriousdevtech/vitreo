#include "runtime/execution/thunk_direct.hpp"

#include "graphics/common/autorelease_scope.hpp"
#include "runtime/execution/crossing_thread.hpp"
#include "runtime/diagnostics/api_capture.hpp"
#include "runtime/diagnostics/callstream.hpp"
#include "runtime/diagnostics/hostcall_ring.hpp"
#include "runtime/execution/guest_run_loop.hpp"
#include "runtime/execution/thunk_fast_path.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "core/math/host_fenv.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace vitreo::cli {

namespace detail {

std::atomic<int> g_direct_crossing_allowed{-1};

bool decide_direct_crossing_allowed() noexcept {
    const char* needs_full_path = direct_crossing_blocker();
    if (needs_full_path != nullptr) {
        // A measurement must be able to tell "lever off" from "lever on".
        std::fprintf(stderr,
                     "[wp-r1] direct COM crossing off: %s needs the full "
                     "dispatch path\n",
                     needs_full_path);
    }
    const bool allowed = needs_full_path == nullptr;
    g_direct_crossing_allowed.store(allowed ? 1 : 0,
                                    std::memory_order_relaxed);
    return allowed;
}

}  // namespace detail

const char* direct_crossing_blocker() noexcept {
    // Every diagnostic that reads the full path's bookkeeping: with any of
    // them on, every crossing takes the full path so nothing goes missing.
    return hot_hostcall_diagnostics_enabled() || hostcall_capture_enabled()
               ? "the hostcall ring / hostcall traces"
           : diagnostics::api_capture_enabled() ? "the compatibility API capture"
           : diagnostics::callstream_enabled() ? "VITREO_CALLSTREAM"
           : std::getenv("VITREO_API_TRACE") != nullptr ? "VITREO_API_TRACE"
           : std::getenv("VITREO_ABI_CHECK") != nullptr ? "VITREO_ABI_CHECK"
                                                         : nullptr;
}

namespace {

/// direct_thunk_crossings_this_thread(): counted only when a test asks
/// (set_direct_thunk_counting), so the crossing itself touches no
/// thread-local storage for it.
std::atomic<bool> g_count_direct_crossings{false};
thread_local u64 t_direct_crossings = 0;
/// note_first_direct_crossing has been called (it prints once itself; this
/// keeps the out-of-line call off every later crossing).
std::atomic<bool> g_first_crossing_noted{false};

/// The longest stack window taken. The largest COM method in the tables
/// takes well under this; a longer window is simply not taken, and every
/// slot is then read on its own.
constexpr u32 kMaxStackWindow = 192;

/// Bytes from the stack pointer at entry that hold the return address and
/// every stack argument of the export.
[[nodiscard]] u32 stack_window_size(bool is_64bit, u16 stdcall_bytes) noexcept {
    // x86: [esp] return address, then the stdcall arguments it pops.
    if (!is_64bit) return 4u + stdcall_bytes;
    // x64: [rsp] return address, [rsp+8, rsp+0x28) the shadow space, then
    // the fifth argument on. The x86 stdcall byte count is one 4-byte slot
    // per argument or more (an 8-byte argument takes two), so it bounds the
    // argument count from above; if an over-long window reaches an
    // unreadable byte no window is taken at all.
    const u32 slots = stdcall_bytes / 4u;
    return slots > 4u ? 0x28u + (slots - 4u) * 8u : 8u;
}

[[nodiscard]] u64 load_return_address(const u8* bytes, bool is_64bit) noexcept {
    if (is_64bit) {
        u64 value = 0;
        std::memcpy(&value, bytes, sizeof(value));
        return value;
    }
    u32 value = 0;
    std::memcpy(&value, bytes, sizeof(value));
    return value;
}

/// The caller's nonvolatile registers: RBX RBP RSI RDI R12-R15 and, on x64,
/// XMM6-XMM15.
class NonvolatileRegisters {
public:
    NonvolatileRegisters(const cpu::CpuState& cpu, bool is_64bit) noexcept
        : m_gpr{cpu.gpr.rbx, cpu.gpr.rbp, cpu.gpr.rsi, cpu.gpr.rdi,
                cpu.gpr.r12, cpu.gpr.r13, cpu.gpr.r14, cpu.gpr.r15} {
        if (is_64bit) std::memcpy(&m_xmm, cpu.sse.xmm + 6, sizeof(m_xmm));
    }
    /// Hardly any export writes one, and storing them all again makes the
    /// guest's next use of each wait for the round trip through memory: look
    /// first.
    void restore(cpu::CpuState& cpu, bool is_64bit) const noexcept {
        const auto& r = cpu.gpr;
        const u64 changed =
            (r.rbx ^ m_gpr[0]) | (r.rbp ^ m_gpr[1]) | (r.rsi ^ m_gpr[2]) |
            (r.rdi ^ m_gpr[3]) | (r.r12 ^ m_gpr[4]) | (r.r13 ^ m_gpr[5]) |
            (r.r14 ^ m_gpr[6]) | (r.r15 ^ m_gpr[7]);
        if (changed != 0) [[unlikely]] {
            cpu.gpr.rbx = m_gpr[0];
            cpu.gpr.rbp = m_gpr[1];
            cpu.gpr.rsi = m_gpr[2];
            cpu.gpr.rdi = m_gpr[3];
            cpu.gpr.r12 = m_gpr[4];
            cpu.gpr.r13 = m_gpr[5];
            cpu.gpr.r14 = m_gpr[6];
            cpu.gpr.r15 = m_gpr[7];
        }
        if (!is_64bit) return;
        std::array<u64, 20> now;
        std::memcpy(&now, cpu.sse.xmm + 6, sizeof(now));
        u64 differs = 0;
        for (usize i = 0; i < now.size(); ++i) differs |= now[i] ^ m_xmm[i];
        if (differs != 0) [[unlikely]] {
            std::memcpy(cpu.sse.xmm + 6, &m_xmm, sizeof(m_xmm));
        }
    }

private:
    std::array<u64, 8> m_gpr;
    std::array<u64, 20> m_xmm;  // left unset for x86
    static_assert(sizeof(m_xmm) == 10 * sizeof(cpu::XmmReg));
};

/// Restores the Marshaler's previous stack window on every exit.
class StackWindowScope {
public:
    explicit StackWindowScope(winapi::Marshaler& marshaler) noexcept
        : m_marshaler(marshaler), m_saved(marshaler.stack_window()) {}
    StackWindowScope(const StackWindowScope&) = delete;
    StackWindowScope& operator=(const StackWindowScope&) = delete;
    ~StackWindowScope() { m_marshaler.set_stack_window(m_saved); }

private:
    winapi::Marshaler& m_marshaler;
    winapi::Marshaler::StackWindow m_saved;
};

/// The host bytes from @p entry_sp that hold the return address and the stack
/// arguments, or null: then each slot is read on its own.
[[nodiscard]] const u8* locate_stack_window(const GuestMemory& memory,
                                            CrossingThread& thread,
                                            GuestAddr entry_sp, u32 window_size,
                                            bool is64) noexcept {
    // The return address and the stack arguments, located once
    // (Marshaler::StackWindow: the handler reads its stack slots and the RET
    // reads the return address from here, not one guest-memory access each).
    //  * With stack arguments (every x86 method; x64 past four), the whole
    //    range is resolved with one checked access: host_ptr is
    //    resolve_for_read, which yields a pointer only when every byte is
    //    readable through one mapping, so a guard page or a split range
    //    leaves the per-slot reads in charge, exactly as before.
    //  * With only the return address (x64, at most four arguments): the
    //    caller's CALL -- or the host, for a callback -- has just written
    //    that slot, so its page is readable and not a guard page (the push
    //    would have taken the guard first), and an aligned 8-byte slot never
    //    splits a range: where the linear view backs it, reading it there
    //    returns exactly what the checked read would.
    // The bytes are read in place while the stack pointer is the one they
    // were located at, as the full path's reads were.
    const u32 return_size = is64 ? 8u : 4u;
    if (window_size > return_size) {
        return window_size <= kMaxStackWindow
                   ? thread.stack.find(memory, entry_sp, window_size)
                   : nullptr;
    }
    if (memory.linear_backs(entry_sp, return_size)) {
        // UNCHECKED, deliberately: only a broken guest can reach a case where
        // this differs from the checked read. The slot was written by the
        // CALL that entered this crossing (or by the host's checked write of
        // a callback's return address), so its page is mapped and readable.
        // Guard pages: an armed PAGE_GUARD page is host PROT_NONE
        // (core/memory/guard_page_traps.hpp), and the CALL's push already
        // tripped any guard on this page (the JIT raised
        // STATUS_GUARD_PAGE_VIOLATION, or a host write trips it
        // kernel-style), so the page is disarmed by now. Only a guest that
        // JMPs to a gateway with RSP on an unmapped page (where the full
        // path's read fails and the thread dies as Fatal) gets a host fault
        // here instead. The bytes are also read live, after any guest
        // callback the handler makes, exactly like the full path's own read.
        return memory.linear_host(entry_sp);
    }
    return nullptr;
}

/// RET: x64 pops 8 (the caller cleans its arguments); x86 pops 4 plus the
/// stdcall bytes. The window answers while the stack pointer is the one it
/// was taken at; otherwise the return address is read where it now is,
/// as finish_thunk_ret does.
[[nodiscard]] DirectThunkResult emulate_return(
    const winapi::DirectThunk& direct, cpu::CpuState& cpu,
    const GuestMemory& memory, const u8* window, GuestAddr entry_sp,
    bool is64) noexcept {
    const GuestAddr sp = static_cast<GuestAddr>(cpu.sp());
    u64 return_address = 0;
    if (window != nullptr && sp == entry_sp) {
        return_address = load_return_address(window, is64);
    } else if (is64) {
        const auto read = memory.read_u64(sp);
        if (read.is_err()) return DirectThunkResult::Fatal;
        return_address = read.value();
    } else {
        const auto read = memory.read_u32(sp);
        if (read.is_err()) return DirectThunkResult::Fatal;
        return_address = read.value();
    }
    cpu.rip = return_address;
    cpu.set_sp(cpu.sp() + (is64 ? 8u : 4u + direct.stdcall_bytes));
    return DirectThunkResult::Returned;
}

}  // namespace

u64 direct_thunk_crossings_this_thread() noexcept {
    return t_direct_crossings;
}

void set_direct_thunk_counting(bool on) noexcept {
    g_count_direct_crossings.store(on, std::memory_order_relaxed);
}

DirectThunkResult run_direct_thunk(
    const winapi::DirectThunk& direct,
    cpu::CpuState& cpu,
    GuestMemory& memory,
    winapi::Marshaler& marshaler,
    winapi::ThreadSuspendRegistry::PublishGuard& suspend_guard,
    cpu::jit::JitCodeArena::HostCallSafepoint* safepoint) {
    CrossingThread thread;
    return run_direct_thunk(direct, cpu, memory, marshaler, suspend_guard,
                            safepoint, thread);
}

DirectThunkResult run_direct_thunk(
    const winapi::DirectThunk& direct,
    cpu::CpuState& cpu,
    GuestMemory& memory,
    winapi::Marshaler& marshaler,
    winapi::ThreadSuspendRegistry::PublishGuard& suspend_guard,
    cpu::jit::JitCodeArena::HostCallSafepoint* safepoint,
    CrossingThread& thread) {
    const bool is64 = cpu.is_64bit();
    // An in-chain-only entry (L3-K) is not a direct COM crossing: it neither
    // proves the direct crossing live nor counts as one.
    if (!direct.in_chain_only) {
        if (!g_first_crossing_noted.load(std::memory_order_relaxed)) {
            g_first_crossing_noted.store(true, std::memory_order_relaxed);
            winapi::com_direct::note_first_direct_crossing(
                winapi::ThreadManager::get_current_thread_id_static(),
                direct.handler.slot, is64);
        }
        if (g_count_direct_crossings.load(std::memory_order_relaxed)) {
            ++t_direct_crossings;
        }
    }
    // The x86 callee-stack contract of every non-lean host thunk: the area
    // below ESP a real callee would have written is clobbered first.
    maybe_clobber_x86_thunk_callee_stack(cpu, memory);

    const GuestAddr entry_sp = static_cast<GuestAddr>(cpu.sp());
    const u32 window_size = stack_window_size(is64, direct.stdcall_bytes);
    const u8* const window =
        locate_stack_window(memory, thread, entry_sp, window_size, is64);
    StackWindowScope window_scope{marshaler};
    if (window != nullptr) {
        marshaler.set_stack_window({entry_sp, window_size, window});
    }

    const NonvolatileRegisters saved{cpu, is64};
    const u32 saved_mxcsr_control = cpu.sse.mxcsr & 0xffc0u;

    // DirectThunk::sync_last_error (the L3-K entries around registered
    // handlers): TEB.LastErrorValue (x86 fs:[0x34], x64 gs:[0x68]) is the
    // thread's last error, and guest code reads and writes it directly, so
    // it goes into the host copy before the handler and back out after it,
    // on every exit -- exactly dispatch_slow_api_thunk's sync.
    if (direct.sync_last_error) {
        const GuestAddr teb = is64 ? cpu.seg.gs_desc.base : cpu.seg.fs_desc.base;
        if (const u8* const value =
                thread.teb.find(memory, teb + (is64 ? 0x68 : 0x34), sizeof(u32))) {
            std::memcpy(&thread.last_error, value, sizeof(u32));
        } else if (const auto read = memory.read_u32(teb + (is64 ? 0x68 : 0x34));
                   read.is_ok()) {
            thread.last_error = read.value();
        }
    }

    // The host call is a safepoint: the chain's lease is parked across it
    // (it may block on the device lock, wait on the GPU, or run guest code).
    if (safepoint != nullptr) safepoint->park();
    suspend_guard.enter_host_call();
    const auto call = [&] {
        // The host FP environment: native code runs under the platform
        // default. The next guest FP use installs its own mode; integer
        // marshalling between calls needs no FPCR round trip.
        math::HostFpEnvironmentScope host_call_fp(
            thread.fp, cpu.fpu.control_word, cpu.sse.mxcsr,
            math::HostFpEnvironmentScope::Restore::OnGuestFpUse);
        direct.handler.fn(direct.handler.context, marshaler,
                          direct.handler.slot);
    };
    if (direct.shares_pool) {
        thread.pool.before_call();
        call();
        thread.pool.after_call();
    } else {
        // The host call's own autorelease pool (dispatch_slow_api_thunk); it
        // may block or submit, so its neighbours' objects do not wait for it.
        thread.pool.drain();
        graphics::AutoreleaseScope host_call_pool;
        call();
    }
    suspend_guard.leave_host_call();
    if (safepoint != nullptr) (void)safepoint->unpark();

    if (direct.sync_last_error) {
        const GuestAddr teb = is64 ? cpu.seg.gs_desc.base : cpu.seg.fs_desc.base;
        const GuestAddr slot = teb + (is64 ? 0x68 : 0x34);
        // Most calls leave it as it was: then there is nothing to store.
        const u8* const value = thread.teb.find(memory, slot, sizeof(u32));
        if (value == nullptr ||
            std::memcmp(value, &thread.last_error, sizeof(u32)) != 0) {
            (void)memory.write_u32(slot, thread.last_error);
        }
    }

    // From here on, exactly dispatch_slow_api_thunk's exits.
    if (thread.leaving_levels && settle_callback_level_exit(cpu)) {
        cpu.thunk_control_transfer = true;
    }
    // RtlUnwind owns the nonvolatiles: nothing is restored.
    if (cpu.pending_unwind.active) {
        cpu.thunk_control_transfer = false;
        return DirectThunkResult::Unwinding;
    }
    const bool transferred = cpu.thunk_control_transfer;
    cpu.thunk_control_transfer = false;
    if (!transferred) saved.restore(cpu, is64);
    // MXCSR's control bits are callee-saved too, except for the CRT functions
    // whose documented purpose is to change them
    // (CpuState::thunk_sets_fp_control).
    if (!transferred && is64 && !cpu.thunk_sets_fp_control) {
        cpu.sse.mxcsr = (cpu.sse.mxcsr & 0x3fu) | saved_mxcsr_control;
    }
    cpu.thunk_sets_fp_control = false;
    if (transferred) return DirectThunkResult::ControlTransferred;
    // RaiseException leaves rip at the gateway; the outer SEH path simulates
    // the RET before dispatching.
    if (cpu.pending_raise.active) return DirectThunkResult::Raising;

    return emulate_return(direct, cpu, memory, window, entry_sp, is64);
}

namespace {

/// The crossing around a brief call: @p call makes it and answers whether it
/// did. False: it did not, and nothing has changed.
template <typename Call>
[[gnu::always_inline]] inline bool cross_briefly(
    const winapi::DirectThunk& direct, cpu::CpuState& cpu, GuestMemory& memory,
    winapi::Marshaler& marshaler, CrossingThread& thread,
    DirectThunkResult& result, Call&& call) {
    const bool is64 = cpu.is_64bit();
    maybe_clobber_x86_thunk_callee_stack(cpu, memory);
    const GuestAddr entry_sp = static_cast<GuestAddr>(cpu.sp());
    const u32 window_size = stack_window_size(is64, direct.stdcall_bytes);
    const u8* const window =
        locate_stack_window(memory, thread, entry_sp, window_size, is64);
    StackWindowScope window_scope{marshaler};
    if (window != nullptr) {
        marshaler.set_stack_window({entry_sp, window_size, window});
    }
    if (!thread.host_fp) math::install_host_fp_environment(thread.fp);
    thread.pool.before_call();
    const bool made = call();
    thread.pool.after_call();
    if (!made) return false;
    // The export's trampoline jumped to a layer.
    if (cpu.thunk_control_transfer) {
        cpu.thunk_control_transfer = false;
        result = DirectThunkResult::ControlTransferred;
    } else {
        result = emulate_return(direct, cpu, memory, window, entry_sp, is64);
    }
    return true;
}

}  // namespace

DirectThunkResult run_brief_thunk(
    const winapi::DirectThunk& direct,
    cpu::CpuState& cpu,
    GuestMemory& memory,
    winapi::Marshaler& marshaler,
    CrossingThread& thread) {
    DirectThunkResult result{};
    (void)cross_briefly(direct, cpu, memory, marshaler, thread, result, [&] {
        direct.handler.fn(direct.handler.context, marshaler, direct.handler.slot);
        return true;
    });
    return result;
}

bool try_leaf_direct_thunk(
    const winapi::DirectThunk& direct,
    cpu::CpuState& cpu,
    GuestMemory& memory,
    winapi::Marshaler& marshaler,
    CrossingThread& thread) {
    const GuestAddr sp = static_cast<GuestAddr>(cpu.sp());
    const u32 size = 4u + direct.stdcall_bytes;
    const u8* const window = thread.stack.find(memory, sp, size);
    if (window == nullptr) return false;
    // The callee-stack contract (maybe_clobber_x86_thunk_callee_stack) is left
    // out: a call this small leaves next to nothing below ESP on Windows.
    const winapi::Marshaler::StackWindow outer = marshaler.stack_window();
    marshaler.set_stack_window({sp, size, window});
    const bool made = direct.handler.brief(direct.handler.context, marshaler,
                                           direct.handler.slot);
    marshaler.set_stack_window(outer);
    if (!made) return false;
    cpu.rip = load_return_address(window, /*is_64bit=*/false);
    cpu.set_sp(sp + size);
    if (g_count_direct_crossings.load(std::memory_order_relaxed)) {
        ++t_direct_crossings;
    }
    return true;
}

bool try_brief_direct_thunk(
    const winapi::DirectThunk& direct,
    cpu::CpuState& cpu,
    GuestMemory& memory,
    winapi::Marshaler& marshaler,
    CrossingThread& thread,
    DirectThunkResult& result) {
    const bool made = cross_briefly(direct, cpu, memory, marshaler, thread, result, [&] {
        return direct.handler.brief(direct.handler.context, marshaler, direct.handler.slot);
    });
    if (made && g_count_direct_crossings.load(std::memory_order_relaxed)) {
        ++t_direct_crossings;
    }
    return made;
}

}  // namespace vitreo::cli
