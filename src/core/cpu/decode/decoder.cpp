// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#include "decoder.hpp"
#include "modrm.hpp"
#include "opcodes/decode_ops.hpp"

namespace vitreo::cpu {

namespace {
// One instruction, not one stream: a block reader is reused at successive IPs.
// Intel SDM Vol.3A Event13 specifies #GP(0) for >15 bytes. The Windows oracle
// additionally confirms no byte16 fetch, including incomplete immediates.
class InstructionByteReader final : public ByteReader {
public:
    explicit InstructionByteReader(ByteReader& source) noexcept
        : m_source(source) {}
    bool read_u8(u8& out) noexcept override {
        if (m_remaining == 0) {
            too_long = true;
            return false;
        }
        if (!m_source.read_u8(out)) return false;
        --m_remaining;
        return true;
    }
    usize position() const noexcept override { return m_source.position(); }
    bool too_long{false};
private:
    ByteReader& m_source;
    usize m_remaining{kMaxInstructionLength};
};

// Phase 1: legacy and REX prefixes. Leaves the first non-prefix byte (the
// opcode, or a VEX/EVEX escape) in `byte`.
DecodeError read_prefixes(
    ByteReader& reader,
    DecodeMode mode,
    Prefixes& prefix,
    u8& byte
) noexcept {
    while (true) {
        if (!reader.read_u8(byte)) {
            return DecodeError::UnexpectedEnd;
        }

        // Check for legacy prefixes.
        //
        // 64-bit mode ignores the CS, DS, ES and SS overrides (Intel SDM Vol.
        // 2 2.1.1, Vol. 1 3.4.4.1): they are null prefixes, and one that
        // follows an FS or GS override does not cancel it -- `65 3E` and `3E
        // 65` both address through GS (measured on x86 silicon, Windows 11).
        // In the other modes the last override wins.
        //
        // A REX prefix counts only when it immediately precedes the opcode
        // (Intel SDM Vol. 2 2.2.1): a legacy prefix after it makes it void.
        const bool legacy_segment = mode != DecodeMode::Mode64;
        bool is_legacy = true;
        switch (byte) {
            case 0xF0: prefix.lock = true; break;
            case 0xF2: prefix.repne = true; break;
            case 0xF3: prefix.rep = true; break;
            case 0x66: prefix.operand_size = true; break;
            case 0x67: prefix.address_size = true; break;
            case 0x26: if (legacy_segment) prefix.segment = SegReg::ES; break;
            case 0x2E: if (legacy_segment) prefix.segment = SegReg::CS; break;
            case 0x36: if (legacy_segment) prefix.segment = SegReg::SS; break;
            case 0x3E: if (legacy_segment) prefix.segment = SegReg::DS; break;
            case 0x64: prefix.segment = SegReg::FS; break;
            case 0x65: prefix.segment = SegReg::GS; break;
            default: is_legacy = false; break;
        }
        if (is_legacy) {
            prefix.rex = 0;
            continue;
        }

        // Check for REX prefix (64-bit mode only, 0x40-0x4F)
        if (mode == DecodeMode::Mode64 && (byte & 0xF0) == 0x40) {
            prefix.rex = byte;
            continue;
        }

        // Not a prefix, this is the opcode (or VEX)
        break;
    }
    return DecodeError::Success;
}

// EVEX (Intel SDM Vol. 2, 2.6): 62 P0 P1 P2 <opcode> <modrm> ...
//
// The escape byte is shared with BOUND, and disambiguated the same way
// C4/C5 are disambiguated from LES/LDS: BOUND requires a memory operand,
// so the mod==11 encodings are free for the prefix. In 64-bit mode BOUND
// does not exist and 62 is always EVEX.
//
// Vitreo advertises no EVEX-encoded ISA -- AVX-512, AVX10, APX and AMX
// are all hidden -- so every one of these raises #UD, which is what a
// processor without those features does. Decoding it anyway buys two
// things a bare "invalid opcode" does not:
//
//   * the #UD is diagnosable. "An EVEX instruction we do not implement"
//     and "corrupt bytes" are the same event to a decode failure, and
//     they call for opposite responses.
//   * the LENGTH is right. Without this, only the escape byte is
//     consumed and the instruction reports as one byte long.
DecodeError decode_bound_or_evex(
    ByteReader& reader,
    DecodeMode mode,
    Prefixes& prefix,
    DecodedInstruction& out,
    u8 op_size,
    usize start_pos
) noexcept {
    u8 p0;
    if (!reader.read_u8(p0)) return DecodeError::UnexpectedEnd;
    const bool evex_candidate =
        (mode == DecodeMode::Mode64) || ((p0 & 0xC0) == 0xC0);
    if (evex_candidate) {
        return decode::decode_evex(reader, mode, prefix, out, p0,
                                   start_pos);
    }
    // BOUND r, m -- 16/32-bit only, memory operand required.
    Operand rm;
    u8 reg_field;
    Prefixes tmp = prefix;
    if (decode_modrm(reader, mode, tmp, false, p0, rm, reg_field) < 0) {
        return DecodeError::InvalidModRM;
    }
    if (is_register_operand(rm.type)) {
        return DecodeError::InvalidOpcode;
    }
    const bool word = (op_size == 2);
    rm.type = word ? OperandType::Mem32 : OperandType::Mem64;
    out.opcode = word ? Opcode::BOUND_R16_M32 : Opcode::BOUND_R32_M64;
    out.add_operand(Operand::make_reg(
        word ? OperandType::Reg16 : OperandType::Reg32, reg_field));
    out.add_operand(rm);
    out.length = static_cast<u8>(reader.position() - start_pos);
    return DecodeError::Success;
}

// LES (C4) / LDS (C5) -- 32-bit far-pointer load
DecodeError decode_les_lds(
    ByteReader& reader,
    DecodeMode mode,
    Prefixes& prefix,
    DecodedInstruction& out,
    u8 op_size,
    usize start_pos,
    u8 byte,
    u8 b1
) noexcept {
    Operand rm;
    u8 reg_field;
    Prefixes tmp = prefix;
    if (decode_modrm(reader, mode, tmp, false, b1, rm, reg_field) < 0) {
        return DecodeError::InvalidModRM;
    }
    if (is_register_operand(rm.type)) {
        return DecodeError::InvalidOpcode;
    }
    const bool word = (op_size == 2);
    rm.type = word ? OperandType::Mem32 : OperandType::MemUnknown;
    out.opcode = (byte == 0xC4)
        ? (word ? Opcode::LES_R16_M32 : Opcode::LES_R32_M48)
        : (word ? Opcode::LDS_R16_M32 : Opcode::LDS_R32_M48);
    out.add_operand(Operand::make_reg(
        word ? OperandType::Reg16 : OperandType::Reg32, reg_field));
    out.add_operand(rm);
    out.length = static_cast<u8>(reader.position() - start_pos);
    return DecodeError::Success;
}

// The VEX payload after C5 (one byte, already read as `b1`) or C4 (two
// bytes), then the opcode byte that follows it, left in `byte`.
DecodeError read_vex_payload(
    ByteReader& reader,
    DecodeMode mode,
    Prefixes& prefix,
    u8& byte,
    u8 b1,
    u8& vex_map
) noexcept {
    if (byte == 0xC5) {
        // C5 [R̅ vvvv L pp]
        prefix.rex = static_cast<u8>(0x40 | (((b1 & 0x80) == 0) ? 0x04 : 0));
        prefix.vex_vvvv = static_cast<u8>((~b1 >> 3) & 0x0F);
        prefix.vex_l = (b1 & 0x04) != 0;
        const u8 pp = b1 & 0x03;
        if (pp == 1) prefix.operand_size = true;
        else if (pp == 2) prefix.rep = true;
        else if (pp == 3) prefix.repne = true;
        vex_map = 1;
    } else {
        // C4 [R̅ X̅ B̅ mmmmm] [W vvvv L pp]
        u8 b2;
        if (!reader.read_u8(b2)) {
            return DecodeError::UnexpectedEnd;
        }
        u8 rex = 0x40;
        if ((b1 & 0x80) == 0) rex |= 0x04;  // R
        if ((b1 & 0x40) == 0) rex |= 0x02;  // X
        if ((b1 & 0x20) == 0) rex |= 0x01;  // B
        if (b2 & 0x80) rex |= 0x08;         // W
        prefix.rex = rex;
        prefix.vex_vvvv = static_cast<u8>((~b2 >> 3) & 0x0F);
        prefix.vex_l = (b2 & 0x04) != 0;
        const u8 pp = b2 & 0x03;
        if (pp == 1) prefix.operand_size = true;
        else if (pp == 2) prefix.rep = true;
        else if (pp == 3) prefix.repne = true;
        vex_map = b1 & 0x1F;
        if (vex_map < 1 || vex_map > 3) {
            return DecodeError::InvalidOpcode;
        }
        // VEX.W outside long mode.
        //
        // In map 1 (the 0F map) VEX.W is never an element-size selector:
        // it is either ignored or, on the instructions that take a GPR
        // operand (VMOVD/VMOVQ, VCVTSI2SS/SD, VCVTSS2SI/VCVTSD2SI), an
        // operand-size promotion exactly like REX.W -- and like REX.W it
        // does not exist outside 64-bit mode (Intel SDM Vol. 2A §2.3.5.1).
        // Honouring it made `C4 E1 F9 6E C1` decode as `MOVQ xmm, r64` in
        // a 32-bit block, an encoding no 32-bit guest can execute.
        //
        // Maps 2 and 3 are deliberately untouched: there W selects ELEMENT
        // size on the gathers (0F38 90-93) and the whole FMA family
        // (0F38 96-BF), which are valid in 32-bit mode, so clearing it
        // would silently turn every double-precision FMA into a
        // single-precision one. The GPR instructions in those maps (the
        // BMI1/BMI2 families, and RORX in map 3) gate on mode at their own
        // decode sites instead.
        if (mode != DecodeMode::Mode64 && vex_map == 1) {
            prefix.rex = static_cast<u8>(prefix.rex & ~0x08u);
        }
    }
    if (!reader.read_u8(byte)) {
        return DecodeError::UnexpectedEnd;
    }
    return DecodeError::Success;
}

// Which opcode map the instruction is in, after the escape bytes.
struct OpcodeMap {
    bool is_two_byte = false;
    bool is_three_byte_38 = false;
    bool is_three_byte_3a = false;
};

// Phase 2a: escape bytes. Leaves the opcode byte proper in `byte`.
DecodeError read_opcode_escape(
    ByteReader& reader,
    bool is_vex,
    u8 vex_map,
    u8& byte,
    OpcodeMap& map
) noexcept {
    if (is_vex) {
        if (vex_map == 2) map.is_three_byte_38 = true;
        else if (vex_map == 3) map.is_three_byte_3a = true;
        else map.is_two_byte = true;
    } else if (byte == 0x0F) {
        map.is_two_byte = true;
        if (!reader.read_u8(byte)) {
            return DecodeError::UnexpectedEnd;
        }
        // Check for three-byte escape: 0F 38 XX or 0F 3A XX
        if (byte == 0x38) {
            map.is_two_byte = false;
            map.is_three_byte_38 = true;
            if (!reader.read_u8(byte)) {
                return DecodeError::UnexpectedEnd;
            }
        } else if (byte == 0x3A) {
            map.is_two_byte = false;
            map.is_three_byte_3a = true;
            if (!reader.read_u8(byte)) {
                return DecodeError::UnexpectedEnd;
            }
        }
    }
    return DecodeError::Success;
}

// A VEX-prefixed instruction in any map is decoded by first running the
// LEGACY decoder for that map, and nothing in that path checks the opcode
// has a VEX encoding at all. Every real VEX instruction reached this way
// names an XMM/YMM or 128/256-bit memory operand, so the vector operand is
// the legality test -- see the fuller comment on the two-byte branch below.
//
// In maps 2 and 3 the legacy-only strays are the GPR instructions that
// share those maps with SSSE3/SSE4: MOVBE and CRC32. `C4 E2 7D F1 03`
// decoded as `MOVBE m16, r16`. They are rejected here rather than falling
// through to decode_vex_38/3a, which own the genuine VEX GPR families
// (BMI1/BMI2, RORX) and are reached only when the legacy decoder declines
// -- no opcode is claimed by both.
bool vex_shape_is_legal(const DecodedInstruction& out) noexcept {
    for (u8 i = 0; i < out.operand_count; ++i) {
        const OperandType t = out.operands[i].type;
        if (t == OperandType::Reg128 || t == OperandType::Mem128 ||
            t == OperandType::Mem256) {
            return true;
        }
    }
    return false;
}

// Shared legality for a VEX-prefixed legacy opcode in maps 2 and 3.
// The vector-operand shape test is the same as map 1's. The two opcode
// predicates were only consulted on the map-1 path before, so
// `VINSERTPS`/`VPEXTRB`/`VAESENC`/`VPCLMULQDQ`/`VPCMPISTRI` with VEX.L=1
// decoded here and faulted only when executed (the ISA matrix counted
// each as a missing 256-bit lowering), and a VEX prefix on the SHA
// opcodes -- which have no VEX form at all -- decoded and RAN. Both
// measured on silicon: tools/oracle_probe/vex_scalar_round_probe.c.
bool vex_legacy_map23_is_legal(const DecodedInstruction& out,
                               const Prefixes& prefix) noexcept {
    if (!vex_shape_is_legal(out)) return false;
    if (opcode_has_no_vex_form(out.opcode)) return false;
    if (prefix.vex_l && vex_l_is_reserved(out.opcode)) return false;
    // VAESIMC / VAESKEYGENASSIST are unary; Intel SDM Vol. 2A §2.3.6 and both
    // instructions' exception lists: "#UD If VEX.vvvv != 1111B".
    // prefix.vex_vvvv holds the un-complemented register, so 0 is 1111b.
    if (prefix.vex_vvvv != 0 &&
        (out.opcode == Opcode::AESIMC_XMM_XMMM128 ||
         out.opcode == Opcode::AESKEYGENASSIST_XMM_XMMM128_IMM8)) {
        return false;
    }
    return true;
}

// 0F 38 map, legacy first, then the VEX-only forms.
DecodeError decode_map_38(decode::DecodeContext& ctx) noexcept {
    const DecodedInstruction& out = ctx.out;
    const Prefixes& prefix = ctx.prefix;
    DecodeError result = decode::decode_three_byte_38(ctx);
    if (result == DecodeError::Success && prefix.vex &&
        !vex_legacy_map23_is_legal(out, prefix)) {
        return DecodeError::InvalidOpcode;
    }
    if (result == DecodeError::InvalidOpcode && prefix.vex) {
        result = decode::decode_vex_38(ctx);
    }
    return result;
}

// 0F 3A map, legacy first, then the VEX-only forms.
DecodeError decode_map_3a(decode::DecodeContext& ctx) noexcept {
    const DecodedInstruction& out = ctx.out;
    const Prefixes& prefix = ctx.prefix;
    DecodeError result = decode::decode_three_byte_3a(ctx);
    if (result == DecodeError::Success && prefix.vex &&
        !vex_legacy_map23_is_legal(out, prefix)) {
        return DecodeError::InvalidOpcode;
    }
    if (result == DecodeError::InvalidOpcode && prefix.vex) {
        result = decode::decode_vex_3a(ctx);
    }
    return result;
}

// VEX map 1 is the SSE/AVX map, and a VEX-prefixed instruction is
// decoded here by running the LEGACY two-byte decoder. Nothing in
// that path checks that the opcode has a VEX encoding at all, so
// `C4 E1 F8 B6 C1` came back as `MOVZX r64, r/m8` -- an encoding
// that is #UD on hardware (Intel SDM Vol. 2A §2.3). MOVSX and
// LFS/LGS/LSS decoded the same way. A guest executing garbage then
// gets a silent wrong execution instead of a fault.
//
// Every instruction that genuinely has a VEX map-1 encoding names
// an XMM/YMM register or a 128/256-bit memory operand -- including
// the ones that also take a GPR (VMOVD/VMOVQ, VCVTSI2SS/SD,
// VCVTSS2SI, VPMOVMSKB, VPEXTRW), which all keep their vector
// operand. So the vector operand IS the legality test, and it needs
// no second hand-written opcode list to fall out of date.
//
// The exceptions have no vector operand by construction:
// VZEROUPPER/VZEROALL take none; VLDMXCSR/VSTMXCSR take a 32-bit
// memory operand; and the scalar convert-to-GPR forms
// (VCVTSS2SI/VCVTSD2SI and their truncating twins) are
// `r32/r64, xmm/m32` -- so their MEMORY form names a GPR and a
// 32/64-bit memory operand and nothing vector at all.
//
// This list is bounded and self-guarding, unlike the coverage
// allowlists this program is removing: if a form is missing from
// it the decoder REJECTS a legal encoding, and
// VexAliasRouting.EveryAdvertisedVexSseFormReachesTheAvxBridge --
// which is driven from CPUID -- fails immediately. It is what
// caught the convert family here. MMX is deliberately NOT
// accepted: there is no VEX encoding of an MMX instruction.
DecodeError vex_map1_encoding_status(const DecodedInstruction& out,
                                     const Prefixes& prefix) noexcept {
    bool has_vector_operand = false;
    bool has_mmx_operand = false;
    for (u8 i = 0; i < out.operand_count; ++i) {
        const OperandType t = out.operands[i].type;
        if (t == OperandType::Reg128 || t == OperandType::Mem128 ||
            t == OperandType::Mem256) {
            has_vector_operand = true;
        } else if (t == OperandType::RegMM) {
            has_mmx_operand = true;
        }
    }
    // No MMX instruction has a VEX encoding -- the VEX prefix was
    // introduced alongside the decision to leave MMX behind, and the
    // SDM lists no VEX form for any of them. Vitreo decoded
    // `C4 E1 78 2D C1` as `CVTPS2PI mm, xmm/m64`, and the whole
    // MMX half of SSSE3 (PSHUFB mm, PHADDW mm, …) the same way.
    //
    // This is checked separately from the vector-operand test above
    // because the MMX conversions name an XMM register TOO, so they
    // satisfy that test while still having no VEX encoding.
    if (has_mmx_operand) {
        return DecodeError::InvalidOpcode;
    }
    const bool operand_free_vex =
        out.opcode == Opcode::VZEROUPPER ||
        out.opcode == Opcode::VZEROALL ||
        out.opcode == Opcode::LDMXCSR_M32 ||
        out.opcode == Opcode::STMXCSR_M32 ||
        out.opcode == Opcode::CVTSS2SI_R32_XMMM32 ||
        out.opcode == Opcode::CVTSS2SI_R64_XMMM32 ||
        out.opcode == Opcode::CVTSD2SI_R32_XMMM64 ||
        out.opcode == Opcode::CVTSD2SI_R64_XMMM64 ||
        out.opcode == Opcode::CVTTSS2SI_R32_XMMM32 ||
        out.opcode == Opcode::CVTTSS2SI_R64_XMMM32 ||
        out.opcode == Opcode::CVTTSD2SI_R32_XMMM64 ||
        out.opcode == Opcode::CVTTSD2SI_R64_XMMM64;
    if (!has_vector_operand && !operand_free_vex) {
        return DecodeError::InvalidOpcode;
    }
    // VEX.L=1 on a scalar or otherwise 128-bit-only instruction is
    // reserved and #UDs on hardware (Intel SDM Vol. 2A §2.3.6.1).
    // Vitreo decoded it, the AVX bridge raised #UD at EXECUTION, and
    // the ISA matrix therefore counted every one as a missing 256-bit
    // lowering -- 212 mnemonics' worth of phantom work. The fault
    // belongs at decode.
    if (prefix.vex_l && vex_l_is_reserved(out.opcode)) {
        return DecodeError::InvalidOpcode;
    }
    // Intel SDM Vol. 2 MOVAPS/MOVAPD/MOVUPS/MOVUPD/MOVDQA/MOVDQU,
    // "Other Exceptions": "#UD If VEX.vvvv != 1111B" (prefix.vex_vvvv
    // is un-complemented, so 0 is 1111b). Vitreo decoded the field and
    // ignored it, so `C4 E1 68 28 03` ran as VMOVAPS.
    const bool unary_vex_move =
        out.opcode == Opcode::MOVAPS_XMM_XMMM128 ||
        out.opcode == Opcode::MOVAPS_XMMM128_XMM ||
        out.opcode == Opcode::MOVAPD_XMM_XMMM128 ||
        out.opcode == Opcode::MOVAPD_XMMM128_XMM ||
        out.opcode == Opcode::MOVUPS_XMM_XMMM128 ||
        out.opcode == Opcode::MOVUPS_XMMM128_XMM ||
        out.opcode == Opcode::MOVUPD_XMM_XMMM128 ||
        out.opcode == Opcode::MOVUPD_XMMM128_XMM ||
        out.opcode == Opcode::MOVDQA_XMM_XMMM128 ||
        out.opcode == Opcode::MOVDQA_XMMM128_XMM ||
        out.opcode == Opcode::MOVDQU_XMM_XMMM128 ||
        out.opcode == Opcode::MOVDQU_XMMM128_XMM;
    if (unary_vex_move && prefix.vex_vvvv != 0) {
        return DecodeError::InvalidOpcode;
    }
    // VEX.pp is part of the opcode. 0F 28/29 are defined only as
    // VEX.0F (VMOVAPS) and VEX.66.0F (VMOVAPD); there is no
    // VEX.F3.0F or VEX.F2.0F 28/29 (SDM Vol. 2 MOVAPS/MOVAPD opcode
    // tables, Appendix A Table A-3), so those encodings are #UD. The
    // legacy decoder folds an F3/F2 into MOVAPS, which a VEX
    // encoding must not inherit.
    if ((prefix.rep || prefix.repne) &&
        (out.opcode == Opcode::MOVAPS_XMM_XMMM128 ||
         out.opcode == Opcode::MOVAPS_XMMM128_XMM ||
         out.opcode == Opcode::MOVAPD_XMM_XMMM128 ||
         out.opcode == Opcode::MOVAPD_XMMM128_XMM)) {
        return DecodeError::InvalidOpcode;
    }
    return DecodeError::Success;
}

// 0F map (legacy two-byte, or VEX map 1).
DecodeError decode_map_0f(decode::DecodeContext& ctx) noexcept {
    const DecodedInstruction& out = ctx.out;
    const Prefixes& prefix = ctx.prefix;
    DecodeError result = decode::decode_two_byte(ctx);
    if (result == DecodeError::Success && prefix.vex) {
        return vex_map1_encoding_status(out, prefix);
    }
    return result;
}

// INC r32 (40-47) / DEC r32 (48-4F) -- 32-bit mode only
// (In 64-bit mode these bytes are REX prefixes, consumed above)
DecodeError decode_inc_dec_reg(DecodedInstruction& out, u8 byte,
                               u8 op_size) noexcept {
    u8 reg = byte & 0x07;
    if (byte <= 0x47) {
        // INC r32
        if (op_size == 2) {
            out.opcode = Opcode::INC_RM16;
            out.add_operand(Operand::make_reg(OperandType::Reg16, reg));
        } else {
            out.opcode = Opcode::INC_RM32;
            out.add_operand(Operand::make_reg(OperandType::Reg32, reg));
        }
    } else {
        // DEC r32
        if (op_size == 2) {
            out.opcode = Opcode::DEC_RM16;
            out.add_operand(Operand::make_reg(OperandType::Reg16, reg));
        } else {
            out.opcode = Opcode::DEC_RM32;
            out.add_operand(Operand::make_reg(OperandType::Reg32, reg));
        }
    }
    return DecodeError::Success;
}

// PUSHA/PUSHAD (60), POPA/POPAD (61) -- Intel SDM Vol. 2 PUSHA/POPA:
// "64-bit Mode: Invalid". Decoding them in long mode let the
// interpreter execute a 32-bit PUSHAD/POPAD against a 64-bit stack,
// silently writing eight 4-byte slots and truncating seven registers
// on the way back, where the guest should have taken #UD
// (STATUS_ILLEGAL_INSTRUCTION). x64 code that probes for #UD relies on
// the fault.
DecodeError decode_pusha_popa(DecodedInstruction& out, DecodeMode mode,
                              u8 byte) noexcept {
    if (mode == DecodeMode::Mode64) {
        return DecodeError::InvalidOpcode;
    } else {
        out.opcode = (byte == 0x60) ? Opcode::PUSHA : Opcode::POPA;
        return DecodeError::Success;
    }
}

// RETF imm16 (CA iw) -- Intel SDM Vol. 2 RET
DecodeError decode_retf_imm16(ByteReader& reader,
                              DecodedInstruction& out) noexcept {
    u16 imm;
    if (!reader.read_u16(imm)) {
        return DecodeError::UnexpectedEnd;
    }
    out.opcode = Opcode::RET_FAR_IMM16;
    out.add_operand(Operand::make_imm(OperandType::Imm16, imm));
    return DecodeError::Success;
}

// IRET/IRETD/IRETQ (CF) -- Intel SDM Vol. 2. Operand size selects the
// stack slot; 64-bit mode is IRETQ (user-mode same-privilege).
DecodeError decode_iret(DecodedInstruction& out, DecodeMode mode,
                        const Prefixes& prefix) noexcept {
    if (mode == DecodeMode::Mode64) {
        out.opcode = Opcode::IRETQ;
    } else if (prefix.operand_size) {
        out.opcode = Opcode::IRET;
    } else {
        out.opcode = Opcode::IRETD;
    }
    return DecodeError::Success;
}

// Far JMP (EA cd/cp) / far CALL (9A cd/cp) -- Intel SDM Vol. 2 JMP/CALL.
// ptr16:16 (66H) or ptr16:32. #UD in 64-bit mode.
DecodeError decode_far_jmp_call(ByteReader& reader, DecodedInstruction& out,
                                DecodeMode mode, u8 byte,
                                u8 op_size) noexcept {
    if (mode == DecodeMode::Mode64) {
        return DecodeError::InvalidOpcode;
    } else if (op_size == 2) {
        u16 offset, selector;
        if (!reader.read_u16(offset) || !reader.read_u16(selector)) {
            return DecodeError::UnexpectedEnd;
        }
        out.opcode = (byte == 0xEA) ? Opcode::JMP_PTR16_16
                                    : Opcode::CALL_PTR16_16;
        out.add_operand(Operand::make_imm(OperandType::Imm16, offset));
        out.add_operand(Operand::make_imm(OperandType::Imm16, selector));
        return DecodeError::Success;
    } else {
        u32 offset;
        u16 selector;
        if (!reader.read_u32(offset) || !reader.read_u16(selector)) {
            return DecodeError::UnexpectedEnd;
        }
        out.opcode = (byte == 0xEA) ? Opcode::JMP_PTR16_32
                                    : Opcode::CALL_PTR16_32;
        out.add_operand(Operand::make_imm(OperandType::Imm32, offset));
        out.add_operand(Operand::make_imm(OperandType::Imm16, selector));
        return DecodeError::Success;
    }
}

// SALC / SETALC: D6. Undocumented, valid in 16/32-bit modes only,
// #UD in 64-bit mode. AL = CF ? 0xFF : 0x00, no flags affected.
DecodeError decode_salc(DecodedInstruction& out, DecodeMode mode) noexcept {
    if (mode == DecodeMode::Mode64) {
        return DecodeError::InvalidOpcode;
    } else {
        out.opcode = Opcode::SALC;
        return DecodeError::Success;
    }
}

// XLAT: AL := byte at DS:[(E/R)BX + unsigned AL].
DecodeError decode_xlat(DecodedInstruction& out,
                        const Prefixes& prefix) noexcept {
    if (prefix.lock) {
        return DecodeError::InvalidPrefix;
    } else {
        out.opcode = Opcode::XLAT;
        return DecodeError::Success;
    }
}

// Decimal adjusts / ASCII adjusts -- #UD in 64-bit (Intel SDM Vol. 2)
DecodeError decode_decimal_adjust(DecodedInstruction& out, DecodeMode mode,
                                  u8 byte) noexcept {
    if (mode == DecodeMode::Mode64) {
        return DecodeError::InvalidOpcode;
    } else {
        if (byte == 0x27) out.opcode = Opcode::DAA;
        else if (byte == 0x2F) out.opcode = Opcode::DAS;
        else if (byte == 0x37) out.opcode = Opcode::AAA;
        else out.opcode = Opcode::AAS;
        return DecodeError::Success;
    }
}

// AAM (D4 ib) / AAD (D5 ib) -- #UD in 64-bit (Intel SDM Vol. 2)
DecodeError decode_aam_aad(ByteReader& reader, DecodedInstruction& out,
                           DecodeMode mode, u8 byte) noexcept {
    if (mode == DecodeMode::Mode64) {
        return DecodeError::InvalidOpcode;
    } else {
        u8 imm;
        if (!reader.read_u8(imm)) return DecodeError::UnexpectedEnd;
        out.opcode = (byte == 0xD4) ? Opcode::AAM : Opcode::AAD;
        out.add_operand(Operand::make_imm(OperandType::Imm8, imm));
        return DecodeError::Success;
    }
}

// One-byte opcode map: dispatch to per-category handlers based on the
// opcode byte. An unmatched byte stays InvalidOpcode.
DecodeError decode_one_byte(decode::DecodeContext& ctx, u8 op_size) noexcept {
    ByteReader& reader = ctx.reader;
    const DecodeMode mode = ctx.mode;
    const Prefixes& prefix = ctx.prefix;
    DecodedInstruction& out = ctx.out;
    const u8 byte = ctx.opcode_byte;
    DecodeError result = DecodeError::InvalidOpcode;

    // MOV opcodes: 88-8B, B0-BF, A0-A3, C6, C7
    // Plus 8C (MOV r/m16, Sreg) and 8E (MOV Sreg, r/m16)
    if ((byte >= 0x88 && byte <= 0x8B) || byte == 0x8C || byte == 0x8E ||
        (byte >= 0xB0 && byte <= 0xBF) ||
        (byte >= 0xA0 && byte <= 0xA3) || byte == 0xC6 || byte == 0xC7) {
        result = decode::decode_mov(ctx);
    }
    // ADD opcodes: 00-05
    else if (byte >= 0x00 && byte <= 0x05) {
        result = decode::decode_add(ctx);
    }
    // OR opcodes: 08-0D
    else if (byte >= 0x08 && byte <= 0x0D) {
        result = decode::decode_or(ctx);
    }
    // AND opcodes: 20-25
    else if (byte >= 0x20 && byte <= 0x25) {
        result = decode::decode_and(ctx);
    }
    // SUB opcodes: 28-2D
    else if (byte >= 0x28 && byte <= 0x2D) {
        result = decode::decode_sub(ctx);
    }
    // XOR opcodes: 30-35
    else if (byte >= 0x30 && byte <= 0x35) {
        result = decode::decode_xor(ctx);
    }
    // CMP opcodes: 38-3D
    else if (byte >= 0x38 && byte <= 0x3D) {
        result = decode::decode_cmp(ctx);
    }
    // Group 1 opcodes: 80-83 (ADD/OR/ADC/SBB/AND/SUB/XOR/CMP r/m, imm)
    else if (byte >= 0x80 && byte <= 0x83) {
        result = decode::decode_group1(ctx);
    }
    // TEST opcodes: 84, 85, A8, A9
    else if (byte == 0x84 || byte == 0x85 || byte == 0xA8 || byte == 0xA9) {
        result = decode::decode_test(ctx);
    }
    // INC r32 (40-47) / DEC r32 (48-4F) -- 32-bit mode only
    else if (byte >= 0x40 && byte <= 0x4F) {
        result = decode_inc_dec_reg(out, byte, op_size);
    }
    // PUSH opcodes: segment registers, 50-57, 68, 6A
    else if (byte == 0x06 || byte == 0x0E || byte == 0x16 || byte == 0x1E ||
             (byte >= 0x50 && byte <= 0x57) || byte == 0x68 || byte == 0x6A) {
        result = decode::decode_push(ctx);
    }
    // PUSHA/PUSHAD (60), POPA/POPAD (61) -- invalid in 64-bit mode
    else if (byte == 0x60 || byte == 0x61) {
        result = decode_pusha_popa(out, mode, byte);
    }
    // POP opcodes: segment registers and 58-5F
    else if (byte == 0x07 || byte == 0x17 || byte == 0x1F ||
             (byte >= 0x58 && byte <= 0x5F)) {
        result = decode::decode_pop(ctx);
    }
    // JMP opcodes: E9, EB
    else if (byte == 0xE9 || byte == 0xEB) {
        result = decode::decode_jmp(ctx);
    }
    // Jcc rel8 opcodes: 70-7F
    else if (byte >= 0x70 && byte <= 0x7F) {
        result = decode::decode_jcc_rel8(ctx);
    }
    // LOOP/JCXZ family: E0-E3
    else if (byte >= 0xE0 && byte <= 0xE3) {
        result = decode::decode_loop_jcxz(ctx);
    }
    // CALL/RET opcodes: C2, C3, E8
    else if (byte == 0xC2 || byte == 0xC3 || byte == 0xE8) {
        result = decode::decode_call_ret(ctx);
    }
    // ENTER: C8
    else if (byte == 0xC8) {
        result = decode::decode_enter(ctx);
    }
    // LEAVE: C9
    else if (byte == 0xC9) {
        result = decode::decode_leave(ctx);
    }
    // RETF (CB) / RETF imm16 (CA iw) -- Intel SDM Vol. 2 RET
    else if (byte == 0xCB) {
        out.opcode = Opcode::RET_FAR;
        result = DecodeError::Success;
    }
    else if (byte == 0xCA) {
        result = decode_retf_imm16(reader, out);
    }
    // IRET/IRETD/IRETQ (CF)
    else if (byte == 0xCF) {
        result = decode_iret(out, mode, prefix);
    }
    // Far JMP (EA cd/cp) / far CALL (9A cd/cp)
    else if (byte == 0xEA || byte == 0x9A) {
        result = decode_far_jmp_call(reader, out, mode, byte, op_size);
    }
    // LEA opcode: 8D
    else if (byte == 0x8D) {
        result = decode::decode_lea(ctx);
    }
    // INT opcodes: CC, CD, CE (INTO)
    else if (byte == 0xCC || byte == 0xCD || byte == 0xCE) {
        result = decode::decode_int(ctx);
    }
    // NOP/XCHG: 90-97
    else if (byte >= 0x90 && byte <= 0x97) {
        result = decode::decode_nop_xchg(ctx);
    }
    // PUSHFD: 9C
    else if (byte == 0x9C) {
        out.opcode = Opcode::PUSHF;
        result = DecodeError::Success;
    }
    // POPFD: 9D
    else if (byte == 0x9D) {
        out.opcode = Opcode::POPF;
        result = DecodeError::Success;
    }
    // HLT: F4
    else if (byte == 0xF4) {
        out.opcode = Opcode::HLT;
        result = DecodeError::Success;
    }
    // INT1 / ICEBP: F1. Undocumented by Intel as a mnemonic but
    // architecturally present on every implementation, and the encoding
    // debuggers and anti-debug code actually use. It raises #DB directly,
    // unlike INT 01 (CD 01) which goes through the IDT gate.
    else if (byte == 0xF1) {
        out.opcode = Opcode::INT_1;
        result = DecodeError::Success;
    }
    // SALC / SETALC: D6
    else if (byte == 0xD6) {
        result = decode_salc(out, mode);
    }
    // Group 3: F6, F7 (TEST/NOT/NEG/MUL/IMUL/DIV/IDIV r/m)
    else if (byte == 0xF6 || byte == 0xF7) {
        result = decode::decode_group3(ctx);
    }
    // POP r/m: 8F /0
    else if (byte == 0x8F) {
        result = decode::decode_pop_rm(ctx);
    }
    // Group 5: FF (INC/DEC/CALL/JMP/PUSH r/m)
    else if (byte == 0xFF) {
        result = decode::decode_group5(ctx);
    }
    // Shift/Rotate Group 2: C0, C1, D0, D1, D2, D3
    else if (byte == 0xC0 || byte == 0xC1 || byte == 0xD0 ||
             byte == 0xD1 || byte == 0xD2 || byte == 0xD3) {
        result = decode::decode_shifts(ctx);
    }
    // XCHG r/m, r: 86, 87
    else if (byte == 0x86 || byte == 0x87) {
        result = decode::decode_xchg_rm(ctx);
    }
    // MOVSXD: 63
    else if (byte == 0x63) {
        result = decode::decode_movsxd(ctx);
    }
    // String operations: A4-A7 (MOVS/CMPS), AA-AF (STOS/LODS/SCAS)
    else if ((byte >= 0xA4 && byte <= 0xA7) ||
             (byte >= 0xAA && byte <= 0xAF)) {
        result = decode::decode_string_ops(ctx);
    }
    // XLAT: D7
    else if (byte == 0xD7) {
        result = decode_xlat(out, prefix);
    }
    // Flag manipulation: CLC(F8), STC(F9), CMC(F5), CLD(FC), STD(FD)
    else if (byte == 0xF8) {
        out.opcode = Opcode::CLC;
        result = DecodeError::Success;
    }
    else if (byte == 0xF9) {
        out.opcode = Opcode::STC;
        result = DecodeError::Success;
    }
    else if (byte == 0xF5) {
        out.opcode = Opcode::CMC;
        result = DecodeError::Success;
    }
    else if (byte == 0xFC) {
        out.opcode = Opcode::CLD;
        result = DecodeError::Success;
    }
    else if (byte == 0xFD) {
        out.opcode = Opcode::STD;
        result = DecodeError::Success;
    }
    // LAHF(9F), SAHF(9E)
    else if (byte == 0x9F) {
        out.opcode = Opcode::LAHF;
        result = DecodeError::Success;
    }
    else if (byte == 0x9E) {
        out.opcode = Opcode::SAHF;
        result = DecodeError::Success;
    }
    // ADC opcodes: 10-15
    else if (byte >= 0x10 && byte <= 0x15) {
        result = decode::decode_adc(ctx);
    }
    // SBB opcodes: 18-1D
    else if (byte >= 0x18 && byte <= 0x1D) {
        result = decode::decode_sbb(ctx);
    }
    // IMUL three-operand: 69, 6B
    else if (byte == 0x69 || byte == 0x6B) {
        result = decode::decode_imul_three_op(ctx);
    }
    // Sign extension: 98 (CBW/CWDE/CDQE), 99 (CWD/CDQ/CQO)
    else if (byte == 0x98 || byte == 0x99) {
        result = decode::decode_sign_extend(ctx);
    }
    // Group 4: FE (INC/DEC r/m8)
    else if (byte == 0xFE) {
        result = decode::decode_group4(ctx);
    }
    // x87 FPU escape bytes: D8-DF
    else if (byte >= 0xD8 && byte <= 0xDF) {
        result = decode::decode_fpu(ctx);
    }
    // FWAIT: 9B
    else if (byte == 0x9B) {
        out.opcode = Opcode::FWAIT;
        result = DecodeError::Success;
    }
    // Privileged I/O: INS/OUTS (6C-6F)
    else if (byte == 0x6C) { out.opcode = Opcode::INSB;    result = DecodeError::Success; }
    else if (byte == 0x6D) { out.opcode = Opcode::INSW_D;  result = DecodeError::Success; }
    else if (byte == 0x6E) { out.opcode = Opcode::OUTSB;   result = DecodeError::Success; }
    else if (byte == 0x6F) { out.opcode = Opcode::OUTSW_D; result = DecodeError::Success; }
    // Privileged I/O: IN/OUT with imm8 (E4-E7) - consume imm8 for correct length
    else if (byte == 0xE4) { u8 dummy; if (!reader.read_u8(dummy)) return DecodeError::UnexpectedEnd; out.opcode = Opcode::IN_AL_IMM8;   result = DecodeError::Success; }
    else if (byte == 0xE5) { u8 dummy; if (!reader.read_u8(dummy)) return DecodeError::UnexpectedEnd; out.opcode = Opcode::IN_EAX_IMM8;  result = DecodeError::Success; }
    else if (byte == 0xE6) { u8 dummy; if (!reader.read_u8(dummy)) return DecodeError::UnexpectedEnd; out.opcode = Opcode::OUT_IMM8_AL;   result = DecodeError::Success; }
    else if (byte == 0xE7) { u8 dummy; if (!reader.read_u8(dummy)) return DecodeError::UnexpectedEnd; out.opcode = Opcode::OUT_IMM8_EAX;  result = DecodeError::Success; }
    // Privileged I/O: IN/OUT with DX (EC-EF)
    else if (byte == 0xEC) { out.opcode = Opcode::IN_AL_DX;  result = DecodeError::Success; }
    else if (byte == 0xED) { out.opcode = Opcode::IN_EAX_DX; result = DecodeError::Success; }
    else if (byte == 0xEE) { out.opcode = Opcode::OUT_DX_AL; result = DecodeError::Success; }
    else if (byte == 0xEF) { out.opcode = Opcode::OUT_DX_EAX; result = DecodeError::Success; }
    // CLI / STI (FA, FB)
    else if (byte == 0xFA) { out.opcode = Opcode::CLI; result = DecodeError::Success; }
    else if (byte == 0xFB) { out.opcode = Opcode::STI; result = DecodeError::Success; }
    // Decimal adjusts / ASCII adjusts -- #UD in 64-bit (Intel SDM Vol. 2)
    else if (byte == 0x27 || byte == 0x2F || byte == 0x37 || byte == 0x3F) {
        result = decode_decimal_adjust(out, mode, byte);
    }
    else if (byte == 0xD4 || byte == 0xD5) {
        result = decode_aam_aad(reader, out, mode, byte);
    }
    return result;
}

// Phase 3: post-decode normalisation and legality, then the length.
DecodeError finish_decoded_instruction(
    ByteReader& reader,
    Prefixes& prefix,
    DecodedInstruction& out,
    usize start_pos
) noexcept {
    // VEX.LIG (Intel SDM Vol. 2A §3.1.1.2): on the scalar forms VEX.L is
    // ignored, and silicon executes an L=1 encoding exactly as L=0
    // (tools/oracle_probe/vex_scalar_round_probe.c). Normalise it here so
    // that every consumer -- the AVX bridge, the JIT's scalar arms, the ISA
    // matrix's form key -- sees the one form that exists. Before this the
    // JIT declined every such encoding as "a 256-bit form it cannot split"
    // and the bridge faulted it.
    if (prefix.vex && prefix.vex_l && vex_l_is_ignored(out.opcode)) {
        prefix.vex_l = false;
    }

    // LOCK legality (Intel SDM Vol. 2, LOCK). The prefix is defined only on a
    // specific set of read-modify-write instructions, and only when the
    // DESTINATION is a memory operand; anywhere else it is #UD. Vitreo
    // accepted it on everything, so `LOCK CMP`, `LOCK MOV` and even
    // `LOCK FST m32` decoded and executed where hardware faults.
    if (prefix.lock) {
        const bool dest_is_memory =
            out.operand_count > 0 && is_memory_operand(out.operands[0].type);
        if (!dest_is_memory || !lock_prefix_is_legal(out.opcode)) {
            return DecodeError::InvalidOpcode;
        }
    }

    // LEA computes the offset part of its operand only (Intel SDM Vol. 2,
    // LEA: "the offset part of the effective address"): no segment is
    // involved, so a segment override on it is inert. `65 4C 8D 88 disp32`
    // (lea r9, gs:[rax+disp]) yields RAX + disp with no GS base (measured on
    // x86 silicon, Windows 11). Every consumer of a decoded memory operand
    // applies its segment, so the operand is given none here.
    if (out.opcode == Opcode::LEA_R16_M || out.opcode == Opcode::LEA_R32_M ||
        out.opcode == Opcode::LEA_R64_M) {
        prefix.segment = SegReg::Default;
        for (u8 i = 0; i < out.operand_count; ++i) {
            if (is_memory_operand(out.operands[i].type)) {
                out.operands[i].mem.segment = SegReg::Default;
            }
        }
    }

    // Calculate instruction length
    out.length = static_cast<u8>(reader.position() - start_pos);

    return DecodeError::Success;
}

DecodeError decode_instruction_impl(
    ByteReader& reader,
    DecodeMode mode,
    DecodedInstruction& out
) noexcept {
    out = DecodedInstruction{};
    usize start_pos = reader.position();

    // Phase 1: Read prefixes
    Prefixes& prefix = out.prefixes;
    u8 byte;

    const DecodeError prefix_status = read_prefixes(reader, mode, prefix, byte);
    if (prefix_status != DecodeError::Success) {
        return prefix_status;
    }

    bool is_64bit_operand = prefix.rex_w();
    u8 op_size = default_operand_size(mode, prefix);

    // VEX: C4 (3-byte) / C5 (2-byte). In 32-bit mode these encodings are
    // LES/LDS when ModRM.mod != 11b (Intel SDM Vol. 2, VEX).
    bool is_vex = false;
    u8 vex_map = 0;  // 1 = 0F, 2 = 0F38, 3 = 0F3A

    // EVEX / BOUND share 62 (see decode_bound_or_evex).
    if (byte == 0x62) {
        return decode_bound_or_evex(reader, mode, prefix, out, op_size,
                                    start_pos);
    }

    if (byte == 0xC4 || byte == 0xC5) {
        u8 b1;
        if (!reader.read_u8(b1)) {
            return DecodeError::UnexpectedEnd;
        }
        const bool vex_candidate =
            (mode == DecodeMode::Mode64) || ((b1 & 0xC0) == 0xC0);
        if (!vex_candidate) {
            return decode_les_lds(reader, mode, prefix, out, op_size,
                                  start_pos, byte, b1);
        }
        is_vex = true;
        prefix.vex = true;
        const DecodeError vex_status =
            read_vex_payload(reader, mode, prefix, byte, b1, vex_map);
        if (vex_status != DecodeError::Success) {
            return vex_status;
        }
        is_64bit_operand = prefix.rex_w();
        op_size = default_operand_size(mode, prefix);
    }

    // Phase 2: Decode opcode

    // Handle escape bytes
    OpcodeMap map;
    const DecodeError escape_status =
        read_opcode_escape(reader, is_vex, vex_map, byte, map);
    if (escape_status != DecodeError::Success) {
        return escape_status;
    }

    // Create decode context
    decode::DecodeContext ctx(reader, mode, prefix, out, byte);
    // (LOCK legality is checked after the opcode is known; see below.)
    DecodeError result = DecodeError::InvalidOpcode;

    if (map.is_three_byte_38) {
        result = decode_map_38(ctx);
    } else if (map.is_three_byte_3a) {
        result = decode_map_3a(ctx);
    } else if (map.is_two_byte) {
        result = decode_map_0f(ctx);
    } else {
        result = decode_one_byte(ctx, op_size);
    }

    if (result != DecodeError::Success) {
        return result;
    }

    return finish_decoded_instruction(reader, prefix, out, start_pos);
}

} // namespace

DecodeError decode_instruction(ByteReader& reader, DecodeMode mode,
                                DecodedInstruction& out) noexcept {
    InstructionByteReader bounded(reader);
    const DecodeError result = decode_instruction_impl(bounded, mode, out);
    if (bounded.too_long) {
        out = DecodedInstruction{};
        return DecodeError::InstructionTooLong;
    }
    return result;
}

} // namespace vitreo::cpu
