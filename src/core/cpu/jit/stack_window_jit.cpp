// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file stack_window_jit.cpp
/// @brief Shootdown and refresh of the stack window for translated code.
///        The contract is in core/memory/stack_window.hpp.

#include "stack_window_jit.hpp"
#include "stack_window_plan.hpp"

#include "jit_context.hpp"
#include "jit_helpers.hpp"
#include "jit_shared_body.hpp"
#include "linear_fault.hpp"
#include "core/memory/guest_memory.hpp"

#include <atomic>
#include <cstddef>
#include <mutex>

#include <dlfcn.h>
#include <mach/mach.h>
#include <pthread.h>
#include <sched.h>
#include <sys/ucontext.h>
#include <time.h>

// Assembly entry points and their ends (stack_window_jit.cpp,
// linear_fault_patch.cpp, jit_cold_lazy.cpp). Each saves the whole register
// file, calls C++, and restores it -- X14, the linear base, included.
extern "C" {
void vitreo_jit_stack_window_refresh_trampoline();
void vitreo_jit_stack_window_refresh_trampoline_end();
void vitreo_jit_tso_patch_trampoline();
void vitreo_jit_tso_patch_trampoline_end();
void vitreo_jit_cold_lazy_trampoline();
void vitreo_jit_cold_lazy_trampoline_end();
}

