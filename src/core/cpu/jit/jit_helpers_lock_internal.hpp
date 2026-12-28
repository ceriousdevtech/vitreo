// SPDX-License-Identifier: LGPL-2.1-only

/// @file jit_helpers_lock_internal.hpp
/// @brief jit_lock_raise_av, shared by the jit_helpers_lock*.cpp translation
/// units.
///
/// PRIVATE: included only by the jit_helpers_lock*.cpp files, never by
/// jit_helpers.hpp. jit_lock_raise_av was a file-local helper (anonymous
/// namespace) in jit_helpers_lock.cpp. It keeps internal linkage here as a
/// `static inline` function, so each includer gets its own copy and no
/// external symbol is created.
///
/// Split out of jit_helpers_lock.cpp.

#pragma once

#include "jit_helpers.hpp"
#include "jit_helpers_internal.hpp"
#include "../seh/seh32.hpp"

namespace vitreo::cpu::jit {

// Intel SDM Vol. 2 LOCK / Vol. 3 paging: a LOCK RMW to an unmapped or
// non-writable address raises #PF/#GP. Mapping that to STATUS_ACCESS_VIOLATION
// matches the ordinary JIT load/store helpers. A silent return leaves GPRs
// unchanged (ZF from the previous insn, addend still in the XADD register) so
// the guest continues as if the RMW completed -- Qt QMutex unlock then
// dereferences a null QMutexPrivate at [this+0xc].
/// An exchange whose memory operand lies in translated code (Intel SDM
/// Vol. 3A "Self-Modifying Code"; self_modifying_code_probe "ahead xchg"). The
/// helpers write through the host mapping, which neither retires the
/// translation nor stops the compiled block that issued the exchange, so such
/// an exchange is not performed here: the helper returns with this request
/// pending, the block leaves through its raise exit, and
/// JitCompiler::execute runs the instruction in the interpreter (the
/// lowering published its address). Returns true when the request was made.
static inline bool jit_exchange_rewrites_code(CpuState* cpu, GuestMemory* mem,
                                              u64 addr, usize size) noexcept {
    if (cpu == nullptr || mem == nullptr ||
        !mem->jit_code_lines_overlap(static_cast<GuestAddr>(addr), size)) {
        return false;
    }
    auto& pending = cpu->pending_raise;
    if (pending.active) return true;
    pending.active = true;
    pending.from_helper = true;
    pending.code = CpuState::kPendingReinterpretInstruction;
    pending.flags = 0;
    pending.num_args = 0;
    // Retire the translations of the target by the same test that sent the
    // exchange here; the interpreter's own notification depends on the
    // page's protection instead.
    mem->notify_executable_write(static_cast<GuestAddr>(addr), size);
    return true;
}

/// For the exchange that jit_exchange_rewrites_code() let through: reports the
/// store once it is made, in case its bytes were translated meanwhile.
struct ExchangeBesideCode {
    GuestMemory* mem;
    GuestAddr addr;
    usize size;
    ExchangeBesideCode(GuestMemory* m, u64 a, usize n) noexcept
        : mem(m), addr(static_cast<GuestAddr>(a)), size(n) {}
    ~ExchangeBesideCode() {
        if (mem != nullptr) mem->note_store_beside_code(addr, size);
    }
    ExchangeBesideCode(const ExchangeBesideCode&) = delete;
    ExchangeBesideCode& operator=(const ExchangeBesideCode&) = delete;
};

/// A locked access of @p width bytes at @p addr failed: the record names the
/// first inaccessible byte, or a read of ~0 for a non-canonical address.
static inline void jit_lock_raise_av(CpuState* cpu, GuestMemory* mem, u64 addr,
                                     usize width, bool is_write) noexcept {
    jit_raise_guest_av(cpu, mem, static_cast<GuestAddr>(addr), width, is_write);
}

} // namespace vitreo::cpu::jit
