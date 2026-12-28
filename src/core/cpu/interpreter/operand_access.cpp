// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// Interpreter - operand and stack access

#include "interpreter.hpp"
#include "ops/exec_ops.hpp"
#include "ops/helpers.hpp"
#include "../lock_prefix.hpp"
#include "core/memory/mem_watch.hpp"

#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <atomic>

/// @file operand_access.cpp
/// @brief Interpreter operand and stack access
///
/// read_operand and write_operand resolve a decoded register, memory or
/// immediate operand; push_value and pop_value move the guest stack. A failed
/// memory access records the access-violation address and direction Windows
/// reports. check_xstate_image_access validates an XSAVE/XRSTOR image span.

namespace vitreo::cpu {

namespace {

/// The exception record of a failed @p size-byte guest access at @p addr --
/// the same rule as the JIT's checked helpers (jit_raise_memory_av): a
/// NON-CANONICAL byte is #GP, which Windows reports as a read of
/// 0xFFFFFFFFFFFFFFFF; otherwise the direction and the first inaccessible
/// byte, which for an access running from an accessible page into a denied
/// one is the denied page's first byte
/// (tools/oracle_probe/high_address_fault_probe.expected,
/// split_access_fault_address_probe.expected).
void record_access_violation(ExecContext& ctx, u64 addr, usize size,
                             bool is_write) {
    const auto canonical = [](u64 a) {
        return static_cast<u64>(static_cast<i64>(a << 16) >> 16) == a;
    };
    const u64 last = addr + (size > 0 ? size - 1u : 0u);
    if (!canonical(addr) || !canonical(last)) {
        ctx.exception_error = 0;
        ctx.exception_addr = ~u64{0};
        return;
    }
    ctx.exception_error = is_write ? 1 : 0;
    ctx.exception_addr = addr;
    const u64 next_page = (addr | u64{0xFFF}) + 1;
    if (size <= 1 || next_page == 0 || next_page - addr >= size) return;
    GuestAddr base = 0;
    usize region_size = 0;
    MemoryProtection prot{};
    if (ctx.mem.query_region(addr, base, region_size, prot) &&
        has_flag(prot, is_write ? MemoryProtection::Write
                                : MemoryProtection::Read)) {
        ctx.exception_addr = next_page;
    }
}

}  // namespace

// ============================================================================
// Operand read/write (public interface, calls helpers)
// ============================================================================

Result<u64, Error> read_operand(
    ExecContext& ctx,
    const DecodedInstruction& instr,
    usize operand_idx
) noexcept {
    using namespace ops;
    
    if (operand_idx >= instr.operand_count) {
        return Result<u64, Error>::err(Error::InvalidArgument);
    }
    
    const auto& op = instr.operands[operand_idx];
    
    if (is_reg_type(op.type)) {
        // Handle legacy high-byte registers (AH/CH/DH/BH):
        // Without REX prefix, Reg8 indices 4-7 mean AH/CH/DH/BH (byte 1 of the GPR).
        // With REX prefix, indices 4-7 mean SPL/BPL/SIL/DIL and 8-15 mean R8B-R15B.
        if (op.type == OperandType::Reg8 && !instr.prefixes.has_rex()
            && op.reg >= 4 && op.reg <= 7) {
            return Result<u64, Error>::ok(ctx.cpu.gpr.get8h(op.reg - 4));
        }
        return Result<u64, Error>::ok(read_register(ctx, op.type, op.reg));
    }
    
    if (is_mem_type(op.type)) {
        auto addr_result = calc_effective_address(ctx, op.mem);
        if (!addr_result) return Result<u64, Error>::err(addr_result.error());

        u8 size = mem_operand_size(op.type);
        if (size == 0) size = 8; // Default to 64-bit for MemUnknown

        const u64 addr = addr_result.value();
        auto loaded = read_memory(ctx, addr, size);
        if (!loaded) {
            // Windows ACCESS_VIOLATION: ExceptionInformation[0]=0 (read),
            // [1]=faulting VA. Exception handlers read both. The read half of a
            // read-modify-write needs write access already.
            record_access_violation(
                ctx, addr, size,
                operand_idx == 0 && opcode_rewrites_destination(instr.opcode));
        }
        return loaded;
    }
    
    if (is_imm_type(op.type)) {
        return Result<u64, Error>::ok(static_cast<u64>(op.imm));
    }
    
    if (is_rel_type(op.type)) {
        // Sign-extend the relative offset
        switch (op.type) {
            case OperandType::Rel8:
                return Result<u64, Error>::ok(static_cast<u64>(static_cast<i64>(static_cast<i8>(op.imm))));
            case OperandType::Rel16:
                return Result<u64, Error>::ok(static_cast<u64>(static_cast<i64>(static_cast<i16>(op.imm))));
            case OperandType::Rel32:
                return Result<u64, Error>::ok(static_cast<u64>(static_cast<i64>(static_cast<i32>(op.imm))));
            default:
                break;
        }
    }
    
    return Result<u64, Error>::err(Error::NotSupported);
}

VoidResult write_operand(
    ExecContext& ctx,
    const DecodedInstruction& instr,
    usize operand_idx,
    u64 value
) noexcept {
    using namespace ops;
    
    if (operand_idx >= instr.operand_count) {
        return VoidResult::err(Error::InvalidArgument);
    }
    
    const auto& op = instr.operands[operand_idx];
    
    if (is_reg_type(op.type)) {
        // Handle legacy high-byte registers (AH/CH/DH/BH)
        if (op.type == OperandType::Reg8 && !instr.prefixes.has_rex()
            && op.reg >= 4 && op.reg <= 7) {
            ctx.cpu.gpr.set8h(op.reg - 4, static_cast<u8>(value));
            return VoidResult::ok();
        }
        write_register(ctx, op.type, op.reg, value);
        return VoidResult::ok();
    }
    
    if (is_mem_type(op.type)) {
        auto addr_result = calc_effective_address(ctx, op.mem);
        if (!addr_result) return VoidResult::err(addr_result.error());

        u8 size = mem_operand_size(op.type);
        if (size == 0) size = 8; // Default for MemUnknown

        const u64 addr = addr_result.value();
        auto stored = write_memory(ctx, addr, value, size);
        if (!stored) {
            // Windows ACCESS_VIOLATION: ExceptionInformation[0]=1 (write),
            // [1]=faulting VA. The exception handler of a packed executable can
            // expect a write fault at ImageBase while it unpacks, not a zero
            // address reported as a read.
            record_access_violation(ctx, addr, size, /*is_write=*/true);
        }
        return stored;
    }
    
    return VoidResult::err(Error::NotSupported);
}

VoidResult push_value(
    ExecContext& ctx,
    u64 value,
    u8 size
) noexcept {
    u64 sp = ctx.cpu.sp();
    sp -= size;
    if (!ctx.cpu.is_64bit()) sp = static_cast<u32>(sp);  // ESP wraps
    if (ctx.cpu.is_64bit() &&
        ctx.cpu.stack_overflow_dispatch_depth == 0) {
        const GuestAddr teb =
            static_cast<GuestAddr>(ctx.cpu.seg.gs_desc.base);
        const auto stack_limit = ctx.mem.read_u64(teb + 0x10);
        if (stack_limit.is_ok()) {
            // The stack guarantee is recovery space used after an overflow;
            // normal stack operations continue to compare with StackLimit.
            // StackLimit bounds the stack this TEB describes, from
            // DeallocationStack (TEB +0x1478) up. A stack pointer below that
            // reservation is on some other memory -- a stack the program
            // switched to itself, or the 32-bit stack of a 32-bit process
            // running 64-bit code -- where Windows has no guard to hit.
            const u64 reservation = ctx.mem.read_u64(teb + 0x1478).value_or(0);
            if (sp >= stack_limit.value() || sp < reservation) {
                ctx.cpu.stack_overflow_active = false;
            } else if (!ctx.cpu.stack_overflow_active) {
                ctx.cpu.stack_overflow_active = true;
                return VoidResult::err(Error::Overflow);
            }
        }
    }
    auto stored = ops::write_memory(ctx, sp, value, size);
    if (!stored) {
        // A #PF on the slot (tools/oracle_probe/stack_access_fault_probe):
        // STATUS_ACCESS_VIOLATION, a write of the slot. The dispatcher turns
        // one inside the stack guard into STATUS_STACK_OVERFLOW.
        record_access_violation(ctx, sp, size, /*is_write=*/true);
        return stored;
    }

    // Intel SDM Vol. 2 PUSH/CALL: a stack-write fault is precise. Commit the
    // architectural stack pointer only after the return value was written.
    ctx.cpu.set_sp(sp);
    return VoidResult::ok();
}

Result<u64, Error> pop_value(
    ExecContext& ctx,
    u8 size
) noexcept {
    u64 sp = ctx.cpu.sp();
    
    auto result = ops::read_memory(ctx, sp, size);
    if (!result) {
        record_access_violation(ctx, sp, size, /*is_write=*/false);
        return result;
    }

    ctx.cpu.set_sp(sp + size);

    return result;
}

void record_read_access_violation(
    ExecContext& ctx,
    u64 addr,
    usize size
) noexcept {
    record_access_violation(ctx, addr, size, /*is_write=*/false);
}

void record_write_access_violation(
    ExecContext& ctx,
    u64 addr,
    usize size
) noexcept {
    record_access_violation(ctx, addr, size, /*is_write=*/true);
}

bool check_xstate_image_access(
    ExecContext& ctx,
    u64 base,
    usize size,
    bool is_write,
    bool xrstor_header
) noexcept {
    // Protection is per 4 KiB page, so one byte stands for its page.
    const auto accessible = [&](u64 a) {
        if (is_write) return ctx.mem.guest_can_write(a, 1);
        return ctx.mem.read_u8(a).is_ok();
    };
    const u64 last = base + (size - 1);
    u64 first_bad = 0;
    bool all_ok = true;
    for (u64 page = base; ; ) {
        if (!accessible(page)) {
            first_bad = page;
            all_ok = false;
            break;
        }
        const u64 next = (page | u64{0xFFF}) + 1;
        if (next == 0 || next > last) break;
        page = next;
    }
    if (all_ok) return true;

    u64 reported = first_bad;
    if (xrstor_header && size > 520 && !accessible(base + 520)) {
        reported = base + 520;
    } else if (!accessible(last)) {
        reported = last;
    }
    ctx.exception = CpuException::PageFault;
    ctx.exception_error = is_write ? 1 : 0;
    ctx.exception_addr = reported;
    return false;
}

} // namespace vitreo::cpu
