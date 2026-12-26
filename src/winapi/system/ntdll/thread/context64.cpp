// SPDX-License-Identifier: LGPL-2.1-only

/// @file context64.cpp
/// @brief x64 CONTEXT record access and UNWIND_INFO interpretation.
///
/// Two Windows contracts live here, both of them byte-layout decoders:
///
///  - The AMD64 CONTEXT structure. Guest CPU state is written into a guest
///    CONTEXT record at the documented field offsets, which is what
///    RtlCaptureContext and the exception dispatcher hand to guest code.
///
///  - The UNWIND_INFO / UNWIND_CODE format from the x64 exception-handling
///    ABI. RtlVirtualUnwind replays those codes in reverse to reconstruct the
///    caller's register state one frame up.
///
/// The unwind codes and instruction bytes are decoded from guest memory.

#include "winapi/system/ntdll/thread/context64.hpp"

#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "core/cpu/state/context64_record.hpp"
#include "core/cpu/state/context32_record.hpp"
#include "core/cpu/state/cpu_state.hpp"

namespace vitreo::winapi::inline ntdll {
namespace {

constexpr u32 CONTEXT_AMD64 = 0x00100000;
constexpr u32 CONTEXT_CONTROL = 0x00000001;
constexpr u32 CONTEXT_INTEGER = 0x00000002;
constexpr u32 CONTEXT_SEGMENTS = 0x00000004;
constexpr u32 CONTEXT_FLOATING_POINT = 0x00000008;
constexpr u32 CONTEXT_DEBUG_REGISTERS = 0x00000010;
constexpr u32 CONTEXT_FULL = CONTEXT_AMD64 | CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_FLOATING_POINT;

constexpr u8 UNW_FLAG_EHANDLER = 0x01;
constexpr u8 UNW_FLAG_UHANDLER = 0x02;
constexpr u8 UNW_FLAG_CHAININFO = 0x04;
constexpr u32 kMaxUnwindChainEntries = 32;

constexpr u8 UWOP_PUSH_NONVOL = 0;
constexpr u8 UWOP_ALLOC_LARGE = 1;
constexpr u8 UWOP_ALLOC_SMALL = 2;
constexpr u8 UWOP_SET_FPREG = 3;
constexpr u8 UWOP_SAVE_NONVOL = 4;
constexpr u8 UWOP_SAVE_NONVOL_FAR = 5;
constexpr u8 UWOP_EPILOG = 6;
constexpr u8 UWOP_SAVE_XMM128 = 8;
constexpr u8 UWOP_SAVE_XMM128_FAR = 9;
constexpr u8 UWOP_PUSH_MACHFRAME = 10;

constexpr GuestAddr CONTEXT64_RSP_OFFSET = 0x98;
constexpr GuestAddr CONTEXT64_RBP_OFFSET = 0xA0;
constexpr GuestAddr CONTEXT64_RIP_OFFSET = 0xF8;
// winnt.h: CONTEXT.FltSave (XMM_SAVE_AREA32) at 0x100; its XmmRegisters[16]
// at +0xA0 -- the same storage the Xmm0..Xmm15 union members name.
constexpr GuestAddr CONTEXT64_XMM0_OFFSET = 0x1A0;

[[nodiscard]] GuestAddr context_gpr_offset(u8 reg) {
    switch (reg) {
        case 0: return 0x78; // RAX
        case 1: return 0x80; // RCX
        case 2: return 0x88; // RDX
        case 3: return 0x90; // RBX
        case 4: return 0x98; // RSP
        case 5: return 0xA0; // RBP
        case 6: return 0xA8; // RSI
        case 7: return 0xB0; // RDI
        case 8: return 0xB8; // R8
        case 9: return 0xC0; // R9
        case 10: return 0xC8; // R10
        case 11: return 0xD0; // R11
        case 12: return 0xD8; // R12
        case 13: return 0xE0; // R13
        case 14: return 0xE8; // R14
        case 15: return 0xF0; // R15
        default: return 0;
    }
}

void write_context64_gpr(Marshaler& m, GuestAddr ctx_addr, u8 reg, u64 value) {
    GuestAddr offset = context_gpr_offset(reg);
    if (offset != 0) {
        (void)m.write_u64(ctx_addr + offset, value);
    }
}

[[nodiscard]] u64 read_context64_gpr(Marshaler& m, GuestAddr ctx_addr, u8 reg) {
    GuestAddr offset = context_gpr_offset(reg);
    if (offset == 0) {
        return 0;
    }
    auto value = m.read_u64(ctx_addr + offset);
    return value.is_ok() ? value.value() : 0;
}

// KNONVOLATILE_CONTEXT_POINTERS (winnt.h, AMD64): FloatingContext[16]
// (PM128A) at 0, then IntegerContext[16] (PULONG64) at 0x80, both indexed by
// register number. RtlVirtualUnwind stores the stack address each restored
// register came from and leaves every other entry as the caller set it
// (tools/oracle_probe/virtual_unwind_pointers_probe). CoreCLR's funclet
// calls read and write the caller's nonvolatiles through these.
constexpr GuestAddr kContextPointersIntegerOffset = 0x80;

void record_integer_pointer(Marshaler& m, GuestAddr pointers, u8 reg,
                            GuestAddr slot) {
    if (pointers != 0 && reg < 16) {
        (void)m.write_u64(pointers + kContextPointersIntegerOffset +
                              static_cast<GuestAddr>(reg) * 8,
                          slot);
    }
}

void record_floating_pointer(Marshaler& m, GuestAddr pointers, u8 reg,
                             GuestAddr slot) {
    if (pointers != 0 && reg < 16) {
        (void)m.write_u64(pointers + static_cast<GuestAddr>(reg) * 8, slot);
    }
}

[[nodiscard]] GuestAddr unwind_info_trailer(GuestAddr unwind_addr, u8 count) {
    const usize aligned_count = (static_cast<usize>(count) + 1u) & ~1u;
    return unwind_addr + 4 + aligned_count * 2;
}

[[nodiscard]] GuestAddr primary_function_start(Marshaler& m, GuestAddr image_base,
                                               GuestAddr entry) {
    for (u32 hop = 0; hop < kMaxUnwindChainEntries; ++hop) {
        const u32 unwind_rva = m.read_u32(entry + 8).value_or(0);
        if (unwind_rva == 0) return 0;
        const GuestAddr unwind_addr = image_base + unwind_rva;
        const auto version_flags = m.read_u8(unwind_addr);
        if (!version_flags.is_ok()) return 0;
        if (((version_flags.value() >> 3) & UNW_FLAG_CHAININFO) == 0) {
            const auto begin_rva = m.read_u32(entry);
            return begin_rva.is_ok() ? image_base + begin_rva.value() : 0;
        }
        const auto count = m.read_u8(unwind_addr + 2);
        if (!count.is_ok()) return 0;
        entry = unwind_info_trailer(unwind_addr, count.value());
    }
    return 0;
}

struct EpilogFunction {
    const ModuleManager* modules;
    GuestAddr image_base;
    GuestAddr entry;
    GuestAddr begin;
    GuestAddr end;
};

[[nodiscard]] bool is_tail_branch(Marshaler& m, const EpilogFunction& function,
                                  GuestAddr target) {
    if (target >= function.begin && target < function.end) {
        return target == function.begin &&
               target == primary_function_start(m, function.image_base, function.entry);
    }
    if (function.modules == nullptr) return true;
    GuestAddr target_base = 0;
    const GuestAddr target_entry =
        function.modules->lookup_runtime_function_entry(target, &target_base);
    if (target_entry == 0 || target_base != function.image_base) return true;

    // Chained entries can describe noncontiguous ranges of one function.
    // The chain's inline copy can have a different address than its .pdata
    // record, and distinct functions can share the same UNWIND_INFO.
    // A jump to the primary's entry can tail-call the function recursively.
    const GuestAddr target_primary = primary_function_start(m, target_base, target_entry);
    return target_primary == 0 || target == target_primary ||
           target_primary != primary_function_start(m, function.image_base, function.entry);
}

// Learn x64 EH, "Unwind procedure": the epilog ends in `ret`, or in a `jmp`
// of the allowed forms. Measured on Windows
// (virtual_unwind_pointers_probe case C): `ret`, `rep ret`, `jmp rel8` and
// `jmp rel32` whose target is outside the function, and `jmp` through a
// ModRM memory operand with mod 00 (`jmp [rip+disp32]`, with or without
// REX.W) all end an epilog. The chain-branches probe also measures direct
// jumps between fragments and recursive tail jumps to the primary entry.
[[nodiscard]] bool is_epilog_terminator(Marshaler& m, GuestAddr pc, u8 rex,
                                        u8 opcode, const EpilogFunction& function) {
    if (opcode == 0xC3u) return rex == 0;
    if (rex != 0 && opcode != 0xFFu) return false;
    if (opcode == 0xF3u) return m.read_u8(pc + 1).value_or(0) == 0xC3u;
    if (opcode == 0xEBu) {
        auto rel = m.read_u8(pc + 1);
        if (!rel.is_ok()) return false;
        const i64 displacement = static_cast<i8>(rel.value());
        return is_tail_branch(m, function, pc + 2 + static_cast<GuestAddr>(displacement));
    }
    if (opcode == 0xE9u) {
        auto rel = m.read_u32(pc + 1);
        if (!rel.is_ok()) return false;
        const i64 displacement = static_cast<i32>(rel.value());
        return is_tail_branch(m, function, pc + 5 + static_cast<GuestAddr>(displacement));
    }
    if (opcode == 0xFFu) {
        auto modrm = m.read_u8(pc + 1);
        if (!modrm.is_ok()) return false;
        return (modrm.value() >> 6) == 0 && ((modrm.value() >> 3) & 7u) == 4u;
    }
    return false;
}

// Returns true when ControlPc is in an epilog, after applying the rest of
// it: the pops (with their ContextPointers), RSP past the return address
// and RIP. *terminator_rsp receives RSP at the ret/jmp.
[[nodiscard]] bool unwind_epilog64(Marshaler& m, GuestAddr control_pc,
                                   const EpilogFunction& function, GuestAddr ctx_addr,
                                   GuestAddr context_pointers,
                                   u64* terminator_rsp) {
    u64 rsp = read_context64_gpr(m, ctx_addr, 4);
    struct RestoredReg { u8 reg; u64 value; GuestAddr slot; };
    RestoredReg restored[16]{};
    usize restored_count = 0;
    GuestAddr pc = control_pc;

    for (usize instruction = 0; instruction < 16 && pc < function.end;
         ++instruction) {
        u8 rex = 0;
        auto first = m.read_u8(pc);
        if (!first.is_ok()) return false;
        u8 opcode = first.value();
        if ((opcode & 0xF0u) == 0x40u) {
            rex = opcode;
            auto next = m.read_u8(++pc);
            if (!next.is_ok()) return false;
            opcode = next.value();
        }

        if (opcode >= 0x58u && opcode <= 0x5Fu) {
            const u8 reg = static_cast<u8>((opcode - 0x58u) |
                                           ((rex & 1u) ? 8u : 0u));
            auto value = m.read_u64(rsp);
            if (!value.is_ok() || restored_count == 16) return false;
            restored[restored_count++] = RestoredReg{reg, value.value(), rsp};
            rsp += 8;
            ++pc;
            continue;
        }

        if (rex == 0x48u && opcode == 0x83u &&
            m.read_u8(pc + 1).value_or(0) == 0xC4u) {
            auto amount = m.read_u8(pc + 2);
            if (!amount.is_ok()) return false;
            rsp += amount.value();
            pc += 3;
            continue;
        }
        if (rex == 0x48u && opcode == 0x81u &&
            m.read_u8(pc + 1).value_or(0) == 0xC4u) {
            auto amount = m.read_u32(pc + 2);
            if (!amount.is_ok()) return false;
            rsp += amount.value();
            pc += 6;
            continue;
        }

        // Microsoft x64 permits `lea rsp, displacement[FPReg]` as the
        // frame-pointer form of fixed-stack deallocation. The ModRM/SIB form
        // must name RSP as the destination and have no index register.
        if ((rex & 0x48u) == 0x48u && opcode == 0x8Du) {
            auto modrm_read = m.read_u8(pc + 1);
            if (!modrm_read.is_ok()) return false;
            const u8 modrm = modrm_read.value();
            const u8 mod = static_cast<u8>(modrm >> 6);
            const u8 dst = static_cast<u8>(
                ((modrm >> 3) & 7u) | ((rex & 4u) ? 8u : 0u));
            u8 base = static_cast<u8>(
                (modrm & 7u) | ((rex & 1u) ? 8u : 0u));
            GuestAddr displacement_addr = pc + 2;
            if ((modrm & 7u) == 4u) {
                auto sib_read = m.read_u8(displacement_addr++);
                if (!sib_read.is_ok()) return false;
                const u8 sib = sib_read.value();
                if (((sib >> 3) & 7u) != 4u) return false;
                base = static_cast<u8>(
                    (sib & 7u) | ((rex & 1u) ? 8u : 0u));
            }
            if (dst != 4u || (mod != 1u && mod != 2u)) return false;

            i64 displacement = 0;
            if (mod == 1u) {
                auto value = m.read_u8(displacement_addr);
                if (!value.is_ok()) return false;
                displacement = static_cast<i8>(value.value());
                ++displacement_addr;
            } else {
                auto value = m.read_u32(displacement_addr);
                if (!value.is_ok()) return false;
                displacement = static_cast<i32>(value.value());
                displacement_addr += 4;
            }
            rsp = static_cast<u64>(
                static_cast<i64>(read_context64_gpr(
                    m, ctx_addr, base)) + displacement);
            pc = displacement_addr;
            continue;
        }

        // A terminator alone at ControlPc is an epilog too (Windows: a bare
        // `ret` pops only the return address).
        if (is_epilog_terminator(m, pc, rex, opcode, function)) {
            auto caller = m.read_u64(rsp);
            if (!caller.is_ok()) return false;
            for (usize i = 0; i < restored_count; ++i) {
                write_context64_gpr(
                    m, ctx_addr, restored[i].reg, restored[i].value);
                record_integer_pointer(m, context_pointers, restored[i].reg,
                                       restored[i].slot);
            }
            if (terminator_rsp != nullptr) *terminator_rsp = rsp;
            (void)m.write_u64(ctx_addr + CONTEXT64_RSP_OFFSET, rsp + 8);
            (void)m.write_u64(
                ctx_addr + CONTEXT64_RIP_OFFSET, caller.value());
            return true;
        }
        return false;
    }
    return false;
}


} // namespace

[[nodiscard]] bool unwind_context64(Marshaler& m,
                                    const ModuleManager* modules,
                                    GuestAddr image_base,
                                    GuestAddr control_pc,
                                    GuestAddr function_entry_addr,
                                    GuestAddr ctx_addr,
                                    GuestAddr handler_data_addr,
                                    GuestAddr establisher_frame_addr,
                                    GuestAddr* handler_routine_out,
                                    u32 handler_type,
                                    GuestAddr context_pointers,
                                    GuestAddr* saved_rip_slot) {
    if (saved_rip_slot != nullptr) *saved_rip_slot = 0;
    if (image_base == 0 || function_entry_addr == 0 || ctx_addr == 0) {
        return false;
    }

    u64 rsp = 0;
    auto rsp_read = m.read_u64(ctx_addr + CONTEXT64_RSP_OFFSET);
    if (rsp_read.is_ok()) {
        rsp = rsp_read.value();
    }
    GuestAddr establisher_frame = rsp;

    // Learn x64 EH: UNW_FLAG_CHAININFO shares unwind codes across split
    // functions. The chained node ends with a RUNTIME_FUNCTION for the
    // primary; the language handler lives on the primary. Follow the chain
    // before popping the return address.
    GuestAddr current_entry = function_entry_addr;
    u8 flags = 0;
    u8 count = 0;
    GuestAddr unwind_addr = 0;
    // Learn x64 EH, UWOP_PUSH_MACHFRAME: the frame restores RIP and RSP
    // itself, so no return address is popped afterwards.
    bool machine_frame = false;
    u64 machine_frame_rip = 0;

    // Learn, RtlVirtualUnwind: no handler is reported while ControlPc is in
    // the prolog (or an epilog) of the function it names.
    bool reported_in_prolog = false;

    for (u32 hop = 0; hop < kMaxUnwindChainEntries; ++hop) {
    auto begin_rva = m.read_u32(current_entry + 0x0);
    auto end_rva = m.read_u32(current_entry + 0x4);
    auto unwind_rva = m.read_u32(current_entry + 0x8);
    if (!begin_rva.is_ok() || !end_rva.is_ok() || !unwind_rva.is_ok() || unwind_rva.value() == 0) {
        return false;
    }

    unwind_addr = image_base + unwind_rva.value();
    auto version_flags = m.read_u8(unwind_addr + 0x0);
    auto prolog_size = m.read_u8(unwind_addr + 0x1);
    auto unwind_code_count = m.read_u8(unwind_addr + 0x2);
    auto frame_info = m.read_u8(unwind_addr + 0x3);
    if (!version_flags.is_ok() || !prolog_size.is_ok() ||
        !unwind_code_count.is_ok() || !frame_info.is_ok()) {
        return false;
    }

    flags = static_cast<u8>(version_flags.value() >> 3);
    count = unwind_code_count.value();
    const u8 frame_reg = static_cast<u8>(frame_info.value() & 0x0F);
    const u8 frame_off = static_cast<u8>(frame_info.value() >> 4);
    const GuestAddr function_begin = image_base + begin_rva.value();
    // A ControlPc outside [BeginAddress, BeginAddress + SizeOfProlog) is past
    // the prolog. That includes a chained parent placed above the cold block
    // that ControlPc is in: Windows applies all of the parent's codes
    // (virtual_unwind_pointers_probe D-below).
    const bool in_prolog = control_pc >= function_begin &&
                           control_pc - function_begin < prolog_size.value();
    const u32 offset_in_function =
        in_prolog ? static_cast<u32>(control_pc - function_begin) : 0;
    if (hop == 0) reported_in_prolog = in_prolog;

    // Microsoft x64 EH: when ControlPc is in an epilog, simulate only the
    // remaining epilog instructions. Replaying the complete prologue unwind
    // from a partially restored RSP deallocates the frame twice. Windows
    // reports no handler and leaves *HandlerData as it was; the establisher
    // frame is the incoming RSP, or with a frame register the RSP at the
    // ret/jmp (probe cases A, B, C).
    u64 terminator_rsp = 0;
    if (hop == 0 && !in_prolog &&
        unwind_epilog64(m, control_pc,
                        {modules, image_base, current_entry, function_begin,
                         image_base + end_rva.value()}, ctx_addr,
                        context_pointers, &terminator_rsp)) {
        if (saved_rip_slot != nullptr) *saved_rip_slot = terminator_rsp;
        if (establisher_frame_addr != 0) {
            (void)m.write_u64(establisher_frame_addr,
                              frame_reg != 0 ? terminator_rsp : establisher_frame);
        }
        if (handler_routine_out != nullptr) *handler_routine_out = 0;
        return true;
    }

    // The frame register holds the frame only once UWOP_SET_FPREG has run:
    // earlier in the prolog it still has the caller's value, and the
    // establisher frame is the incoming RSP (probe case B pc=6). A
    // frame-register info without a SET_FPREG code of its own (a chained
    // block) uses the register.
    bool frame_set = frame_reg != 0;
    if (frame_reg != 0 && in_prolog) {
        for (usize scan = 0; scan < count;) {
            const GuestAddr code_addr = unwind_addr + 0x4 + scan * 2;
            const u8 code_offset = m.read_u8(code_addr).value_or(0);
            const u8 op_byte = m.read_u8(code_addr + 1).value_or(0);
            const u8 op = static_cast<u8>(op_byte & 0x0F);
            const u8 info = static_cast<u8>(op_byte >> 4);
            if (op == UWOP_SET_FPREG) {
                frame_set = code_offset <= offset_in_function;
                break;
            }
            scan += 1;
            if (op == UWOP_ALLOC_LARGE) scan += (info == 0) ? 1 : 2;
            else if (op == UWOP_SAVE_NONVOL || op == UWOP_SAVE_XMM128) scan += 1;
            else if (op == UWOP_SAVE_NONVOL_FAR || op == UWOP_SAVE_XMM128_FAR) scan += 2;
        }
    }
    if (frame_set) {
        establisher_frame = read_context64_gpr(m, ctx_addr, frame_reg) - static_cast<u64>(frame_off) * 16;
    }
    // Learn x64 EH, "Unwind operation code": an offset-taking code is relative
    // to the lowest address of the fixed allocation -- RSP when there is no
    // frame register, otherwise FP - 16 * FrameOffset -- NOT to the running
    // unwind RSP. The two differ in any frame-pointer function that also
    // moved RSP after its prolog (alloca), and the save codes are processed
    // before SET_FPREG because they follow it in the prolog.
    const u64 frame_base = frame_set
        ? read_context64_gpr(m, ctx_addr, frame_reg) - static_cast<u64>(frame_off) * 16
        : rsp;

    usize slot = 0;
    while (slot < count) {
        const GuestAddr code_addr = unwind_addr + 0x4 + slot * 2;
        auto code_offset = m.read_u8(code_addr + 0x0);
        auto op_byte = m.read_u8(code_addr + 0x1);
        if (!code_offset.is_ok() || !op_byte.is_ok()) {
            return false;
        }

        const u8 unwind_op = static_cast<u8>(op_byte.value() & 0x0F);
        const u8 op_info = static_cast<u8>(op_byte.value() >> 4);
        if (in_prolog && code_offset.value() > offset_in_function) {
            slot += 1;
            if (unwind_op == UWOP_ALLOC_LARGE) {
                slot += (op_info == 0) ? 1 : 2;
            } else if (unwind_op == UWOP_SAVE_NONVOL || unwind_op == UWOP_SAVE_XMM128) {
                slot += 1;
            } else if (unwind_op == UWOP_SAVE_NONVOL_FAR ||
                       unwind_op == UWOP_SAVE_XMM128_FAR) {
                slot += 2;
            }
            continue;
        }

        switch (unwind_op) {
            case UWOP_PUSH_NONVOL: {
                auto saved = m.read_u64(rsp);
                if (!saved.is_ok()) {
                    return false;
                }
                write_context64_gpr(m, ctx_addr, op_info, saved.value());
                record_integer_pointer(m, context_pointers, op_info, rsp);
                rsp += 8;
                slot += 1;
                break;
            }
            case UWOP_ALLOC_LARGE: {
                if (op_info == 0) {
                    auto size_slot = m.read_u16(code_addr + 0x2);
                    if (!size_slot.is_ok()) {
                        return false;
                    }
                    rsp += static_cast<u64>(size_slot.value()) * 8;
                    slot += 2;
                } else {
                    auto low = m.read_u16(code_addr + 0x2);
                    auto high = m.read_u16(code_addr + 0x4);
                    if (!low.is_ok() || !high.is_ok()) {
                        return false;
                    }
                    rsp += static_cast<u64>(low.value()) |
                           (static_cast<u64>(high.value()) << 16);
                    slot += 3;
                }
                break;
            }
            case UWOP_ALLOC_SMALL:
                rsp += static_cast<u64>(op_info) * 8 + 8;
                slot += 1;
                break;
            case UWOP_SET_FPREG:
                if (frame_reg != 0) {
                    rsp = read_context64_gpr(m, ctx_addr, frame_reg) - static_cast<u64>(frame_off) * 16;
                    establisher_frame = rsp;
                }
                slot += 1;
                break;
            case UWOP_SAVE_NONVOL: {
                auto frame_offset = m.read_u16(code_addr + 0x2);
                if (!frame_offset.is_ok()) {
                    return false;
                }
                const GuestAddr save_slot =
                    frame_base + static_cast<u64>(frame_offset.value()) * 8;
                auto saved = m.read_u64(save_slot);
                if (!saved.is_ok()) {
                    return false;
                }
                write_context64_gpr(m, ctx_addr, op_info, saved.value());
                record_integer_pointer(m, context_pointers, op_info, save_slot);
                slot += 2;
                break;
            }
            case UWOP_SAVE_NONVOL_FAR: {
                auto low = m.read_u16(code_addr + 0x2);
                auto high = m.read_u16(code_addr + 0x4);
                if (!low.is_ok() || !high.is_ok()) {
                    return false;
                }
                const u64 frame_offset = static_cast<u64>(low.value()) |
                                         (static_cast<u64>(high.value()) << 16);
                auto saved = m.read_u64(frame_base + frame_offset);
                if (!saved.is_ok()) {
                    return false;
                }
                write_context64_gpr(m, ctx_addr, op_info, saved.value());
                record_integer_pointer(m, context_pointers, op_info,
                                       frame_base + frame_offset);
                slot += 3;
                break;
            }
            case UWOP_EPILOG:
                // Learn x64 EH (Win10+): epilog marker; no stack effect.
                slot += 1;
                break;
            case UWOP_SAVE_XMM128:
            case UWOP_SAVE_XMM128_FAR: {
                // Learn x64 EH: all 128 bits of nonvolatile XMM<op_info> were
                // saved at a 16-byte-scaled (short) or unscaled 32-bit (far)
                // offset from the frame base. Restoring them is the point:
                // skipping this left the caller running on whatever XMM6-15
                // the callee had put there.
                u64 offset = 0;
                if (unwind_op == UWOP_SAVE_XMM128) {
                    auto scaled = m.read_u16(code_addr + 0x2);
                    if (!scaled.is_ok()) return false;
                    offset = static_cast<u64>(scaled.value()) * 16;
                } else {
                    auto low = m.read_u16(code_addr + 0x2);
                    auto high = m.read_u16(code_addr + 0x4);
                    if (!low.is_ok() || !high.is_ok()) return false;
                    offset = static_cast<u64>(low.value()) |
                             (static_cast<u64>(high.value()) << 16);
                }
                auto lo = m.read_u64(frame_base + offset);
                auto hi = m.read_u64(frame_base + offset + 8);
                if (!lo.is_ok() || !hi.is_ok()) return false;
                const GuestAddr xmm_slot =
                    ctx_addr + CONTEXT64_XMM0_OFFSET + static_cast<GuestAddr>(op_info) * 16;
                (void)m.write_u64(xmm_slot, lo.value());
                (void)m.write_u64(xmm_slot + 8, hi.value());
                record_floating_pointer(m, context_pointers, op_info,
                                        frame_base + offset);
                slot += (unwind_op == UWOP_SAVE_XMM128) ? 2 : 3;
                break;
            }
            case UWOP_PUSH_MACHFRAME: {
                // Learn x64 EH: RIP at [RSP] (op_info 0) or [RSP+8] after an
                // error code (op_info 1); the interrupted RSP is 24 bytes
                // above RIP. The frame supplies both, so the unwind ends here
                // without popping a return address.
                const u64 frame = rsp + (op_info == 0 ? 0u : 8u);
                if (saved_rip_slot != nullptr) *saved_rip_slot = frame;
                auto frame_rip = m.read_u64(frame);
                auto frame_rsp = m.read_u64(frame + 24);
                if (!frame_rip.is_ok() || !frame_rsp.is_ok()) return false;
                machine_frame = true;
                machine_frame_rip = frame_rip.value();
                rsp = frame_rsp.value();
                slot += 1;
                break;
            }
            default:
                return false;
        }
    }

    if ((flags & UNW_FLAG_CHAININFO) != 0) {
        current_entry = unwind_info_trailer(unwind_addr, count);
        continue;
    }
    break;
    } // chain hops

    u64 caller_rip = machine_frame_rip;
    if (!machine_frame) {
        if (saved_rip_slot != nullptr) *saved_rip_slot = rsp;
        auto popped = m.read_u64(rsp);
        if (!popped.is_ok()) {
            return false;
        }
        caller_rip = popped.value();
        rsp += 8;
    }

    (void)m.write_u64(ctx_addr + CONTEXT64_RSP_OFFSET, rsp);
    (void)m.write_u64(ctx_addr + CONTEXT64_RIP_OFFSET, caller_rip);
    if (establisher_frame_addr != 0) {
        (void)m.write_u64(establisher_frame_addr, establisher_frame);
    }

    // Learn, RtlVirtualUnwind: the handler is returned only when the
    // UNWIND_INFO declares one of the requested HandlerType kinds and
    // ControlPc is past the prolog. *HandlerData is written only alongside a
    // returned handler; otherwise Windows leaves it as the caller set it
    // (probe cases A pc<0x11, A-nhandler).
    const bool report_handler =
        !reported_in_prolog &&
        (flags & handler_type & (UNW_FLAG_EHANDLER | UNW_FLAG_UHANDLER)) != 0;
    if (handler_routine_out != nullptr) *handler_routine_out = 0;
    if (report_handler) {
        const GuestAddr handler_rva_addr = unwind_info_trailer(unwind_addr, count);
        auto handler_rva = m.read_u32(handler_rva_addr);
        if (handler_rva.is_ok() && handler_routine_out != nullptr) {
            *handler_routine_out = image_base + handler_rva.value();
        }
        if (handler_data_addr != 0) {
            (void)m.write_u64(handler_data_addr, handler_rva_addr + 4);
        }
    }

    return true;
}

void write_context64(Marshaler& m, GuestAddr ctx_addr) {
    if (ctx_addr == 0 || !m.has_cpu()) {
        return;
    }
    if (!m.cpu_is_64bit()) {
        // x86 RtlCaptureContext (tools/oracle_probe/thread_context32_probe
        // CAPTURE): ContextFlags 0x10007 -- CONTROL|INTEGER|SEGMENTS -- and
        // the control registers describe the CALLER's frame, through its EBP
        // chain: Eip = [ebp+4], Ebp = [ebp], Esp = ebp + 8. Writing the x64
        // record here instead overran a 0x2CC-byte i386 CONTEXT.
        cpu::CpuState captured = *m.cpu();
        captured.materialize_lazy_flags();
        const u32 ebp = captured.gpr.get32(5);
        const auto saved_ebp = m.memory().read_u32(ebp);
        const auto frame_ret = m.memory().read_u32(ebp + 4);
        if (saved_ebp.is_ok() && frame_ret.is_ok()) {
            captured.rip = frame_ret.value();
            captured.gpr.set32(5, saved_ebp.value());
            captured.gpr.set32(4, ebp + 8);
        }
        // RtlCaptureContext stores the six selectors as WORDs: the upper
        // halves of SegGs/Fs/Es/Ds/Cs/Ss keep what the caller had (measured
        // segs=cccc002b...), where Get/SetThreadContext write DWORDs.
        constexpr u32 kSelectorOffsets[] = {0x8C, 0x90, 0x94, 0x98, 0xBC, 0xC8};
        u16 upper[6] = {};
        for (usize i = 0; i < 6; ++i) {
            upper[i] = m.memory().read_u16(ctx_addr + kSelectorOffsets[i] + 2).value_or(0);
        }
        (void)cpu::store_context32(m.memory(), ctx_addr, captured,
                                   cpu::kContext32Control | cpu::kContext32Integer |
                                       cpu::kContext32Segments);
        for (usize i = 0; i < 6; ++i) {
            (void)m.memory().write_u16(ctx_addr + kSelectorOffsets[i] + 2, upper[i]);
        }
        return;
    }

    // RtlCaptureContext reports its caller: RIP is the return address and RSP
    // the caller's stack pointer after the return.
    cpu::CpuState captured = *m.cpu();
    captured.materialize_lazy_flags();
    if (auto ret_addr = m.read_u64(captured.gpr.rsp); ret_addr.is_ok()) {
        captured.rip = ret_addr.value();
        captured.gpr.rsp += 8;
    }
    // Measured (thread_context_probe CAPTURE): ContextFlags 0x10000F --
    // CONTROL|INTEGER|SEGMENTS|FLOATING_POINT, no debug registers.
    (void)cpu::store_context64(m.memory(), ctx_addr, captured,
                               CONTEXT_FULL | CONTEXT_SEGMENTS);
}

bool capture_context64_to(Marshaler& m, GuestAddr ctx_addr,
                          const cpu::CpuState& source) {
    if (ctx_addr == 0) return false;
    const auto flags = m.read_u32(ctx_addr + 0x30);
    if (!flags.is_ok()) return false;
    return cpu::store_context64(m.memory(), ctx_addr, source, flags.value()) ==
           cpu::Context64Status::Ok;
}

bool restore_context64_to(Marshaler& m, GuestAddr ctx_addr,
                          cpu::CpuState& target) {
    if (ctx_addr == 0) {
        return false;
    }
    return cpu::load_context64(m.memory(), ctx_addr, target,
                               /*restoring_current_thread=*/&target == m.cpu()) ==
           cpu::Context64Status::Ok;
}

bool restore_context64(Marshaler& m, GuestAddr ctx_addr) {
    auto* cpu = m.cpu();
    return cpu != nullptr && restore_context64_to(m, ctx_addr, *cpu);
}

} // namespace vitreo::winapi::ntdll
