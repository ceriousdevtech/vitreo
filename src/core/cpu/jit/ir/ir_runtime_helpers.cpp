// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file ir_runtime_helpers.cpp
/// @brief Host helpers that emitted Tier 1 code calls by BLR: DIV/IDIV, the PUSHF/POPF flag image and the slow path
///        of a LOCKed read-modify-write (declared in ir_emit_internal.hpp).

#include <atomic>

#include "../jit_helpers_internal.hpp"
#include "../jit_helpers_lock_internal.hpp"
#include "core/cpu/divide64.hpp"
#include "core/cpu/lock_prefix.hpp"
#include "core/memory/write_watch_traps.hpp"
#include "ir_emit_internal.hpp"

namespace vitreo::cpu::jit {

namespace {

template <typename T>
[[nodiscard]] T atomic_result(ir::AtomicKind kind, T old, T source,
                              T expected) noexcept {
    switch (kind) {
    case ir::AtomicKind::Add: return static_cast<T>(old + source);
    case ir::AtomicKind::Clr: return static_cast<T>(old & static_cast<T>(~source));
    case ir::AtomicKind::Set: return static_cast<T>(old | source);
    case ir::AtomicKind::Eor: return static_cast<T>(old ^ source);
    case ir::AtomicKind::Swp: return source;
    case ir::AtomicKind::Cas: return old == expected ? source : old;
    }
    return old;
}

template <typename T>
[[nodiscard]] T host_atomic_rmw(Byte* host, ir::AtomicKind kind, T source,
                                T expected) noexcept {
    std::atomic_ref<T> cell(*reinterpret_cast<T*>(host));
    switch (kind) {
    case ir::AtomicKind::Add: return cell.fetch_add(source);
    case ir::AtomicKind::Clr: return cell.fetch_and(static_cast<T>(~source));
    case ir::AtomicKind::Set: return cell.fetch_or(source);
    case ir::AtomicKind::Eor: return cell.fetch_xor(source);
    case ir::AtomicKind::Swp: return cell.exchange(source);
    case ir::AtomicKind::Cas: cell.compare_exchange_strong(expected, source); return expected;
    }
    return 0;
}

template <typename T>
[[nodiscard]] u64 locked_rmw(CpuState* cpu, GuestMemory* mem, GuestAddr addr,
                             ir::AtomicKind kind, u64 source_bits,
                             u64 expected_bits) {
    const T source = static_cast<T>(source_bits);
    const T expected = static_cast<T>(expected_bits);
    // A locked RMW is a store through the host mapping, which nothing else
    // records for GetWriteWatch: over-report, never under-report.
    write_watch::record_store(addr, sizeof(T));
    Byte* host = mem->host_ptr_store(addr, sizeof(T));
    LockPrefixGuard guard(host, sizeof(T));
    if (host != nullptr && reinterpret_cast<uintptr_t>(host) % sizeof(T) == 0)
        return host_atomic_rmw<T>(host, kind, source, expected);
    // No writable host pointer, or a split lock. CMPXCHG checks that the
    // destination is writable whether or not it stores.
    if (kind == ir::AtomicKind::Cas && host == nullptr &&
        jit_cmpxchg_dest_faults(cpu, mem, addr, sizeof(T))) {
        return 0;
    }
    T old{};
    bool ok = false;
    const auto access = [&](auto read, auto write) {
        const auto result = read();
        if (!result.is_ok()) return;
        old = result.value();
        const T next = atomic_result(kind, old, source, expected);
        ok = (kind == ir::AtomicKind::Cas && old != expected) ||
             !write(next).is_err();
    };
    if constexpr (sizeof(T) == 1)
        access([&] { return mem->read_u8(addr); }, [&](T v) { return mem->write_u8(addr, v); });
    else if constexpr (sizeof(T) == 2)
        access([&] { return mem->read_u16(addr); }, [&](T v) { return mem->write_u16(addr, v); });
    else if constexpr (sizeof(T) == 4)
        access([&] { return mem->read_u32(addr); }, [&](T v) { return mem->write_u32(addr, v); });
    else
        access([&] { return mem->read_u64(addr); }, [&](T v) { return mem->write_u64(addr, v); });
    if (!ok) {
        jit_lock_raise_av(cpu, mem, addr, sizeof(T), true);
        return 0;
    }
    return old;
}

}  // namespace

extern "C" u64 jit_ir_atomic_rmw(CpuState* cpu, GuestMemory* mem, u64 addr,
                                 u64 source, u64 expected, u32 form) {
    const auto kind = static_cast<ir::AtomicKind>(form >> 4);
    const u32 size = 1u << (form & 3u);
    const GuestAddr at = static_cast<GuestAddr>(addr);
    // XCHG into translated code is left to the interpreter, as for the
    // stencil's XCHG.
    if (kind == ir::AtomicKind::Swp &&
        jit_exchange_rewrites_code(cpu, mem, addr, size)) {
        return 0;
    }
    const ExchangeBesideCode report(
        kind == ir::AtomicKind::Swp ? mem : nullptr, addr, size);
    switch (size) {
    case 1: return locked_rmw<u8>(cpu, mem, at, kind, source, expected);
    case 2: return locked_rmw<u16>(cpu, mem, at, kind, source, expected);
    case 4: return locked_rmw<u32>(cpu, mem, at, kind, source, expected);
    default: return locked_rmw<u64>(cpu, mem, at, kind, source, expected);
    }
}

// DIV / IDIV at every width.
//
// Returns 0 on success and nonzero for #DE, and commits NOTHING on the #DE
// path -- a zero divisor or a quotient that does not fit the destination must
// leave the guest exactly as it was, which is why the decision and the two
// register writes live together in one helper instead of being assembled from
// IR arithmetic. The emitted code branches on the status and raises.
//
// The arithmetic mirrors `exec_div`/`exec_idiv` (Intel SDM Vol. 2 DIV/IDIV):
// the byte forms divide AX and write AL/AH, the word forms divide DX:AX and
// write AX/DX, the doubleword forms divide EDX:EAX and write EAX/EDX (a
// 32-bit write, so bits 63:32 of both are cleared), and the quadword forms
// divide RDX:RAX. Flags are UNDEFINED after all of them and are left alone.
extern "C" int jit_ir_divide(CpuState* cpu, u64 divisor_bits, u32 kind) {
    constexpr u8 kRax = 0;
    constexpr u8 kRdx = 2;
    switch (static_cast<ir::DivideKind>(kind)) {
    case ir::DivideKind::Div8: {
        const u8 divisor = static_cast<u8>(divisor_bits);
        if (divisor == 0) return 1;
        const u16 ax = cpu->gpr.get16(kRax);
        const u16 quotient = static_cast<u16>(ax / divisor);
        if (quotient > 0xFF) return 1;
        const u8 remainder = static_cast<u8>(ax % divisor);
        cpu->gpr.set8l(kRax, static_cast<u8>(quotient));
        cpu->gpr.set8h(kRax, remainder);
        return 0;
    }
    case ir::DivideKind::Idiv8: {
        const i8 divisor = static_cast<i8>(static_cast<u8>(divisor_bits));
        if (divisor == 0) return 1;
        const i16 ax = static_cast<i16>(cpu->gpr.get16(kRax));
        const i16 quotient = static_cast<i16>(ax / divisor);
        if (quotient > 127 || quotient < -128) return 1;
        const i8 remainder = static_cast<i8>(ax % divisor);
        cpu->gpr.set8l(kRax, static_cast<u8>(quotient));
        cpu->gpr.set8h(kRax, static_cast<u8>(remainder));
        return 0;
    }
    case ir::DivideKind::Div16: {
        const u16 divisor = static_cast<u16>(divisor_bits);
        if (divisor == 0) return 1;
        const u32 dividend =
            (static_cast<u32>(cpu->gpr.get16(kRdx)) << 16) | cpu->gpr.get16(kRax);
        const u32 quotient = dividend / divisor;
        if (quotient > 0xFFFF) return 1;
        const u16 remainder = static_cast<u16>(dividend % divisor);
        cpu->gpr.set16(kRax, static_cast<u16>(quotient));
        cpu->gpr.set16(kRdx, remainder);
        return 0;
    }
    case ir::DivideKind::Div32: {
        const u32 divisor = static_cast<u32>(divisor_bits);
        if (divisor == 0) return 1;
        const u64 dividend =
            (static_cast<u64>(cpu->gpr.get32(kRdx)) << 32) | cpu->gpr.get32(kRax);
        const u64 quotient = dividend / divisor;
        if (quotient > 0xFFFFFFFFull) return 1;
        cpu->gpr.set32(kRax, static_cast<u32>(quotient));
        cpu->gpr.set32(kRdx, static_cast<u32>(dividend % divisor));
        return 0;
    }
    case ir::DivideKind::Idiv32: {
        const i32 divisor = static_cast<i32>(static_cast<u32>(divisor_bits));
        if (divisor == 0) return 1;
        const i64 dividend = static_cast<i64>(
            (static_cast<u64>(cpu->gpr.get32(kRdx)) << 32) | cpu->gpr.get32(kRax));
        // INT64_MIN / -1 is undefined in C++; its quotient 2^63 does not fit
        // 32 bits either, so it is #DE like every other overflow.
        if (divisor == -1 && dividend == INT64_MIN) return 1;
        const i64 quotient = dividend / divisor;
        if (quotient > INT32_MAX || quotient < INT32_MIN) return 1;
        cpu->gpr.set32(kRax, static_cast<u32>(static_cast<i32>(quotient)));
        cpu->gpr.set32(kRdx, static_cast<u32>(static_cast<i32>(dividend % divisor)));
        return 0;
    }
    case ir::DivideKind::Div64:
        return divide_rdx_rax<false>(*cpu, divisor_bits) ? 0 : 1;
    case ir::DivideKind::Idiv64:
        return divide_rdx_rax<true>(*cpu, divisor_bits) ? 0 : 1;
    case ir::DivideKind::Idiv16: {
        const i16 divisor = static_cast<i16>(static_cast<u16>(divisor_bits));
        if (divisor == 0) return 1;
        const i32 dividend = static_cast<i32>(
            (static_cast<u32>(cpu->gpr.get16(kRdx)) << 16) | cpu->gpr.get16(kRax));
        const i32 quotient = dividend / divisor;
        if (quotient > 32767 || quotient < -32768) return 1;
        const i16 remainder = static_cast<i16>(dividend % divisor);
        cpu->gpr.set16(kRax, static_cast<u16>(quotient));
        cpu->gpr.set16(kRdx, static_cast<u16>(remainder));
        return 0;
    }
    }
    return 1;  // The verifier admits no other kind.
}

// PUSHF / POPF, as helper calls rather than emitted masking.
//
// Both rules live in exactly one place this way -- the same masks the
// interpreter applies (Intel SDM Vol. 2 PUSHF/POPF) -- instead of being
// re-derived in generated code, where a drift between the two tiers would be
// silent. Neither can fail, so neither is a may-fault op; they clobber the
// AAPCS caller-saved set like any other helper, which is why they end a
// segment.
extern "C" u64 jit_ir_flags_image(CpuState* cpu) {
    // A stale RFLAGS image is the whole hazard: PUSHF must observe the flags
    // the preceding arithmetic produced.
    cpu->materialize_lazy_flags();
    // Intel SDM Vol. 2 PUSHF: the reserved bits read zero in the pushed image
    // and bit 1 always reads one.
    return (cpu->flags.rflags & 0x00FCFFFFull) | 0x2ull;
}

extern "C" void jit_ir_flags_install(CpuState* cpu, u64 value, u32 width) {
    cpu->flags.rflags = popf_flags_image(cpu->flags.rflags, value,
                                        static_cast<u8>(width), false);
    // A POPF is a full flag write: whatever the block still owed is dead, and
    // the CF/OF overlays a partial writer left behind must not be re-applied.
    cpu->set_flag_op(CpuState::FlagOp::None);
}

}  // namespace vitreo::cpu::jit