namespace vitreo::cpu::jit {

namespace {

constexpr u64 kPoison = StackWindow::kPoison;
constexpr u8 kAnchor = 17;  // X17: the host address window accesses go through

// The offsets the trampolines below use as literals.
static_assert(offsetof(JitContext, stack_window) == 320 &&
              JIT_CTX_OFF_STACK_WINDOW == 320);
static_assert(offsetof(StackWindow, base) == 40 && JIT_CTX_OFF_WINDOW_BASE == 360);
static_assert(offsetof(StackWindow, lo) == 24 && offsetof(StackWindow, hi) == 32);
static_assert(kPoison == 0x4000000000000ull);

/// The kernel's signal entry stub, as [lo, hi). It has no public symbol, so a
/// handler reads it off its own return address once.
std::atomic<uintptr_t> g_sigtramp_lo{0};
std::atomic<uintptr_t> g_sigtramp_hi{0};
volatile uintptr_t g_probe_return = 0;

__attribute__((noinline)) void sigtramp_probe(int) {
    g_probe_return = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
}

void locate_sigtramp() noexcept {
    static std::once_flag once;
    std::call_once(once, [] {
        // SIGURG: ignored by default and used by nothing in this process.
        struct sigaction probe {};
        struct sigaction before {};
        probe.sa_handler = sigtramp_probe;
        sigemptyset(&probe.sa_mask);
        if (sigaction(SIGURG, &probe, &before) != 0) return;
        sigset_t set;
        sigset_t mask;
        sigemptyset(&set);
        sigaddset(&set, SIGURG);
        pthread_sigmask(SIG_UNBLOCK, &set, &mask);
        (void)pthread_kill(pthread_self(), SIGURG);
        pthread_sigmask(SIG_SETMASK, &mask, nullptr);
        (void)sigaction(SIGURG, &before, nullptr);
        Dl_info info{};
        const uintptr_t at = g_probe_return;
        if (at == 0 || dladdr(reinterpret_cast<void*>(at), &info) == 0 ||
            info.dli_saddr == nullptr) {
            return;
        }
        // The stub is under 100 bytes; what follows it is never a caller.
        const uintptr_t lo = reinterpret_cast<uintptr_t>(info.dli_saddr);
        g_sigtramp_hi.store(at + 64, std::memory_order_relaxed);
        g_sigtramp_lo.store(lo, std::memory_order_release);
    });
}

[[nodiscard]] bool within(uintptr_t pc, void (*first)(), void (*last)()) noexcept {
    return pc >= reinterpret_cast<uintptr_t>(first) &&
           pc < reinterpret_cast<uintptr_t>(last);
}

/// In code that has saved X14 and will put it back: the assembly trampolines
/// above, whose C++ callee is not covered (a revocation then is seen by the
/// trampoline's own look at the window before it restores).
[[nodiscard]] bool restoring_registers(uintptr_t pc) noexcept {
    return within(pc, &vitreo_jit_stack_window_refresh_trampoline,
                  &vitreo_jit_stack_window_refresh_trampoline_end) ||
           within(pc, &vitreo_jit_tso_patch_trampoline,
                  &vitreo_jit_tso_patch_trampoline_end) ||
           within(pc, &vitreo_jit_cold_lazy_trampoline,
                  &vitreo_jit_cold_lazy_trampoline_end);
}

/// Whether the stopped thread is inside a signal handler, whose return will
/// restore registers this cannot reach. Walks the frame chain of a thread
/// that is not running; every address read is on its own live stack.
[[nodiscard]] bool in_signal_handler(const arm_thread_state64_t& s,
                                     const StackWindow& window) noexcept {
    const u64 sp = arm_thread_state64_get_sp(s);
    if (sp >= window.side->signal_lo && sp < window.side->signal_hi) return true;
    const uintptr_t lo = g_sigtramp_lo.load(std::memory_order_acquire);
    const uintptr_t hi = g_sigtramp_hi.load(std::memory_order_relaxed);
    if (lo == 0) return false;
    const auto in_stub = [&](u64 at) {
        at &= 0x7FFFFFFFFFFFull;
        return at >= lo && at < hi;
    };
    if (in_stub(arm_thread_state64_get_pc(s)) ||
        in_stub(arm_thread_state64_get_lr(s))) {
        return true;
    }
    u64 fp = arm_thread_state64_get_fp(s);
    for (u32 depth = 0; depth < 256; ++depth) {
        if (fp < sp || (fp & 7) != 0 || fp + 16 > window.stack_top) return false;
        const u64* const frame = reinterpret_cast<const u64*>(fp);
        if (in_stub(frame[1])) return true;
        if (frame[0] <= fp) return false;
        fp = frame[0];
    }
    return false;
}

/// Whether X17 is about to be used as an address by the code at @p pc: the
/// first word from there on that names X17 as a base before any word writes it.
/// X17 also carries plain guest values, which the poison must not touch.
[[nodiscard]] bool anchor_is_live(uintptr_t pc) noexcept {
    const u32* const code = reinterpret_cast<const u32*>(pc);
    for (u32 i = 0; i < 1024; ++i) {
        const u32 w = __atomic_load_n(&code[i], __ATOMIC_RELAXED);
        const bool load_store = (w & 0x0A000000u) == 0x08000000u;
        if (load_store && ((w >> 5) & 31u) == kAnchor) return true;
        const bool add_imm = (w & 0xFF800000u) == 0x91000000u ||
                             (w & 0xFF800000u) == 0xD1000000u;
        if (add_imm && ((w >> 5) & 31u) == kAnchor && (w & 31u) == kAnchor) {
            return true;  // re-anchored from itself
        }
        if (word_ends_anchor(w)) return false;
    }
    return false;
}

/// StackWindow::shoot_down. Called with the window already emptied and its
/// base poisoned, from the thread that is changing the guest's protection.
///
/// On return the window's thread is in one of these states:
///  * in translated code with the poison in X14 (and in X17 where that is an
///    address), so its next guest access faults; the exception entry of the
///    suspension is a context synchronization event, so an access it had
///    issued before is complete and one after it uses the new registers;
///  * in C++, called from translated code or not in it at all: every way back
///    loads X14 from the poisoned StackWindow::base, and a block entry finds
///    the window empty.
void shoot_down(StackWindow& window) noexcept {
    const thread_act_t thread = window.port;
    const u64 clean = window.base & ~kPoison;
    u64 deadline = 0;
    for (u32 attempt = 0;; ++attempt) {
        if (thread_suspend(thread) != KERN_SUCCESS) return;  // it is gone
        arm_thread_state64_t state;
        mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
        if (thread_get_state(thread, ARM_THREAD_STATE64,
                             reinterpret_cast<thread_state_t>(&state),
                             &count) != KERN_SUCCESS) {
            (void)thread_resume(thread);
            return;
        }
        uintptr_t pc = arm_thread_state64_get_pc(state);
        // A body shared between blocks runs on the caller's registers and
        // faults into its private copy (jit_shared_body.hpp).
        if (const uintptr_t own = shared_body::private_pc(
                pc, arm_thread_state64_get_lr(state))) {
            pc = own;
        }
        if (jit_code_range_contains(pc)) {
            if (state.__x[14] == clean) {
                // X17 = X14 + a guest address in the window (an anchor may lie
                // an access's displacement outside it), or it is no address.
                const StackWindow::Range& range = window.side->revoked;
                const u64 at = state.__x[kAnchor] - clean;
                constexpr u64 kReach = 4096;
                const bool in_window = at + kReach >= range.lo && at < range.hi + kReach;
                if (in_window && anchor_is_live(pc)) {
                    state.__x[kAnchor] |= kPoison;
                }
                state.__x[14] |= kPoison;
                (void)thread_set_state(thread, ARM_THREAD_STATE64,
                                       reinterpret_cast<thread_state_t>(&state),
                                       count);
            }
            // The entry counters' shared tails (emit_tier_counter_tail_body,
            // emit_cold_counter_tail_body) use X14 with the base saved here.
            // Outside them the slot is a leftover nobody reads.
            u64& saved = reinterpret_cast<JitContext*>(
                             reinterpret_cast<u8*>(&window) - JIT_CTX_OFF_STACK_WINDOW)
                             ->cold_counter_save[2];
            if (saved == clean) saved |= kPoison;
            (void)thread_resume(thread);
            return;
        }
        const bool busy = restoring_registers(pc) ||
                          in_signal_handler(state, window);
        (void)thread_resume(thread);
        if (!busy) return;
        // Every handler here is short and takes no lock, so it ends without
        // this thread's help. Except the crash report's, which never returns
        // to the code it interrupted: do not wait for that one for ever.
        if (attempt < 64) continue;
        const u64 now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (attempt == 64) deadline = now + 5'000'000'000ull;
        if (now > deadline) return;
        sched_yield();
    }
}

}  // namespace

/// Called by the refresh trampoline with the bytes the block will access,
/// [need_lo, need_hi). True when a window around @p rsp covers them.
extern "C" __attribute__((used)) u64 vitreo_jit_refresh_stack_window(
    JitContext* ctx, u64 rsp, u64 need_lo, u64 need_hi) noexcept {
    StackWindow& w = ctx->stack_window;
    if (!ctx->memory->refresh_stack_window(w, static_cast<GuestAddr>(rsp),
                                           need_lo, need_hi)) {
        return 0;
    }
    // Revoked again already: the entry test would have failed as well.
    const u64 lo = __atomic_load_n(&w.lo, __ATOMIC_ACQUIRE);
    const u64 hi = __atomic_load_n(&w.hi, __ATOMIC_ACQUIRE);
    return need_lo >= lo && need_hi <= hi && need_lo < need_hi ? 1 : 0;
}

// BLR'd from a block's cold entry arm (JitCompiler::emit_stack_window_guard)
// with X8 = need_lo, X3 = need_hi and X12 = RSP. Everything but X8 (the
// answer), X16, X17 and X30 (saved by the arm) is guest or linkage state and
// survives, flags and vectors included. X14 comes back as the window's base.
extern "C" __attribute__((naked)) void vitreo_jit_stack_window_refresh_trampoline() {
    __asm__ volatile(
        // Near an end of the window but inside it: nothing to do.
        "ldp x16, x17, [x20, #344]\n"
        "sub x16, x8, x16\n"
        "sub x17, x17, x3\n"
        "orr x16, x16, x17\n"
        "tbnz x16, #63, 1f\n"
        "mov x8, #1\n"
        "ret\n"
        "1:\n"
        "sub sp, sp, #688\n"
        "stp x0, x1, [sp, #0]\n"     "stp x2, x3, [sp, #16]\n"
        "stp x4, x5, [sp, #32]\n"    "stp x6, x7, [sp, #48]\n"
        "stp x8, x9, [sp, #64]\n"    "stp x10, x11, [sp, #80]\n"
        "stp x12, x13, [sp, #96]\n"  "stp x14, x15, [sp, #112]\n"
        "stp x16, x17, [sp, #128]\n" "stp x18, x30, [sp, #144]\n"
        "stp q0, q1, [sp, #160]\n"   "stp q2, q3, [sp, #192]\n"
        "stp q4, q5, [sp, #224]\n"   "stp q6, q7, [sp, #256]\n"
        "stp q8, q9, [sp, #288]\n"   "stp q10, q11, [sp, #320]\n"
        "stp q12, q13, [sp, #352]\n" "stp q14, q15, [sp, #384]\n"
        "stp q16, q17, [sp, #416]\n" "stp q18, q19, [sp, #448]\n"
        "stp q20, q21, [sp, #480]\n" "stp q22, q23, [sp, #512]\n"
        "stp q24, q25, [sp, #544]\n" "stp q26, q27, [sp, #576]\n"
        "stp q28, q29, [sp, #608]\n" "stp q30, q31, [sp, #640]\n"
        "mrs x9, nzcv\n" "mrs x10, fpsr\n" "str x9, [sp, #672]\n" "str x10, [sp, #680]\n"
        "mov x0, x20\n" "mov x1, x12\n" "mov x2, x8\n"
        "bl _vitreo_jit_refresh_stack_window\n"
        "str x0, [sp, #64]\n"
        // From this load on a revocation waits until the thread has left.
        "ldr x9, [x20, #360]\n"
        "str x9, [sp, #112]\n"
        "ldr x9, [sp, #672]\n" "ldr x10, [sp, #680]\n" "msr nzcv, x9\n" "msr fpsr, x10\n"
        "ldp q0, q1, [sp, #160]\n"   "ldp q2, q3, [sp, #192]\n"
        "ldp q4, q5, [sp, #224]\n"   "ldp q6, q7, [sp, #256]\n"
        "ldp q8, q9, [sp, #288]\n"   "ldp q10, q11, [sp, #320]\n"
        "ldp q12, q13, [sp, #352]\n" "ldp q14, q15, [sp, #384]\n"
        "ldp q16, q17, [sp, #416]\n" "ldp q18, q19, [sp, #448]\n"
        "ldp q20, q21, [sp, #480]\n" "ldp q22, q23, [sp, #512]\n"
        "ldp q24, q25, [sp, #544]\n" "ldp q26, q27, [sp, #576]\n"
        "ldp q28, q29, [sp, #608]\n" "ldp q30, q31, [sp, #640]\n"
        "ldp x0, x1, [sp, #0]\n"     "ldp x2, x3, [sp, #16]\n"
        "ldp x4, x5, [sp, #32]\n"    "ldp x6, x7, [sp, #48]\n"
        "ldp x8, x9, [sp, #64]\n"    "ldp x10, x11, [sp, #80]\n"
        "ldp x12, x13, [sp, #96]\n"  "ldp x14, x15, [sp, #112]\n"
        "ldp x16, x17, [sp, #128]\n" "ldp x18, x30, [sp, #144]\n"
        "add sp, sp, #688\n"
        "ret\n"
        ".globl _vitreo_jit_stack_window_refresh_trampoline_end\n"
        "_vitreo_jit_stack_window_refresh_trampoline_end:\n");
}

namespace {
std::atomic<bool> g_available{true};
}

void set_stack_window_available_for_test(bool available) noexcept {
    g_available.store(available, std::memory_order_relaxed);
}

void init_stack_window(JitContext& ctx) noexcept {
    locate_sigtramp();
    ctx.stack_window.refresh_stub =
        reinterpret_cast<void*>(&vitreo_jit_stack_window_refresh_trampoline);
    // Without the stub's address a thread inside a signal handler cannot be
    // told from one that is not: no window may then ever be published.
    ctx.stack_window.shoot_down =
        g_sigtramp_lo.load(std::memory_order_acquire) != 0 &&
                g_available.load(std::memory_order_relaxed)
            ? &shoot_down
            : nullptr;
}

StackWindowFault classify_stack_window_fault(ucontext_t* uc, uintptr_t pc,
                                             bool alignment) noexcept {
    auto& s = uc->uc_mcontext->__ss;
    const u32 word =
        __atomic_load_n(reinterpret_cast<const u32*>(pc), __ATOMIC_ACQUIRE);
    if ((s.__x[14] & kPoison) != 0 && s.__x[20] != 0) {
        const auto* const ctx = reinterpret_cast<const JitContext*>(s.__x[20]);
        const u64 clean = s.__x[14] & ~kPoison;
        if (clean == (__atomic_load_n(&ctx->stack_window.base, __ATOMIC_RELAXED) &
                      ~kPoison)) {
            if (word == shadow_return_load_word(12)) {
                // Its guest instruction is complete: the bytes it just stored
                // are read back for the shadow entry only. A wrong value (the
                // page may be gone by now) is a miss, never a wrong return:
                // the RET compares it with what it pops.
                s.__x[4] = 0;
                s.__pc = pc + 4;
                return StackWindowFault::Resume;
            }
            return StackWindowFault::LeaveBlock;
        }
    }
    // LDAPUR / STLUR through the anchor: a window access, which has no
    // variant to patch to. Within the window only a misaligned RSP faults it.
    if (alignment && (word & 0x3F200C00u) == 0x19000000u &&
        ((word >> 5) & 31u) == kAnchor) {
        return StackWindowFault::Interpret;
    }
    return StackWindowFault::NotOurs;
}

}  // namespace vitreo::cpu::jit
