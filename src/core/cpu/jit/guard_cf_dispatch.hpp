// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file guard_cf_dispatch.hpp
/// @brief The runtime's Control Flow Guard dispatch stub, as the JIT sees it.
///
/// An image built with /guard:cf makes every indirect call through
/// `call [__guard_dispatch_icall_fptr]` (and indirect tail calls through
/// `jmp [__guard_dispatch_icall_fptr]`) with the real target in RAX. When CFG
/// is not enforced, Windows leaves that pointer at a bare `jmp rax`
/// (`_guard_dispatch_icall_nop`), and so does Vitreo: core/pe's
/// install_guard_cf_stubs maps one runtime-owned page holding it (see
/// core/pe/loader/load_config.hpp). Architecturally the pair is
///
///     call [p]   ; push next_rip ; RIP := [p]  (= stub)
///     jmp rax    ; RIP := RAX
///
/// so a call site whose loaded target IS that stub may transfer straight to
/// RAX after the push: the stack, every register and the flags end up
/// identical, and only the stub's own block hop disappears. Intel SDM Vol. 2
/// JMP: a non-canonical RAX raises #GP(0) at the `jmp rax` itself, so the
/// direct transfer is taken only for a canonical RAX; otherwise the call goes
/// to the stub and faults there exactly as before.
///
/// The stub page is runtime code like ntdll's, not part of any guest image.
/// Generated code compares the loaded target with JitContext's copy of this
/// address at run time, so a guest that repoints the CFG function pointer
/// simply takes the normal path, and the emitted words are the same in every
/// process (the translation store and images share them).

#include <vitreo/types.hpp>

#include <atomic>

namespace vitreo::cpu::jit {

namespace detail {
inline std::atomic<u64> g_guard_cf_dispatch_stub{0};
}  // namespace detail

/// Publish the guest address of the runtime's `jmp rax` CFG dispatch stub
/// (0 = none), and copy it into every live JitContext
/// (JitContext::guard_cf_dispatch_stub), which is what generated code reads.
/// Set once by the loader before guest code runs; defined in
/// jit_memory_emit_process_stubs.cpp with the other process-wide publishers.
void set_guard_cf_dispatch_stub(u64 guest_addr) noexcept;

/// The published stub address, or 0 when the runtime installed none.
[[nodiscard]] inline u64 guard_cf_dispatch_stub() noexcept {
    return detail::g_guard_cf_dispatch_stub.load(std::memory_order_acquire);
}

}  // namespace vitreo::cpu::jit
