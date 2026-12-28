// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#include <array>
#include <iterator>
#include "opcodes.hpp"

namespace vitreo::cpu {

#include "opcode_names_generated.inc"

namespace {

struct OpcodeDisplayName {
    Opcode opcode;
    const char* text;
};

constexpr OpcodeDisplayName kReadableOpcodeNames[] = {
    {Opcode::INVALID, "INVALID"},

    // MOV
    {Opcode::MOV_R8_IMM8, "MOV r8, imm8"},
    {Opcode::MOV_R16_IMM16, "MOV r16, imm16"},
    {Opcode::MOV_R32_IMM32, "MOV r32, imm32"},
    {Opcode::MOV_R64_IMM64, "MOV r64, imm64"},
    {Opcode::MOV_RM8_R8, "MOV r/m8, r8"},
    {Opcode::MOV_RM16_R16, "MOV r/m16, r16"},
    {Opcode::MOV_RM32_R32, "MOV r/m32, r32"},
    {Opcode::MOV_RM16_SREG, "MOV r/m16, Sreg"},
    {Opcode::MOV_SREG_RM16, "MOV Sreg, r/m16"},
    {Opcode::MOV_RM64_R64, "MOV r/m64, r64"},
    {Opcode::MOV_R8_RM8, "MOV r8, r/m8"},
    {Opcode::MOV_R16_RM16, "MOV r16, r/m16"},
    {Opcode::MOV_R32_RM32, "MOV r32, r/m32"},
    {Opcode::MOV_R64_RM64, "MOV r64, r/m64"},
    {Opcode::MOV_RM8_IMM8, "MOV r/m8, imm8"},
    {Opcode::MOV_RM16_IMM16, "MOV r/m16, imm16"},
    {Opcode::MOV_RM32_IMM32, "MOV r/m32, imm32"},
    {Opcode::MOV_RM64_IMM32, "MOV r/m64, imm32"},
    {Opcode::MOV_AL_MOFFS8, "MOV AL, moffs8"},
    {Opcode::MOV_AX_MOFFS16, "MOV AX, moffs16"},
    {Opcode::MOV_EAX_MOFFS32, "MOV EAX, moffs32"},
    {Opcode::MOV_RAX_MOFFS64, "MOV RAX, moffs64"},
    {Opcode::MOV_MOFFS8_AL, "MOV moffs8, AL"},
    {Opcode::MOV_MOFFS16_AX, "MOV moffs16, AX"},
    {Opcode::MOV_MOFFS32_EAX, "MOV moffs32, EAX"},
    {Opcode::MOV_MOFFS64_RAX, "MOV moffs64, RAX"},

    // MOVZX/MOVSX
    {Opcode::MOVZX_R16_RM8, "MOVZX r16, r/m8"},
    {Opcode::MOVZX_R32_RM8, "MOVZX r32, r/m8"},
    {Opcode::MOVZX_R64_RM8, "MOVZX r64, r/m8"},
    {Opcode::MOVZX_R32_RM16, "MOVZX r32, r/m16"},
    {Opcode::MOVZX_R64_RM16, "MOVZX r64, r/m16"},
    {Opcode::MOVSX_R16_RM8, "MOVSX r16, r/m8"},
    {Opcode::MOVSX_R32_RM8, "MOVSX r32, r/m8"},
    {Opcode::MOVSX_R64_RM8, "MOVSX r64, r/m8"},
    {Opcode::MOVSX_R32_RM16, "MOVSX r32, r/m16"},
    {Opcode::MOVSX_R64_RM16, "MOVSX r64, r/m16"},
    {Opcode::MOVSXD_R64_RM32, "MOVSXD r64, r/m32"},

    // XCHG
    {Opcode::XCHG_AX_R16, "XCHG AX, r16"},
    {Opcode::XCHG_EAX_R32, "XCHG EAX, r32"},
    {Opcode::XCHG_RAX_R64, "XCHG RAX, r64"},
    {Opcode::XCHG_RM8_R8, "XCHG r/m8, r8"},
    {Opcode::XCHG_RM16_R16, "XCHG r/m16, r16"},
    {Opcode::XCHG_RM32_R32, "XCHG r/m32, r32"},
    {Opcode::XCHG_RM64_R64, "XCHG r/m64, r64"},

    // LEA
    {Opcode::LEA_R16_M, "LEA r16, m"},
    {Opcode::LEA_R32_M, "LEA r32, m"},
    {Opcode::LEA_R64_M, "LEA r64, m"},

    // PUSH
    {Opcode::PUSH_R16, "PUSH r16"},
    {Opcode::PUSH_R32, "PUSH r32"},
    {Opcode::PUSH_R64, "PUSH r64"},
    {Opcode::PUSH_RM16, "PUSH r/m16"},
    {Opcode::PUSH_RM32, "PUSH r/m32"},
    {Opcode::PUSH_RM64, "PUSH r/m64"},
    {Opcode::PUSH_IMM8, "PUSH imm8"},
    {Opcode::PUSH_IMM16, "PUSH imm16"},
    {Opcode::PUSH_IMM32, "PUSH imm32"},
    {Opcode::PUSH_CS, "PUSH CS"},
    {Opcode::PUSH_SS, "PUSH SS"},
    {Opcode::PUSH_DS, "PUSH DS"},
    {Opcode::PUSH_ES, "PUSH ES"},
    {Opcode::PUSH_FS, "PUSH FS"},
    {Opcode::PUSH_GS, "PUSH GS"},
    {Opcode::PUSHF, "PUSHF"},
    {Opcode::PUSHFQ, "PUSHFQ"},
    {Opcode::PUSHA, "PUSHA"},

    // POP
    {Opcode::POP_R16, "POP r16"},
    {Opcode::POP_R32, "POP r32"},
    {Opcode::POP_R64, "POP r64"},
    {Opcode::POP_RM16, "POP r/m16"},
    {Opcode::POP_RM32, "POP r/m32"},
    {Opcode::POP_RM64, "POP r/m64"},
    {Opcode::POP_DS, "POP DS"},
    {Opcode::POP_ES, "POP ES"},
    {Opcode::POP_SS, "POP SS"},
    {Opcode::POP_FS, "POP FS"},
    {Opcode::POP_GS, "POP GS"},
    {Opcode::POPF, "POPF"},
    {Opcode::POPFQ, "POPFQ"},
    {Opcode::POPA, "POPA"},

    // ADD
    {Opcode::ADD_AL_IMM8, "ADD AL, imm8"},
    {Opcode::ADD_AX_IMM16, "ADD AX, imm16"},
    {Opcode::ADD_EAX_IMM32, "ADD EAX, imm32"},
    {Opcode::ADD_RAX_IMM32, "ADD RAX, imm32"},
    {Opcode::ADD_RM8_IMM8, "ADD r/m8, imm8"},
    {Opcode::ADD_RM16_IMM16, "ADD r/m16, imm16"},
    {Opcode::ADD_RM32_IMM32, "ADD r/m32, imm32"},
    {Opcode::ADD_RM64_IMM32, "ADD r/m64, imm32"},
    {Opcode::ADD_RM16_IMM8, "ADD r/m16, imm8"},
    {Opcode::ADD_RM32_IMM8, "ADD r/m32, imm8"},
    {Opcode::ADD_RM64_IMM8, "ADD r/m64, imm8"},
    {Opcode::ADD_RM8_R8, "ADD r/m8, r8"},
    {Opcode::ADD_RM16_R16, "ADD r/m16, r16"},
    {Opcode::ADD_RM32_R32, "ADD r/m32, r32"},
    {Opcode::ADD_RM64_R64, "ADD r/m64, r64"},
    {Opcode::ADD_R8_RM8, "ADD r8, r/m8"},
    {Opcode::ADD_R16_RM16, "ADD r16, r/m16"},
    {Opcode::ADD_R32_RM32, "ADD r32, r/m32"},
    {Opcode::ADD_R64_RM64, "ADD r64, r/m64"},

    // SUB
    {Opcode::SUB_AL_IMM8, "SUB AL, imm8"},
    {Opcode::SUB_AX_IMM16, "SUB AX, imm16"},
    {Opcode::SUB_EAX_IMM32, "SUB EAX, imm32"},
    {Opcode::SUB_RAX_IMM32, "SUB RAX, imm32"},
    {Opcode::SUB_RM8_IMM8, "SUB r/m8, imm8"},
    {Opcode::SUB_RM16_IMM16, "SUB r/m16, imm16"},
    {Opcode::SUB_RM32_IMM32, "SUB r/m32, imm32"},
    {Opcode::SUB_RM64_IMM32, "SUB r/m64, imm32"},
    {Opcode::SUB_RM16_IMM8, "SUB r/m16, imm8"},
    {Opcode::SUB_RM32_IMM8, "SUB r/m32, imm8"},
    {Opcode::SUB_RM64_IMM8, "SUB r/m64, imm8"},
    {Opcode::SUB_RM8_R8, "SUB r/m8, r8"},
    {Opcode::SUB_RM16_R16, "SUB r/m16, r16"},
    {Opcode::SUB_RM32_R32, "SUB r/m32, r32"},
    {Opcode::SUB_RM64_R64, "SUB r/m64, r64"},
    {Opcode::SUB_R8_RM8, "SUB r8, r/m8"},
    {Opcode::SUB_R16_RM16, "SUB r16, r/m16"},
    {Opcode::SUB_R32_RM32, "SUB r32, r/m32"},
    {Opcode::SUB_R64_RM64, "SUB r64, r/m64"},

    // SBB
    {Opcode::SBB_AL_IMM8, "SBB AL, imm8"},
    {Opcode::SBB_AX_IMM16, "SBB AX, imm16"},
    {Opcode::SBB_EAX_IMM32, "SBB EAX, imm32"},
    {Opcode::SBB_RAX_IMM32, "SBB RAX, imm32"},
    {Opcode::SBB_RM8_IMM8, "SBB r/m8, imm8"},
    {Opcode::SBB_RM16_IMM16, "SBB r/m16, imm16"},
    {Opcode::SBB_RM32_IMM32, "SBB r/m32, imm32"},
    {Opcode::SBB_RM64_IMM32, "SBB r/m64, imm32"},
    {Opcode::SBB_RM16_IMM8, "SBB r/m16, imm8"},
    {Opcode::SBB_RM32_IMM8, "SBB r/m32, imm8"},
    {Opcode::SBB_RM64_IMM8, "SBB r/m64, imm8"},
    {Opcode::SBB_RM8_R8, "SBB r/m8, r8"},
    {Opcode::SBB_RM16_R16, "SBB r/m16, r16"},
    {Opcode::SBB_RM32_R32, "SBB r/m32, r32"},
    {Opcode::SBB_RM64_R64, "SBB r/m64, r64"},
    {Opcode::SBB_R8_RM8, "SBB r8, r/m8"},
    {Opcode::SBB_R16_RM16, "SBB r16, r/m16"},
    {Opcode::SBB_R32_RM32, "SBB r32, r/m32"},
    {Opcode::SBB_R64_RM64, "SBB r64, r/m64"},

    // CMP
    {Opcode::CMP_AL_IMM8, "CMP AL, imm8"},
    {Opcode::CMP_AX_IMM16, "CMP AX, imm16"},
    {Opcode::CMP_EAX_IMM32, "CMP EAX, imm32"},
    {Opcode::CMP_RAX_IMM32, "CMP RAX, imm32"},
    {Opcode::CMP_RM8_IMM8, "CMP r/m8, imm8"},
    {Opcode::CMP_RM16_IMM16, "CMP r/m16, imm16"},
    {Opcode::CMP_RM32_IMM32, "CMP r/m32, imm32"},
    {Opcode::CMP_RM64_IMM32, "CMP r/m64, imm32"},
    {Opcode::CMP_RM16_IMM8, "CMP r/m16, imm8"},
    {Opcode::CMP_RM32_IMM8, "CMP r/m32, imm8"},
    {Opcode::CMP_RM64_IMM8, "CMP r/m64, imm8"},
    {Opcode::CMP_RM8_R8, "CMP r/m8, r8"},
    {Opcode::CMP_RM16_R16, "CMP r/m16, r16"},
    {Opcode::CMP_RM32_R32, "CMP r/m32, r32"},
    {Opcode::CMP_RM64_R64, "CMP r/m64, r64"},
    {Opcode::CMP_R8_RM8, "CMP r8, r/m8"},
    {Opcode::CMP_R16_RM16, "CMP r16, r/m16"},
    {Opcode::CMP_R32_RM32, "CMP r32, r/m32"},
    {Opcode::CMP_R64_RM64, "CMP r64, r/m64"},

    // INC/DEC
    {Opcode::INC_R16, "INC r16"},
    {Opcode::INC_R32, "INC r32"},
    {Opcode::INC_RM8, "INC r/m8"},
    {Opcode::INC_RM16, "INC r/m16"},
    {Opcode::INC_RM32, "INC r/m32"},
    {Opcode::INC_RM64, "INC r/m64"},
    {Opcode::DEC_R16, "DEC r16"},
    {Opcode::DEC_R32, "DEC r32"},
    {Opcode::DEC_RM8, "DEC r/m8"},
    {Opcode::DEC_RM16, "DEC r/m16"},
    {Opcode::DEC_RM32, "DEC r/m32"},
    {Opcode::DEC_RM64, "DEC r/m64"},

    // NEG
    {Opcode::NEG_RM8, "NEG r/m8"},
    {Opcode::NEG_RM16, "NEG r/m16"},
    {Opcode::NEG_RM32, "NEG r/m32"},
    {Opcode::NEG_RM64, "NEG r/m64"},

    // XOR
    {Opcode::XOR_AL_IMM8, "XOR AL, imm8"},
    {Opcode::XOR_AX_IMM16, "XOR AX, imm16"},
    {Opcode::XOR_EAX_IMM32, "XOR EAX, imm32"},
    {Opcode::XOR_RAX_IMM32, "XOR RAX, imm32"},
    {Opcode::XOR_RM8_IMM8, "XOR r/m8, imm8"},
    {Opcode::XOR_RM16_IMM16, "XOR r/m16, imm16"},
    {Opcode::XOR_RM32_IMM32, "XOR r/m32, imm32"},
    {Opcode::XOR_RM64_IMM32, "XOR r/m64, imm32"},
    {Opcode::XOR_RM16_IMM8, "XOR r/m16, imm8"},
    {Opcode::XOR_RM32_IMM8, "XOR r/m32, imm8"},
    {Opcode::XOR_RM64_IMM8, "XOR r/m64, imm8"},
    {Opcode::XOR_RM8_R8, "XOR r/m8, r8"},
    {Opcode::XOR_RM16_R16, "XOR r/m16, r16"},
    {Opcode::XOR_RM32_R32, "XOR r/m32, r32"},
    {Opcode::XOR_RM64_R64, "XOR r/m64, r64"},
    {Opcode::XOR_R8_RM8, "XOR r8, r/m8"},
    {Opcode::XOR_R16_RM16, "XOR r16, r/m16"},
    {Opcode::XOR_R32_RM32, "XOR r32, r/m32"},
    {Opcode::XOR_R64_RM64, "XOR r64, r/m64"},

    // NOT
    {Opcode::NOT_RM8, "NOT r/m8"},
    {Opcode::NOT_RM16, "NOT r/m16"},
    {Opcode::NOT_RM32, "NOT r/m32"},
    {Opcode::NOT_RM64, "NOT r/m64"},

    // AND
    {Opcode::AND_AL_IMM8, "AND AL, imm8"},
    {Opcode::AND_AX_IMM16, "AND AX, imm16"},
    {Opcode::AND_EAX_IMM32, "AND EAX, imm32"},
    {Opcode::AND_RAX_IMM32, "AND RAX, imm32"},
    {Opcode::AND_RM8_IMM8, "AND r/m8, imm8"},
    {Opcode::AND_RM16_IMM16, "AND r/m16, imm16"},
    {Opcode::AND_RM32_IMM32, "AND r/m32, imm32"},
    {Opcode::AND_RM64_IMM32, "AND r/m64, imm32"},
    {Opcode::AND_RM16_IMM8, "AND r/m16, imm8"},
    {Opcode::AND_RM32_IMM8, "AND r/m32, imm8"},
    {Opcode::AND_RM64_IMM8, "AND r/m64, imm8"},
    {Opcode::AND_RM8_R8, "AND r/m8, r8"},
    {Opcode::AND_RM16_R16, "AND r/m16, r16"},
    {Opcode::AND_RM32_R32, "AND r/m32, r32"},
    {Opcode::AND_RM64_R64, "AND r/m64, r64"},
    {Opcode::AND_R8_RM8, "AND r8, r/m8"},
    {Opcode::AND_R16_RM16, "AND r16, r/m16"},
    {Opcode::AND_R32_RM32, "AND r32, r/m32"},
    {Opcode::AND_R64_RM64, "AND r64, r/m64"},

    // OR
    {Opcode::OR_AL_IMM8, "OR AL, imm8"},
    {Opcode::OR_AX_IMM16, "OR AX, imm16"},
    {Opcode::OR_EAX_IMM32, "OR EAX, imm32"},
    {Opcode::OR_RAX_IMM32, "OR RAX, imm32"},
    {Opcode::OR_RM8_IMM8, "OR r/m8, imm8"},
    {Opcode::OR_RM16_IMM16, "OR r/m16, imm16"},
    {Opcode::OR_RM32_IMM32, "OR r/m32, imm32"},
    {Opcode::OR_RM64_IMM32, "OR r/m64, imm32"},
    {Opcode::OR_RM16_IMM8, "OR r/m16, imm8"},
    {Opcode::OR_RM32_IMM8, "OR r/m32, imm8"},
    {Opcode::OR_RM64_IMM8, "OR r/m64, imm8"},
    {Opcode::OR_RM8_R8, "OR r/m8, r8"},
    {Opcode::OR_RM16_R16, "OR r/m16, r16"},
    {Opcode::OR_RM32_R32, "OR r/m32, r32"},
    {Opcode::OR_RM64_R64, "OR r/m64, r64"},
    {Opcode::OR_R8_RM8, "OR r8, r/m8"},
    {Opcode::OR_R16_RM16, "OR r16, r/m16"},
    {Opcode::OR_R32_RM32, "OR r32, r/m32"},
    {Opcode::OR_R64_RM64, "OR r64, r/m64"},

    // TEST
    {Opcode::TEST_AL_IMM8, "TEST AL, imm8"},
    {Opcode::TEST_AX_IMM16, "TEST AX, imm16"},
    {Opcode::TEST_EAX_IMM32, "TEST EAX, imm32"},
    {Opcode::TEST_RAX_IMM32, "TEST RAX, imm32"},
    {Opcode::TEST_RM8_IMM8, "TEST r/m8, imm8"},
    {Opcode::TEST_RM16_IMM16, "TEST r/m16, imm16"},
    {Opcode::TEST_RM32_IMM32, "TEST r/m32, imm32"},
    {Opcode::TEST_RM64_IMM32, "TEST r/m64, imm32"},
    {Opcode::TEST_RM8_R8, "TEST r/m8, r8"},
    {Opcode::TEST_RM16_R16, "TEST r/m16, r16"},
    {Opcode::TEST_RM32_R32, "TEST r/m32, r32"},
    {Opcode::TEST_RM64_R64, "TEST r/m64, r64"},

    // ROR
    {Opcode::ROR_RM32_1, "ROR r/m32, 1"},
    {Opcode::ROR_RM32_IMM8, "ROR r/m32, imm8"},

    // JMP
    {Opcode::JMP_REL8, "JMP rel8"},
    {Opcode::JMP_REL16, "JMP rel16"},
    {Opcode::JMP_REL32, "JMP rel32"},
    {Opcode::JMP_RM16, "JMP r/m16"},
    {Opcode::JMP_RM32, "JMP r/m32"},
    {Opcode::JMP_RM64, "JMP r/m64"},
    {Opcode::JMP_PTR16_16, "JMP ptr16:16"},
    {Opcode::JMP_PTR16_32, "JMP ptr16:32"},
    {Opcode::JMP_M16_16, "JMP m16:16"},
    {Opcode::JMP_M16_32, "JMP m16:32"},
    {Opcode::JMP_M16_64, "JMP m16:64"},

    // Jcc rel8
    {Opcode::JO_REL8, "JO rel8"},
    {Opcode::JNO_REL8, "JNO rel8"},
    {Opcode::JB_REL8, "JB rel8"},
    {Opcode::JNB_REL8, "JNB rel8"},
    {Opcode::JZ_REL8, "JZ rel8"},
    {Opcode::JNZ_REL8, "JNZ rel8"},
    {Opcode::JBE_REL8, "JBE rel8"},
    {Opcode::JNBE_REL8, "JNBE rel8"},
    {Opcode::JS_REL8, "JS rel8"},
    {Opcode::JNS_REL8, "JNS rel8"},
    {Opcode::JP_REL8, "JP rel8"},
    {Opcode::JNP_REL8, "JNP rel8"},
    {Opcode::JL_REL8, "JL rel8"},
    {Opcode::JNL_REL8, "JNL rel8"},
    {Opcode::JLE_REL8, "JLE rel8"},
    {Opcode::JNLE_REL8, "JNLE rel8"},

    // Jcc rel32
    {Opcode::JO_REL32, "JO rel32"},
    {Opcode::JNO_REL32, "JNO rel32"},
    {Opcode::JB_REL32, "JB rel32"},
    {Opcode::JNB_REL32, "JNB rel32"},
    {Opcode::JZ_REL32, "JZ rel32"},
    {Opcode::JNZ_REL32, "JNZ rel32"},
    {Opcode::JBE_REL32, "JBE rel32"},
    {Opcode::JNBE_REL32, "JNBE rel32"},
    {Opcode::JS_REL32, "JS rel32"},
    {Opcode::JNS_REL32, "JNS rel32"},
    {Opcode::JP_REL32, "JP rel32"},
    {Opcode::JNP_REL32, "JNP rel32"},
    {Opcode::JL_REL32, "JL rel32"},
    {Opcode::JNL_REL32, "JNL rel32"},
    {Opcode::JLE_REL32, "JLE rel32"},
    {Opcode::JNLE_REL32, "JNLE rel32"},

    // CALL
    {Opcode::CALL_REL16, "CALL rel16"},
    {Opcode::CALL_REL32, "CALL rel32"},
    {Opcode::CALL_RM16, "CALL r/m16"},
    {Opcode::CALL_RM32, "CALL r/m32"},
    {Opcode::CALL_RM64, "CALL r/m64"},
    {Opcode::CALL_PTR16_16, "CALL ptr16:16"},
    {Opcode::CALL_PTR16_32, "CALL ptr16:32"},
    {Opcode::CALL_M16_16, "CALL m16:16"},
    {Opcode::CALL_M16_32, "CALL m16:32"},
    {Opcode::CALL_M16_64, "CALL m16:64"},

    // LEAVE / ENTER
    {Opcode::LEAVE, "LEAVE"},
    {Opcode::ENTER, "ENTER"},

    // RET
    {Opcode::RET_NEAR, "RET"},
    {Opcode::RET_NEAR_IMM16, "RET imm16"},
    {Opcode::RET_FAR, "RETF"},
    {Opcode::RET_FAR_IMM16, "RETF imm16"},

    // INT / IRET
    {Opcode::INT_3, "INT 3"},
    {Opcode::INT_IMM8, "INT imm8"},
    {Opcode::INTO, "INTO"},
    {Opcode::IRET, "IRET"},
    {Opcode::IRETD, "IRETD"},
    {Opcode::IRETQ, "IRETQ"},

    // Flags
    {Opcode::CLC, "CLC"},
    {Opcode::STC, "STC"},
    {Opcode::CMC, "CMC"},
    {Opcode::CLD, "CLD"},
    {Opcode::STD, "STD"},
    {Opcode::CLI, "CLI"},
    {Opcode::STI, "STI"},

    // Misc
    {Opcode::NOP, "NOP"},
    {Opcode::NOP_RM, "NOP r/m"},
    {Opcode::CPUID, "CPUID"},
    {Opcode::SYSCALL, "SYSCALL"},
    {Opcode::SYSENTER, "SYSENTER"},
    {Opcode::SYSEXIT, "SYSEXIT"},
    {Opcode::RDTSC, "RDTSC"},
    {Opcode::RDTSCP, "RDTSCP"},
    {Opcode::UD2, "UD2"},
    {Opcode::HLT, "HLT"},
    {Opcode::WBINVD, "WBINVD"},
    {Opcode::PAUSE, "PAUSE"},
    {Opcode::LFENCE, "LFENCE"},
    {Opcode::MFENCE, "MFENCE"},
    {Opcode::SFENCE, "SFENCE"},

    // SSE data movement
    {Opcode::MOVLPS_XMM_M64, "MOVLPS xmm, m64"},
    {Opcode::MOVLPS_M64_XMM, "MOVLPS m64, xmm"},
    {Opcode::MOVLPD_XMM_M64, "MOVLPD xmm, m64"},
    {Opcode::MOVLPD_M64_XMM, "MOVLPD m64, xmm"},

    // SSE Arithmetic
    {Opcode::ADDSS_XMM_XMMM32, "ADDSS xmm, xmm/m32"},
    {Opcode::ADDSD_XMM_XMMM64, "ADDSD xmm, xmm/m64"},
    {Opcode::ADDPS_XMM_XMMM128, "ADDPS xmm, xmm/m128"},
    {Opcode::ADDPD_XMM_XMMM128, "ADDPD xmm, xmm/m128"},
    {Opcode::SUBSS_XMM_XMMM32, "SUBSS xmm, xmm/m32"},
    {Opcode::SUBSD_XMM_XMMM64, "SUBSD xmm, xmm/m64"},
    {Opcode::SUBPS_XMM_XMMM128, "SUBPS xmm, xmm/m128"},
    {Opcode::SUBPD_XMM_XMMM128, "SUBPD xmm, xmm/m128"},
    {Opcode::MULSS_XMM_XMMM32, "MULSS xmm, xmm/m32"},
    {Opcode::MULSD_XMM_XMMM64, "MULSD xmm, xmm/m64"},
    {Opcode::MULPS_XMM_XMMM128, "MULPS xmm, xmm/m128"},
    {Opcode::MULPD_XMM_XMMM128, "MULPD xmm, xmm/m128"},
    {Opcode::DIVSS_XMM_XMMM32, "DIVSS xmm, xmm/m32"},
    {Opcode::DIVSD_XMM_XMMM64, "DIVSD xmm, xmm/m64"},
    {Opcode::DIVPS_XMM_XMMM128, "DIVPS xmm, xmm/m128"},
    {Opcode::DIVPD_XMM_XMMM128, "DIVPD xmm, xmm/m128"},
    {Opcode::SQRTSS_XMM_XMMM32, "SQRTSS xmm, xmm/m32"},
    {Opcode::SQRTSD_XMM_XMMM64, "SQRTSD xmm, xmm/m64"},
    {Opcode::SQRTPS_XMM_XMMM128, "SQRTPS xmm, xmm/m128"},
    {Opcode::SQRTPD_XMM_XMMM128, "SQRTPD xmm, xmm/m128"},
    {Opcode::MAXSS_XMM_XMMM32, "MAXSS xmm, xmm/m32"},
    {Opcode::MAXSD_XMM_XMMM64, "MAXSD xmm, xmm/m64"},
    {Opcode::MAXPS_XMM_XMMM128, "MAXPS xmm, xmm/m128"},
    {Opcode::MINSS_XMM_XMMM32, "MINSS xmm, xmm/m32"},
    {Opcode::MINSD_XMM_XMMM64, "MINSD xmm, xmm/m64"},
    {Opcode::MINPS_XMM_XMMM128, "MINPS xmm, xmm/m128"},
    {Opcode::COMISS_XMM_XMMM32, "COMISS xmm, xmm/m32"},
    {Opcode::COMISD_XMM_XMMM64, "COMISD xmm, xmm/m64"},
    {Opcode::UCOMISS_XMM_XMMM32, "UCOMISS xmm, xmm/m32"},
    {Opcode::UCOMISD_XMM_XMMM64, "UCOMISD xmm, xmm/m64"},
    {Opcode::RCPSS_XMM_XMMM32, "RCPSS xmm, xmm/m32"},
    {Opcode::RCPPS_XMM_XMMM128, "RCPPS xmm, xmm/m128"},
    {Opcode::RSQRTSS_XMM_XMMM32, "RSQRTSS xmm, xmm/m32"},
    {Opcode::RSQRTPS_XMM_XMMM128, "RSQRTPS xmm, xmm/m128"},

    // SSE2 Integer Arithmetic
    {Opcode::PADDB_XMM_XMMM128, "PADDB xmm, xmm/m128"},
    {Opcode::PADDW_XMM_XMMM128, "PADDW xmm, xmm/m128"},
    {Opcode::PADDD_XMM_XMMM128, "PADDD xmm, xmm/m128"},
    {Opcode::PADDQ_XMM_XMMM128, "PADDQ xmm, xmm/m128"},
    {Opcode::PSUBB_XMM_XMMM128, "PSUBB xmm, xmm/m128"},
    {Opcode::PSUBW_XMM_XMMM128, "PSUBW xmm, xmm/m128"},
    {Opcode::PSUBD_XMM_XMMM128, "PSUBD xmm, xmm/m128"},
    {Opcode::PSUBQ_XMM_XMMM128, "PSUBQ xmm, xmm/m128"},
    {Opcode::PADDUSB_XMM_XMMM128, "PADDUSB xmm, xmm/m128"},
    {Opcode::PADDUSW_XMM_XMMM128, "PADDUSW xmm, xmm/m128"},
    {Opcode::PSUBUSB_XMM_XMMM128, "PSUBUSB xmm, xmm/m128"},
    {Opcode::PSUBUSW_XMM_XMMM128, "PSUBUSW xmm, xmm/m128"},
    {Opcode::PMULLW_XMM_XMMM128, "PMULLW xmm, xmm/m128"},
    {Opcode::PMULHW_XMM_XMMM128, "PMULHW xmm, xmm/m128"},
    {Opcode::PMULHUW_XMM_XMMM128, "PMULHUW xmm, xmm/m128"},
    {Opcode::PMADDWD_XMM_XMMM128, "PMADDWD xmm, xmm/m128"},
    {Opcode::PMINUB_XMM_XMMM128, "PMINUB xmm, xmm/m128"},
    {Opcode::PMAXUB_XMM_XMMM128, "PMAXUB xmm, xmm/m128"},
    {Opcode::PMINSW_XMM_XMMM128, "PMINSW xmm, xmm/m128"},
    {Opcode::PMAXSW_XMM_XMMM128, "PMAXSW xmm, xmm/m128"},
    {Opcode::PAVGB_XMM_XMMM128, "PAVGB xmm, xmm/m128"},
    {Opcode::PAVGW_XMM_XMMM128, "PAVGW xmm, xmm/m128"},
    {Opcode::PSADBW_XMM_XMMM128, "PSADBW xmm, xmm/m128"},
    {Opcode::PAND_XMM_XMMM128, "PAND xmm, xmm/m128"},
    {Opcode::PANDN_XMM_XMMM128, "PANDN xmm, xmm/m128"},
    {Opcode::POR_XMM_XMMM128, "POR xmm, xmm/m128"},
    {Opcode::PXOR_XMM_XMMM128, "PXOR xmm, xmm/m128"},
    {Opcode::PINSRW_XMM_R32M16_IMM8, "PINSRW xmm, r32/m16, imm8"},
    {Opcode::PEXTRW_R32_XMM_IMM8, "PEXTRW r32, xmm, imm8"},

    // Three-byte escapes (SSSE3/SSE4.1/AES-NI/SHA/PCLMULQDQ)
    {Opcode::PSHUFB_XMM_XMMM128, "PSHUFB xmm, xmm/m128"},
    {Opcode::PMULLD_XMM_XMMM128, "PMULLD xmm, xmm/m128"},
    {Opcode::PALIGNR_XMM_XMMM128_IMM8, "PALIGNR xmm, xmm/m128, imm8"},
    {Opcode::PEXTRD_RM32_XMM_IMM8, "PEXTRD r/m32, xmm, imm8"},
    {Opcode::PINSRD_XMM_RM32_IMM8, "PINSRD xmm, r/m32, imm8"},
    {Opcode::PEXTRQ_RM64_XMM_IMM8, "PEXTRQ r/m64, xmm, imm8"},
    {Opcode::PINSRQ_XMM_RM64_IMM8, "PINSRQ xmm, r/m64, imm8"},
    {Opcode::AESENC_XMM_XMMM128, "AESENC xmm, xmm/m128"},
    {Opcode::AESENCLAST_XMM_XMMM128, "AESENCLAST xmm, xmm/m128"},
    {Opcode::AESDEC_XMM_XMMM128, "AESDEC xmm, xmm/m128"},
    {Opcode::AESDECLAST_XMM_XMMM128, "AESDECLAST xmm, xmm/m128"},
    {Opcode::AESIMC_XMM_XMMM128, "AESIMC xmm, xmm/m128"},
    {Opcode::AESKEYGENASSIST_XMM_XMMM128_IMM8, "AESKEYGENASSIST xmm, xmm/m128, imm8"},
    {Opcode::PCLMULQDQ_XMM_XMMM128_IMM8, "PCLMULQDQ xmm, xmm/m128, imm8"},
    {Opcode::SHA1NEXTE_XMM_XMMM128, "SHA1NEXTE xmm, xmm/m128"},
    {Opcode::SHA1MSG1_XMM_XMMM128, "SHA1MSG1 xmm, xmm/m128"},
    {Opcode::SHA1MSG2_XMM_XMMM128, "SHA1MSG2 xmm, xmm/m128"},
    {Opcode::SHA1RNDS4_XMM_XMMM128_IMM8, "SHA1RNDS4 xmm, xmm/m128, imm8"},
    {Opcode::SHA256RNDS2_XMM_XMMM128, "SHA256RNDS2 xmm, xmm/m128"},
    {Opcode::SHA256MSG1_XMM_XMMM128, "SHA256MSG1 xmm, xmm/m128"},
    {Opcode::SHA256MSG2_XMM_XMMM128, "SHA256MSG2 xmm, xmm/m128"},

    // x87 integer-memory ops (DA m32int / DE m16int)
    {Opcode::FIADD_M16, "FIADD m16int"},
    {Opcode::FIADD_M32, "FIADD m32int"},
    {Opcode::FIMUL_M16, "FIMUL m16int"},
    {Opcode::FIMUL_M32, "FIMUL m32int"},
    {Opcode::FICOM_M16, "FICOM m16int"},
    {Opcode::FICOM_M32, "FICOM m32int"},
    {Opcode::FICOMP_M16, "FICOMP m16int"},
    {Opcode::FICOMP_M32, "FICOMP m32int"},
    {Opcode::FISUB_M16, "FISUB m16int"},
    {Opcode::FISUB_M32, "FISUB m32int"},
    {Opcode::FISUBR_M16, "FISUBR m16int"},
    {Opcode::FISUBR_M32, "FISUBR m32int"},
    {Opcode::FIDIV_M16, "FIDIV m16int"},
    {Opcode::FIDIV_M32, "FIDIV m32int"},
    {Opcode::FIDIVR_M16, "FIDIVR m16int"},
    {Opcode::FIDIVR_M32, "FIDIVR m32int"},

    // MMX instructions
    {Opcode::MOVQ_MM_MMM64, "MOVQ mm, mm/m64"},
    {Opcode::MOVQ_MMM64_MM, "MOVQ mm/m64, mm"},
    {Opcode::MOVD_MM_RM32, "MOVD mm, r/m32"},
    {Opcode::MOVD_RM32_MM, "MOVD r/m32, mm"},
    {Opcode::PADDW_MM_MMM64, "PADDW mm, mm/m64"},
    {Opcode::PSUBW_MM_MMM64, "PSUBW mm, mm/m64"},
    {Opcode::PADDD_MM_MMM64, "PADDD mm, mm/m64"},
    {Opcode::PACKUSWB_MM_MMM64, "PACKUSWB mm, mm/m64"},
    {Opcode::PACKSSDW_MM_MMM64, "PACKSSDW mm, mm/m64"},
    {Opcode::PMINSW_MM_MMM64, "PMINSW mm, mm/m64"},
    {Opcode::PMAXSW_MM_MMM64, "PMAXSW mm, mm/m64"},
    {Opcode::PADDB_MM_MMM64, "PADDB mm, mm/m64"},
    {Opcode::PSUBB_MM_MMM64, "PSUBB mm, mm/m64"},
    {Opcode::PSUBD_MM_MMM64, "PSUBD mm, mm/m64"},
    {Opcode::PSUBQ_MM_MMM64, "PSUBQ mm, mm/m64"},
    {Opcode::PADDUSB_MM_MMM64, "PADDUSB mm, mm/m64"},
    {Opcode::PADDUSW_MM_MMM64, "PADDUSW mm, mm/m64"},
    {Opcode::PSUBUSB_MM_MMM64, "PSUBUSB mm, mm/m64"},
    {Opcode::PSUBUSW_MM_MMM64, "PSUBUSW mm, mm/m64"},
    {Opcode::PADDSB_MM_MMM64, "PADDSB mm, mm/m64"},
    {Opcode::PADDSW_MM_MMM64, "PADDSW mm, mm/m64"},
    {Opcode::PSUBSB_MM_MMM64, "PSUBSB mm, mm/m64"},
    {Opcode::PSUBSW_MM_MMM64, "PSUBSW mm, mm/m64"},
    {Opcode::PACKSSWB_MM_MMM64, "PACKSSWB mm, mm/m64"},
    {Opcode::PMULLW_MM_MMM64, "PMULLW mm, mm/m64"},
    {Opcode::PMULHW_MM_MMM64, "PMULHW mm, mm/m64"},
    {Opcode::PMULHUW_MM_MMM64, "PMULHUW mm, mm/m64"},
    {Opcode::PMADDWD_MM_MMM64, "PMADDWD mm, mm/m64"},
    {Opcode::PMINUB_MM_MMM64, "PMINUB mm, mm/m64"},
    {Opcode::PMAXUB_MM_MMM64, "PMAXUB mm, mm/m64"},
    {Opcode::PAVGB_MM_MMM64, "PAVGB mm, mm/m64"},
    {Opcode::PAVGW_MM_MMM64, "PAVGW mm, mm/m64"},
    {Opcode::PSADBW_MM_MMM64, "PSADBW mm, mm/m64"},
    {Opcode::PSRLW_MM_IMM8, "PSRLW mm, imm8"},
    {Opcode::PSRAW_MM_IMM8, "PSRAW mm, imm8"},
    {Opcode::PSLLW_MM_IMM8, "PSLLW mm, imm8"},
    {Opcode::PMOVMSKB_R32_MM, "PMOVMSKB r32, mm"},
    {Opcode::PINSRW_MM_R32M16_IMM8, "PINSRW mm, r32/m16, imm8"},
    {Opcode::PEXTRW_R32_MM_IMM8, "PEXTRW r32, mm, imm8"},
    {Opcode::PSRLW_MM_MMM64, "PSRLW mm, mm/m64"},
    {Opcode::PSRAW_MM_MMM64, "PSRAW mm, mm/m64"},
    {Opcode::PSLLW_MM_MMM64, "PSLLW mm, mm/m64"},
    {Opcode::PSRLD_MM_MMM64, "PSRLD mm, mm/m64"},
    {Opcode::PSRAD_MM_MMM64, "PSRAD mm, mm/m64"},
    {Opcode::PSLLD_MM_MMM64, "PSLLD mm, mm/m64"},
    {Opcode::MASKMOVQ_MM_MM, "MASKMOVQ mm, mm"},
    {Opcode::MOVNTQ_M64_MM, "MOVNTQ m64, mm"},
    {Opcode::MASKMOVDQU_XMM_XMM, "MASKMOVDQU xmm, xmm"},
    {Opcode::MOVNTDQ_M128_XMM, "MOVNTDQ m128, xmm"},
    {Opcode::MOVQ2DQ_XMM_MM, "MOVQ2DQ xmm, mm"},
    {Opcode::MOVDQ2Q_MM_XMM, "MOVDQ2Q mm, xmm"},
    {Opcode::PSHUFB_MM_MMM64, "PSHUFB mm, mm/m64"},
    {Opcode::PHADDW_MM_MMM64, "PHADDW mm, mm/m64"},
    {Opcode::PHADDD_MM_MMM64, "PHADDD mm, mm/m64"},
    {Opcode::PHADDSW_MM_MMM64, "PHADDSW mm, mm/m64"},
    {Opcode::PMADDUBSW_MM_MMM64, "PMADDUBSW mm, mm/m64"},
    {Opcode::PHSUBW_MM_MMM64, "PHSUBW mm, mm/m64"},
    {Opcode::PHSUBD_MM_MMM64, "PHSUBD mm, mm/m64"},
    {Opcode::PHSUBSW_MM_MMM64, "PHSUBSW mm, mm/m64"},
    {Opcode::PSIGNB_MM_MMM64, "PSIGNB mm, mm/m64"},
    {Opcode::PSIGNW_MM_MMM64, "PSIGNW mm, mm/m64"},
    {Opcode::PSIGND_MM_MMM64, "PSIGND mm, mm/m64"},
    {Opcode::PMULHRSW_MM_MMM64, "PMULHRSW mm, mm/m64"},
    {Opcode::PABSB_MM_MMM64, "PABSB mm, mm/m64"},
    {Opcode::PABSW_MM_MMM64, "PABSW mm, mm/m64"},
    {Opcode::PABSD_MM_MMM64, "PABSD mm, mm/m64"},
    {Opcode::PALIGNR_MM_MMM64_IMM8, "PALIGNR mm, mm/m64, imm8"},
    {Opcode::MOVNTI_M32_R32, "MOVNTI m32, r32"},
    {Opcode::MOVNTI_M64_R64, "MOVNTI m64, r64"},
    {Opcode::FXRSTOR_M512, "FXRSTOR m512"},
    {Opcode::CLFLUSH_M8, "CLFLUSH m8"},
    {Opcode::CRC32_R32_RM8, "CRC32 r32, r/m8"},
    {Opcode::CRC32_R32_RM16, "CRC32 r32, r/m16"},
    {Opcode::CRC32_R32_RM32, "CRC32 r32, r/m32"},
    {Opcode::CRC32_R64_RM8, "CRC32 r64, r/m8"},
    {Opcode::CRC32_R64_RM64, "CRC32 r64, r/m64"},
    {Opcode::PSHUFW_MM_MMM64_IMM8, "PSHUFW mm, mm/m64, imm8"},
    {Opcode::PSRLD_MM_IMM8, "PSRLD mm, imm8"},
    {Opcode::PSRAD_MM_IMM8, "PSRAD mm, imm8"},
    {Opcode::PSLLD_MM_IMM8, "PSLLD mm, imm8"},
    {Opcode::PADDQ_MM_MMM64, "PADDQ mm, mm/m64"},
    {Opcode::PAND_MM_MMM64, "PAND mm, mm/m64"},
    {Opcode::POR_MM_MMM64, "POR mm, mm/m64"},
    {Opcode::PXOR_MM_MMM64, "PXOR mm, mm/m64"},
    {Opcode::PSLLQ_MM_IMM8, "PSLLQ mm, imm8"},
    {Opcode::PSRLQ_MM_IMM8, "PSRLQ mm, imm8"},
    {Opcode::PSLLQ_MM_MMM64, "PSLLQ mm, mm/m64"},
    {Opcode::PSRLQ_MM_MMM64, "PSRLQ mm, mm/m64"},
    {Opcode::PUNPCKLDQ_MM_MMM64, "PUNPCKLDQ mm, mm/m64"},
    {Opcode::PUNPCKHDQ_MM_MMM64, "PUNPCKHDQ mm, mm/m64"},
    {Opcode::PUNPCKHQDQ_MM_MMM64, "PUNPCKHQDQ mm, mm/m64"},
    {Opcode::CVTPI2PS_XMM_MMM64, "CVTPI2PS xmm, mm/m64"},
    {Opcode::CVTPI2PD_XMM_MMM64, "CVTPI2PD xmm, mm/m64"},
    {Opcode::CVTPS2PI_MM_XMMM64, "CVTPS2PI mm, xmm/m64"},
    {Opcode::CVTPD2PI_MM_XMMM128, "CVTPD2PI mm, xmm/m128"},
    {Opcode::CVTTPS2PI_MM_XMMM64, "CVTTPS2PI mm, xmm/m64"},
    {Opcode::CVTTPD2PI_MM_XMMM128, "CVTTPD2PI mm, xmm/m128"},

    // AVX/AVX2 in-lane permute, test, masked move, and wide gathers.
    {Opcode::VPERMILPS_VAR, "VPERMILPS x/ymm, x/ymm, x/ymm/m"},
    {Opcode::VPERMILPS_IMM, "VPERMILPS x/ymm, x/ymm/m, imm8"},
    {Opcode::VPERMILPD_VAR, "VPERMILPD x/ymm, x/ymm, x/ymm/m"},
    {Opcode::VPERMILPD_IMM, "VPERMILPD x/ymm, x/ymm/m, imm8"},
    {Opcode::VTESTPS, "VTESTPS x/ymm, x/ymm/m"},
    {Opcode::VTESTPD, "VTESTPD x/ymm, x/ymm/m"},
    {Opcode::VMASKMOVPS_LOAD, "VMASKMOVPS x/ymm, x/ymm, m"},
    {Opcode::VMASKMOVPS_STORE, "VMASKMOVPS m, x/ymm, x/ymm"},
    {Opcode::VMASKMOVPD_LOAD, "VMASKMOVPD x/ymm, x/ymm, m"},
    {Opcode::VMASKMOVPD_STORE, "VMASKMOVPD m, x/ymm, x/ymm"},
    {Opcode::VGATHERQPS, "VGATHERQPS xmm, vm64x/y, xmm"},
    {Opcode::VPGATHERQD, "VPGATHERQD xmm, vm64x/y, xmm"},
    {Opcode::VGATHERDPD, "VGATHERDPD x/ymm, vm32x, x/ymm"},
    {Opcode::VPGATHERDQ, "VPGATHERDQ x/ymm, vm32x, x/ymm"},
    {Opcode::VGATHERQPD, "VGATHERQPD x/ymm, vm64x/y, x/ymm"},
    {Opcode::VPGATHERQQ, "VPGATHERQQ x/ymm, vm64x/y, x/ymm"},

    // Late additions. These are named because each one exists to be
    // TOLD APART from something: ARPL from MOVSXD, FFREEP from FFREE,
    // UD0/UD1 from an ordinary decode failure, and EVEX_UNSUPPORTED from
    // corrupt bytes. A "?" in a fault log defeats the point of decoding
    // them distinctly in the first place.
    {Opcode::ARPL_RM16_R16, "ARPL r/m16, r16"},
    {Opcode::SALC, "SALC"},
    {Opcode::FFREEP_STI, "FFREEP ST(i)"},
    {Opcode::INT_1, "INT1 (ICEBP)"},
    {Opcode::UD1_R_RM, "UD1 r32, r/m32"},
    {Opcode::UD0_R_RM, "UD0 r32, r/m32"},
    {Opcode::EVEX_UNSUPPORTED, "EVEX (unsupported ISA) -> #UD"},
};

constexpr auto kOpcodeNames = [] {
    std::array<const char*, std::size(kOpcodeIdentifiers)> names{};
    for (usize i = 0; i < names.size(); ++i) {
        names[i] = kOpcodeIdentifiers[i];
    }
    for (const auto& entry : kReadableOpcodeNames) {
        names[static_cast<usize>(entry.opcode)] = entry.text;
    }
    return names;
}();

} // namespace

const char* opcode_name(Opcode op) noexcept {
    const auto i = static_cast<usize>(op);
    return i < kOpcodeNames.size() ? kOpcodeNames[i] : "?";
}


// Moved here from interpreter/ops/avx_sse_bridge.cpp (where it was
// `is_avx_scalar`) so the decoder can reject the encoding rather than letting
// it decode and fault later. See the declaration in opcodes.hpp.
bool sse_writes_only_flags(Opcode op) noexcept {
    switch (op) {
        case Opcode::COMISS_XMM_XMMM32:
        case Opcode::UCOMISS_XMM_XMMM32:
        case Opcode::COMISD_XMM_XMMM64:
        case Opcode::UCOMISD_XMM_XMMM64:
        case Opcode::PTEST_XMM_XMMM128:
            return true;
        default:
            return false;
    }
}

bool vex_l_is_reserved(Opcode op) noexcept {
    switch (op) {
        // Scalar forms are not here: their opcode column reads VEX.LIG
        // ("L ignored", Intel SDM Vol. 2A §3.1.1.2) and real silicon
        // executes them with L=1 exactly as with L=0 -- measured on an
        // i9-12900KF by tools/oracle_probe/vex_scalar_round_probe.c
        // (VROUNDSD/VROUNDSS/VADDSS/VADDSD/VSQRTSD/VCOMISD/VCMPSD/VMOVSD/
        // VMOVSS/VCVTSI2SD/VFMADD213SD/VFMADD213SS, all code=0). Listing
        // them here fabricated a #UD on an encoding hardware runs. They
        // are `vex_l_is_ignored` below, and the decoder clears VEX.L for
        // them so every consumer sees the 128-bit form.
        //
        // What remains is the VEX.128-only set, each entry's encoding
        // column reading VEX.128 (same probe: every one of these raised
        // STATUS_ILLEGAL_INSTRUCTION on silicon with L=1).
        case Opcode::INSERTPS_XMM_XMMM32_IMM8:
        case Opcode::EXTRACTPS_RM32_XMM_IMM8:
        // MASKMOVDQU has only a 128-bit encoding (Intel SDM Vol. 2,
        // VMASKMOVDQU is VEX.128.66.0F.WIG F7 -- there is no 256-bit form), so
        // L=1 is reserved here too.
        case Opcode::MASKMOVDQU_XMM_XMM:
        // The rest of the VEX.128-only set, per each instruction's operand
        // encoding table in Intel SDM Vol. 2. Three groups:
        //
        //   * Data movement between an XMM and a GPR or a 64-bit memory
        //     location (VMOVD/VMOVQ, VMOVLPS/VMOVHPS/VMOVLPD/VMOVHPD,
        //     VMOVLHPS/VMOVHLPS) -- each names a sub-128-bit quantity, so a
        //     256-bit form would have nothing to widen.
        //   * Element insert/extract (VPINSRB/W/D/Q, VPEXTRB/W/D/Q) -- the
        //     element index addresses one 128-bit register.
        //   * Fixed-width algorithms: the string compares, AES-NI, PCLMULQDQ,
        //     PHMINPOSUW and VDPPD. Their 256-bit encodings exist only under
        //     extensions this CPUID does not advertise (VAES, VPCLMULQDQ), so
        //     L=1 is #UD for this CPU. VDPPS is deliberately not here: unlike
        //     VDPPD it does have a 256-bit form.
        case Opcode::AESDECLAST_XMM_XMMM128:
        case Opcode::AESDEC_XMM_XMMM128:
        case Opcode::AESENCLAST_XMM_XMMM128:
        case Opcode::AESENC_XMM_XMMM128:
        case Opcode::AESIMC_XMM_XMMM128:
        case Opcode::AESKEYGENASSIST_XMM_XMMM128_IMM8:
        case Opcode::DPPD_XMM_XMMM128_IMM8:
        case Opcode::MOVD_RM32_XMM:
        case Opcode::MOVD_XMM_RM32:
        case Opcode::MOVHLPS_XMM_XMM:
        case Opcode::MOVHPD_M64_XMM:
        case Opcode::MOVHPD_XMM_M64:
        case Opcode::MOVHPS_M64_XMM:
        case Opcode::MOVHPS_XMM_M64:
        case Opcode::MOVLHPS_XMM_XMM:
        case Opcode::MOVLPD_M64_XMM:
        case Opcode::MOVLPD_XMM_M64:
        case Opcode::MOVLPS_M64_XMM:
        case Opcode::MOVLPS_XMM_M64:
        case Opcode::MOVQ_RM64_XMM:
        case Opcode::MOVQ_XMMM64_XMM:
        case Opcode::MOVQ_XMM_RM64:
        case Opcode::MOVQ_XMM_XMMM64:
        case Opcode::PCLMULQDQ_XMM_XMMM128_IMM8:
        case Opcode::PCMPESTRI_XMM_XMMM128_IMM8:
        case Opcode::PCMPESTRM_XMM_XMMM128_IMM8:
        case Opcode::PCMPISTRI_XMM_XMMM128_IMM8:
        case Opcode::PCMPISTRM_XMM_XMMM128_IMM8:
        case Opcode::PEXTRB_RM8_XMM_IMM8:
        case Opcode::PEXTRD_RM32_XMM_IMM8:
        case Opcode::PEXTRQ_RM64_XMM_IMM8:
        case Opcode::PEXTRW_R32_XMM_IMM8:
        case Opcode::PHMINPOSUW_XMM_XMMM128:
        case Opcode::PINSRB_XMM_RM8_IMM8:
        case Opcode::PINSRD_XMM_RM32_IMM8:
        case Opcode::PINSRQ_XMM_RM64_IMM8:
        case Opcode::PINSRW_XMM_R32M16_IMM8:
            return true;
        default:
            return false;
    }
}

bool vex_l_is_ignored(Opcode op) noexcept {
    switch (op) {
        // Intel SDM Vol. 2: every scalar SSE/AVX form is encoded VEX.LIG --
        // VADDSS is "VEX.LIG.F3.0F.WIG 58 /r", VROUNDSD "VEX.LIG.66.0F3A.WIG
        // 0B /r ib", VFMADD213SD "VEX.LIG.66.0F38.W1 A9 /r", VCVTSI2SD
        // "VEX.LIG.F2.0F.W0 2A /r", VCMPSD "VEX.LIG.F2.0F.WIG C2 /r ib" --
        // and §3.1.1.2 defines LIG as "VEX.L is ignored". Confirmed on
        // silicon (see vex_l_is_reserved above).
        case Opcode::ADDSS_XMM_XMMM32:
        case Opcode::SUBSS_XMM_XMMM32:
        case Opcode::MULSS_XMM_XMMM32:
        case Opcode::DIVSS_XMM_XMMM32:
        case Opcode::SQRTSS_XMM_XMMM32:
        case Opcode::MAXSS_XMM_XMMM32:
        case Opcode::MINSS_XMM_XMMM32:
        case Opcode::COMISS_XMM_XMMM32:
        case Opcode::UCOMISS_XMM_XMMM32:
        case Opcode::RCPSS_XMM_XMMM32:
        case Opcode::RSQRTSS_XMM_XMMM32:
        case Opcode::ADDSD_XMM_XMMM64:
        case Opcode::SUBSD_XMM_XMMM64:
        case Opcode::MULSD_XMM_XMMM64:
        case Opcode::DIVSD_XMM_XMMM64:
        case Opcode::SQRTSD_XMM_XMMM64:
        case Opcode::MAXSD_XMM_XMMM64:
        case Opcode::MINSD_XMM_XMMM64:
        case Opcode::COMISD_XMM_XMMM64:
        case Opcode::UCOMISD_XMM_XMMM64:
        case Opcode::CMPSS_XMM_XMMM32_IMM8:
        case Opcode::CMPSD_XMM_XMMM64_IMM8:
        case Opcode::MOVSS_XMM_XMMM32:
        case Opcode::MOVSS_XMMM32_XMM:
        case Opcode::MOVSD_XMM_XMMM64:
        case Opcode::MOVSD_XMMM64_XMM:
        case Opcode::CVTSS2SD_XMM_XMMM32:
        case Opcode::CVTSD2SS_XMM_XMMM64:
        case Opcode::CVTSI2SS_XMM_RM32:
        case Opcode::CVTSI2SS_XMM_RM64:
        case Opcode::CVTSI2SD_XMM_RM32:
        case Opcode::CVTSI2SD_XMM_RM64:
        case Opcode::CVTSS2SI_R32_XMMM32:
        case Opcode::CVTSS2SI_R64_XMMM32:
        case Opcode::CVTSD2SI_R32_XMMM64:
        case Opcode::CVTSD2SI_R64_XMMM64:
        case Opcode::CVTTSS2SI_R32_XMMM32:
        case Opcode::CVTTSS2SI_R64_XMMM32:
        case Opcode::CVTTSD2SI_R32_XMMM64:
        case Opcode::CVTTSD2SI_R64_XMMM64:
        case Opcode::ROUNDSS_XMM_XMMM32_IMM8:
        case Opcode::ROUNDSD_XMM_XMMM64_IMM8:
        case Opcode::VFMADD132SD_XMM_XMM_XMMM64:
        case Opcode::VFMADD132SS_XMM_XMM_XMMM32:
        case Opcode::VFMADD213SD_XMM_XMM_XMMM64:
        case Opcode::VFMADD213SS_XMM_XMM_XMMM32:
        case Opcode::VFMADD231SD_XMM_XMM_XMMM64:
        case Opcode::VFMADD231SS_XMM_XMM_XMMM32:
        case Opcode::VFMSUB132SD_XMM_XMM_XMMM64:
        case Opcode::VFMSUB132SS_XMM_XMM_XMMM32:
        case Opcode::VFMSUB213SD_XMM_XMM_XMMM64:
        case Opcode::VFMSUB213SS_XMM_XMM_XMMM32:
        case Opcode::VFMSUB231SD_XMM_XMM_XMMM64:
        case Opcode::VFMSUB231SS_XMM_XMM_XMMM32:
        case Opcode::VFNMADD132SD_XMM_XMM_XMMM64:
        case Opcode::VFNMADD132SS_XMM_XMM_XMMM32:
        case Opcode::VFNMADD213SD_XMM_XMM_XMMM64:
        case Opcode::VFNMADD213SS_XMM_XMM_XMMM32:
        case Opcode::VFNMADD231SD_XMM_XMM_XMMM64:
        case Opcode::VFNMADD231SS_XMM_XMM_XMMM32:
        case Opcode::VFNMSUB132SD_XMM_XMM_XMMM64:
        case Opcode::VFNMSUB132SS_XMM_XMM_XMMM32:
        case Opcode::VFNMSUB213SD_XMM_XMM_XMMM64:
        case Opcode::VFNMSUB213SS_XMM_XMM_XMMM32:
        case Opcode::VFNMSUB231SD_XMM_XMM_XMMM64:
        case Opcode::VFNMSUB231SS_XMM_XMM_XMMM32:
            return true;
        default:
            return false;
    }
}

bool opcode_has_no_vex_form(Opcode op) noexcept {
    switch (op) {
        // Intel SDM Vol. 2 SHA1NEXTE/SHA1MSG1/SHA1MSG2/SHA1RNDS4/SHA256RNDS2/
        // SHA256MSG1/SHA256MSG2: the only encodings are NP 0F 38/3A; there is
        // no VEX form of any SHA instruction. Silicon raises #UD on
        // `C4 E2 78 CB C1` (tools/oracle_probe/vex_scalar_round_probe.c);
        // Vitreo used to execute it as SHA256RNDS2.
        case Opcode::SHA1NEXTE_XMM_XMMM128:
        case Opcode::SHA1MSG1_XMM_XMMM128:
        case Opcode::SHA1MSG2_XMM_XMMM128:
        case Opcode::SHA1RNDS4_XMM_XMMM128_IMM8:
        case Opcode::SHA256RNDS2_XMM_XMMM128:
        case Opcode::SHA256MSG1_XMM_XMMM128:
        case Opcode::SHA256MSG2_XMM_XMMM128:
            return true;
        default:
            return false;
    }
}

// Intel SDM Vol. 2, LOCK: the prefix is legal only on this set, and only when
// the destination is a MEMORY operand -- "if the LOCK prefix is used with one
// of these instructions and the source operand is a memory operand, an
// undefined opcode exception may be generated", and on any other instruction
// it is #UD outright.
//
// Vitreo accepted it on everything, so `LOCK CMP`, `LOCK MOV` and even
// `LOCK FST m32` decoded and executed where hardware faults. That is a
// correctness gap on its own, and it also put ~1,000 encodings no guest can
// execute into the ISA matrix's delegate column.
//
// The caller checks the memory-destination half; this answers the opcode half.
bool lock_prefix_is_legal(Opcode op) noexcept {
    switch (op) {
    case Opcode::ADC_RM16_IMM16:
    case Opcode::ADC_RM16_IMM8:
    case Opcode::ADC_RM16_R16:
    case Opcode::ADC_RM32_IMM32:
    case Opcode::ADC_RM32_IMM8:
    case Opcode::ADC_RM32_R32:
    case Opcode::ADC_RM64_IMM32:
    case Opcode::ADC_RM64_IMM8:
    case Opcode::ADC_RM64_R64:
    case Opcode::ADC_RM8_IMM8:
    case Opcode::ADC_RM8_R8:
    case Opcode::ADD_RM16_IMM16:
    case Opcode::ADD_RM16_IMM8:
    case Opcode::ADD_RM16_R16:
    case Opcode::ADD_RM32_IMM32:
    case Opcode::ADD_RM32_IMM8:
    case Opcode::ADD_RM32_R32:
    case Opcode::ADD_RM64_IMM32:
    case Opcode::ADD_RM64_IMM8:
    case Opcode::ADD_RM64_R64:
    case Opcode::ADD_RM8_IMM8:
    case Opcode::ADD_RM8_R8:
    case Opcode::AND_RM16_IMM16:
    case Opcode::AND_RM16_IMM8:
    case Opcode::AND_RM16_R16:
    case Opcode::AND_RM32_IMM32:
    case Opcode::AND_RM32_IMM8:
    case Opcode::AND_RM32_R32:
    case Opcode::AND_RM64_IMM32:
    case Opcode::AND_RM64_IMM8:
    case Opcode::AND_RM64_R64:
    case Opcode::AND_RM8_IMM8:
    case Opcode::AND_RM8_R8:
    case Opcode::BTC_RM16_IMM8:
    case Opcode::BTC_RM16_R16:
    case Opcode::BTC_RM32_IMM8:
    case Opcode::BTC_RM32_R32:
    case Opcode::BTC_RM64_IMM8:
    case Opcode::BTC_RM64_R64:
    case Opcode::BTR_RM16_IMM8:
    case Opcode::BTR_RM16_R16:
    case Opcode::BTR_RM32_IMM8:
    case Opcode::BTR_RM32_R32:
    case Opcode::BTR_RM64_IMM8:
    case Opcode::BTR_RM64_R64:
    case Opcode::BTS_RM16_IMM8:
    case Opcode::BTS_RM16_R16:
    case Opcode::BTS_RM32_IMM8:
    case Opcode::BTS_RM32_R32:
    case Opcode::BTS_RM64_IMM8:
    case Opcode::BTS_RM64_R64:
    case Opcode::CMPXCHG16B_M128:
    case Opcode::CMPXCHG8B_M64:
    case Opcode::CMPXCHG_RM16_R16:
    case Opcode::CMPXCHG_RM32_R32:
    case Opcode::CMPXCHG_RM64_R64:
    case Opcode::CMPXCHG_RM8_R8:
    case Opcode::DEC_RM16:
    case Opcode::DEC_RM32:
    case Opcode::DEC_RM64:
    case Opcode::DEC_RM8:
    case Opcode::INC_RM16:
    case Opcode::INC_RM32:
    case Opcode::INC_RM64:
    case Opcode::INC_RM8:
    case Opcode::NEG_RM16:
    case Opcode::NEG_RM32:
    case Opcode::NEG_RM64:
    case Opcode::NEG_RM8:
    case Opcode::NOT_RM16:
    case Opcode::NOT_RM32:
    case Opcode::NOT_RM64:
    case Opcode::NOT_RM8:
    case Opcode::OR_RM16_IMM16:
    case Opcode::OR_RM16_IMM8:
    case Opcode::OR_RM16_R16:
    case Opcode::OR_RM32_IMM32:
    case Opcode::OR_RM32_IMM8:
    case Opcode::OR_RM32_R32:
    case Opcode::OR_RM64_IMM32:
    case Opcode::OR_RM64_IMM8:
    case Opcode::OR_RM64_R64:
    case Opcode::OR_RM8_IMM8:
    case Opcode::OR_RM8_R8:
    case Opcode::SBB_RM16_IMM16:
    case Opcode::SBB_RM16_IMM8:
    case Opcode::SBB_RM16_R16:
    case Opcode::SBB_RM32_IMM32:
    case Opcode::SBB_RM32_IMM8:
    case Opcode::SBB_RM32_R32:
    case Opcode::SBB_RM64_IMM32:
    case Opcode::SBB_RM64_IMM8:
    case Opcode::SBB_RM64_R64:
    case Opcode::SBB_RM8_IMM8:
    case Opcode::SBB_RM8_R8:
    case Opcode::SUB_RM16_IMM16:
    case Opcode::SUB_RM16_IMM8:
    case Opcode::SUB_RM16_R16:
    case Opcode::SUB_RM32_IMM32:
    case Opcode::SUB_RM32_IMM8:
    case Opcode::SUB_RM32_R32:
    case Opcode::SUB_RM64_IMM32:
    case Opcode::SUB_RM64_IMM8:
    case Opcode::SUB_RM64_R64:
    case Opcode::SUB_RM8_IMM8:
    case Opcode::SUB_RM8_R8:
    case Opcode::XADD_RM16_R16:
    case Opcode::XADD_RM32_R32:
    case Opcode::XADD_RM64_R64:
    case Opcode::XADD_RM8_R8:
    case Opcode::XCHG_RM16_R16:
    case Opcode::XCHG_RM32_R32:
    case Opcode::XCHG_RM64_R64:
    case Opcode::XCHG_RM8_R8:
    case Opcode::XOR_RM16_IMM16:
    case Opcode::XOR_RM16_IMM8:
    case Opcode::XOR_RM16_R16:
    case Opcode::XOR_RM32_IMM32:
    case Opcode::XOR_RM32_IMM8:
    case Opcode::XOR_RM32_R32:
    case Opcode::XOR_RM64_IMM32:
    case Opcode::XOR_RM64_IMM8:
    case Opcode::XOR_RM64_R64:
    case Opcode::XOR_RM8_IMM8:
    case Opcode::XOR_RM8_R8:
        return true;
    default:
        return false;
    }
}

bool opcode_rewrites_destination(Opcode op) noexcept {
    switch (op) {
    case Opcode::SHL_RM8_1:
    case Opcode::SHL_RM16_1:
    case Opcode::SHL_RM32_1:
    case Opcode::SHL_RM64_1:
    case Opcode::SHL_RM8_CL:
    case Opcode::SHL_RM16_CL:
    case Opcode::SHL_RM32_CL:
    case Opcode::SHL_RM64_CL:
    case Opcode::SHL_RM8_IMM8:
    case Opcode::SHL_RM16_IMM8:
    case Opcode::SHL_RM32_IMM8:
    case Opcode::SHL_RM64_IMM8:
    case Opcode::SHR_RM8_1:
    case Opcode::SHR_RM16_1:
    case Opcode::SHR_RM32_1:
    case Opcode::SHR_RM64_1:
    case Opcode::SHR_RM8_CL:
    case Opcode::SHR_RM16_CL:
    case Opcode::SHR_RM32_CL:
    case Opcode::SHR_RM64_CL:
    case Opcode::SHR_RM8_IMM8:
    case Opcode::SHR_RM16_IMM8:
    case Opcode::SHR_RM32_IMM8:
    case Opcode::SHR_RM64_IMM8:
    case Opcode::SAR_RM8_1:
    case Opcode::SAR_RM16_1:
    case Opcode::SAR_RM32_1:
    case Opcode::SAR_RM64_1:
    case Opcode::SAR_RM8_CL:
    case Opcode::SAR_RM16_CL:
    case Opcode::SAR_RM32_CL:
    case Opcode::SAR_RM64_CL:
    case Opcode::SAR_RM8_IMM8:
    case Opcode::SAR_RM16_IMM8:
    case Opcode::SAR_RM32_IMM8:
    case Opcode::SAR_RM64_IMM8:
    case Opcode::SHLD_RM16_R16_IMM8:
    case Opcode::SHLD_RM32_R32_IMM8:
    case Opcode::SHLD_RM64_R64_IMM8:
    case Opcode::SHLD_RM16_R16_CL:
    case Opcode::SHLD_RM32_R32_CL:
    case Opcode::SHLD_RM64_R64_CL:
    case Opcode::SHRD_RM16_R16_IMM8:
    case Opcode::SHRD_RM32_R32_IMM8:
    case Opcode::SHRD_RM64_R64_IMM8:
    case Opcode::SHRD_RM16_R16_CL:
    case Opcode::SHRD_RM32_R32_CL:
    case Opcode::SHRD_RM64_R64_CL:
    case Opcode::ROL_RM8_1:
    case Opcode::ROL_RM16_1:
    case Opcode::ROL_RM32_1:
    case Opcode::ROL_RM64_1:
    case Opcode::ROL_RM8_CL:
    case Opcode::ROL_RM16_CL:
    case Opcode::ROL_RM32_CL:
    case Opcode::ROL_RM64_CL:
    case Opcode::ROL_RM8_IMM8:
    case Opcode::ROL_RM16_IMM8:
    case Opcode::ROL_RM32_IMM8:
    case Opcode::ROL_RM64_IMM8:
    case Opcode::ROR_RM8_1:
    case Opcode::ROR_RM16_1:
    case Opcode::ROR_RM32_1:
    case Opcode::ROR_RM64_1:
    case Opcode::ROR_RM8_CL:
    case Opcode::ROR_RM16_CL:
    case Opcode::ROR_RM32_CL:
    case Opcode::ROR_RM64_CL:
    case Opcode::ROR_RM8_IMM8:
    case Opcode::ROR_RM16_IMM8:
    case Opcode::ROR_RM32_IMM8:
    case Opcode::ROR_RM64_IMM8:
    case Opcode::RCL_RM8_1:
    case Opcode::RCL_RM16_1:
    case Opcode::RCL_RM32_1:
    case Opcode::RCL_RM64_1:
    case Opcode::RCL_RM8_CL:
    case Opcode::RCL_RM16_CL:
    case Opcode::RCL_RM32_CL:
    case Opcode::RCL_RM64_CL:
    case Opcode::RCL_RM8_IMM8:
    case Opcode::RCL_RM16_IMM8:
    case Opcode::RCL_RM32_IMM8:
    case Opcode::RCL_RM64_IMM8:
    case Opcode::RCR_RM8_1:
    case Opcode::RCR_RM16_1:
    case Opcode::RCR_RM32_1:
    case Opcode::RCR_RM64_1:
    case Opcode::RCR_RM8_CL:
    case Opcode::RCR_RM16_CL:
    case Opcode::RCR_RM32_CL:
    case Opcode::RCR_RM64_CL:
    case Opcode::RCR_RM8_IMM8:
    case Opcode::RCR_RM16_IMM8:
    case Opcode::RCR_RM32_IMM8:
    case Opcode::RCR_RM64_IMM8:
        return true;
    default:
        // The rest are the instructions that take LOCK.
        return lock_prefix_is_legal(op);
    }
}

} // namespace vitreo::cpu
