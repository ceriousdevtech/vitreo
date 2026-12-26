// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// JIT vs Interpreter parity tests (32-bit mode): carry-only lazy-flag capture
//
// Fixture and shared helpers: jit_parity_fixture.hpp.

#include "jit_parity_fixture.hpp"

// ============================================================================
// Carry-only lazy-flag capture
// ============================================================================

TEST_F(JitParityTest, AddThenAdcCapturesCarry) {
    // ADD EAX,EBX overflows unsigned; ADC ECX,EDX must consume CF=1.
    check_parity({0x01, 0xD8, 0x11, 0xD1},
        [](CpuState& cpu) {
            cpu.gpr.set32(EAX, 0xFFFFFFFFu);
            cpu.gpr.set32(EBX, 1);
            cpu.gpr.set32(ECX, 10);
            cpu.gpr.set32(EDX, 5);
        });
}

TEST_F(JitParityTest, Add8ThenAdcCapturesCarry) {
    // ADD AL,BL wraps at 8 bits; ADC ECX,EDX must consume CF=1.
    check_parity({0x00, 0xD8, 0x11, 0xD1},
        [](CpuState& cpu) {
            cpu.gpr.set32(EAX, 0x000000FFu);
            cpu.gpr.set32(EBX, 1);
            cpu.gpr.set32(ECX, 10);
            cpu.gpr.set32(EDX, 5);
        });
}

TEST_F(JitParityTest, AddMovAdcCapturesCarry) {
    // The OpenSSL Comba multiply-accumulate idiom: a register-to-register MOV
    // sits between the ADD carry producer and the ADC consumer
    // (add ecx,eax; mov edi,edx; adc esi,edi). The reg-reg MOV is NZCV-neutral
    // in codegen, so the JIT's ADDS carry must survive it and feed the ADC.
    //   01 C1  add ecx,eax
    //   89 D7  mov edi,edx
    //   11 FE  adc esi,edi
    check_parity({0x01, 0xC1, 0x89, 0xD7, 0x11, 0xFE},
        [](CpuState& cpu) {
            cpu.gpr.set32(ECX, 0xFFFFFFFFu);  // ADD ECX,EAX overflows → CF=1
            cpu.gpr.set32(EAX, 1);
            cpu.gpr.set32(EDX, 7);            // MOV EDI,EDX
            cpu.gpr.set32(ESI, 100);          // ADC ESI,EDI consumes CF=1
        });
}

TEST_F(JitParityTest, AddMovAdcNoCarry) {
    // Same shape, but the ADD does not overflow → CF=0 must also survive the MOV.
    check_parity({0x01, 0xC1, 0x89, 0xD7, 0x11, 0xFE},
        [](CpuState& cpu) {
            cpu.gpr.set32(ECX, 1);           // ADD ECX,EAX → no overflow, CF=0
            cpu.gpr.set32(EAX, 2);
            cpu.gpr.set32(EDX, 7);
            cpu.gpr.set32(ESI, 100);
        });
}

TEST_F(JitParityTest, AddMovChainAdcCapturesCarry) {
    // Two chained reg-reg MOVs between ADD and ADC: NZCV must survive both.
    //   01 C1  add ecx,eax
    //   89 D7  mov edi,edx
    //   89 FB  mov ebx,edi
    //   11 DE  adc esi,ebx
    check_parity({0x01, 0xC1, 0x89, 0xD7, 0x89, 0xFB, 0x11, 0xDE},
        [](CpuState& cpu) {
            cpu.gpr.set32(ECX, 0xFFFFFFFFu);
            cpu.gpr.set32(EAX, 5);
            cpu.gpr.set32(EDX, 9);
            cpu.gpr.set32(ESI, 100);
        });
}

TEST_F(JitParityTest, AddMovImmAdcCapturesCarry) {
    // A reg,imm MOV (also NZCV-neutral) between ADD and ADC.
    //   01 C1        add ecx,eax
    //   BF 07 00 00 00  mov edi,7
    //   11 FE        adc esi,edi
    check_parity({0x01, 0xC1, 0xBF, 0x07, 0x00, 0x00, 0x00, 0x11, 0xFE},
        [](CpuState& cpu) {
            cpu.gpr.set32(ECX, 0xFFFFFFFFu);
            cpu.gpr.set32(EAX, 1);
            cpu.gpr.set32(ESI, 100);
        });
}

// (Jcc fusion after ADD -- including the unsigned B/NB conditions that map
// oppositely to SUB -- is validated against the interpreter for all 16
// conditions in JitExecTest.AddThenFusedJccMatchesInterpreterForAllConditions,
// which uses an execution harness that models the forward branch correctly.)

TEST_F(JitParityTest, SubThenSbbCapturesBorrow) {
    // SUB EAX,EBX borrows; SBB ECX,EDX must consume CF=1.
    check_parity({0x29, 0xD8, 0x19, 0xD1},
        [](CpuState& cpu) {
            cpu.gpr.set32(EAX, 3);
            cpu.gpr.set32(EBX, 5);
            cpu.gpr.set32(ECX, 10);
            cpu.gpr.set32(EDX, 5);
        });
}

TEST_F(JitParityTest, CmpThenSbbSelfMaskSelectsPointer) {
    // cmp ecx,esi; sbb eax,eax; and eax,edx -- branchless "i < n ? p : 0".
    // ecx=0 < esi=3 borrows, so EAX must end up equal to EDX.
    check_parity({0x3B, 0xCE, 0x1B, 0xC0, 0x23, 0xC2},
        [](CpuState& cpu) {
            cpu.gpr.set32(EAX, 0x12345678);
            cpu.gpr.set32(ECX, 0);
            cpu.gpr.set32(ESI, 3);
            cpu.gpr.set32(EDX, 0x2468);
        });
}

TEST_F(JitParityTest, D3DCompilerCountLoopHeaderSelectsPointer) {
    // d3dcompiler_47 loop header, side exits not taken: sete/dec/and-mem
    // between a CMP and the CMP;SBB;AND pointer select. EAX must equal EDX.
    const u32 ebp = 0x3000;
    const u32 count = 3, table = 0x2468;
    ASSERT_TRUE(m_memory->write_bytes(ebp - 0xa4, reinterpret_cast<const u8*>(&count), 4));
    ASSERT_TRUE(m_memory->write_bytes(ebp - 0xac, reinterpret_cast<const u8*>(&table), 4));
    const u8 one = 1;
    ASSERT_TRUE(m_memory->write_bytes(ebp - 0xad, &one, 1));
    check_parity({0x8B, 0xF0,                          // mov esi,eax
                  0x85, 0xF6,                          // test esi,esi
                  0x0F, 0x88, 0x0A, 0x02, 0x00, 0x00,  // js (not taken)
                  0x81, 0xFE, 0x02, 0x00, 0x0F, 0x27,  // cmp esi,0x270f0002
                  0x8B, 0xB5, 0x5C, 0xFF, 0xFF, 0xFF,  // mov esi,[ebp-0xa4]
                  0x0F, 0x94, 0xC0,                    // sete al
                  0x33, 0xFF,                          // xor edi,edi
                  0xFE, 0xC8,                          // dec al
                  0x33, 0xC9,                          // xor ecx,ecx
                  0x20, 0x85, 0x53, 0xFF, 0xFF, 0xFF,  // and [ebp-0xad],al
                  0x85, 0xF6,                          // test esi,esi
                  0x0F, 0x84, 0xE5, 0x01, 0x00, 0x00,  // je (not taken)
                  0x8B, 0x95, 0x54, 0xFF, 0xFF, 0xFF,  // mov edx,[ebp-0xac]
                  0x3B, 0xCE,                          // cmp ecx,esi
                  0x1B, 0xC0,                          // sbb eax,eax
                  0x23, 0xC2},                         // and eax,edx
        [&](CpuState& cpu) {
            cpu.gpr.set32(EAX, 5);
            cpu.gpr.set32(EBP, ebp);
        });
}

TEST_F(JitParityTest, Sub16ThenSbbCapturesBorrow) {
    // SUB AX,BX borrows at 16 bits; SBB ECX,EDX must consume CF=1.
    check_parity({0x66, 0x29, 0xD8, 0x19, 0xD1},
        [](CpuState& cpu) {
            cpu.gpr.set32(EAX, 3);
            cpu.gpr.set32(EBX, 5);
            cpu.gpr.set32(ECX, 10);
            cpu.gpr.set32(EDX, 5);
        });
}

TEST_F(JitParityTest, LogicThenAdcCapturesClearedCarry) {
    // XOR clears CF even when the previously materialized CF was set.
    check_parity({0x31, 0xC0, 0x11, 0xD1},
        [](CpuState& cpu) {
            cpu.flags.set_cf(true);
            cpu.gpr.set32(EAX, 0x12345678u);
            cpu.gpr.set32(ECX, 10);
            cpu.gpr.set32(EDX, 5);
        });
}

TEST_F(JitParityTest, Logic16ThenAdcCapturesClearedCarry) {
    // XOR AX,AX clears CF without materializing unrelated arithmetic flags.
    check_parity({0x66, 0x31, 0xC0, 0x11, 0xD1},
        [](CpuState& cpu) {
            cpu.flags.set_cf(true);
            cpu.gpr.set32(EAX, 0x12345678u);
            cpu.gpr.set32(ECX, 10);
            cpu.gpr.set32(EDX, 5);
        });
}

TEST_F(JitParityTest, ShiftThenAdcCapturesShiftedOutBit) {
    // SHL shifts bit 31 into CF; ADC must consume it.
    check_parity({0xD1, 0xE0, 0x11, 0xD1},
        [](CpuState& cpu) {
            cpu.gpr.set32(EAX, 0x80000000u);
            cpu.gpr.set32(ECX, 10);
            cpu.gpr.set32(EDX, 5);
        });
}

TEST_F(JitParityTest, IncPreservesPendingCompareCarry) {
    // CMP sets CF=1; INC must preserve it; ADC then consumes it.
    check_parity({0x39, 0xD8, 0x41, 0x11, 0xD2},
        [](CpuState& cpu) {
            cpu.gpr.set32(EAX, 3);
            cpu.gpr.set32(EBX, 5);
            cpu.gpr.set32(ECX, 7);
            cpu.gpr.set32(EDX, 10);
        });
}

TEST_F(JitParityTest, ChainedAdcCapturesPreviousAdcCarry) {
    // First ADC wraps and sets CF; the second ADC must consume that lazy CF.
    check_parity({0x11, 0xD1, 0x11, 0xD1},
        [](CpuState& cpu) {
            cpu.flags.set_cf(true);
            cpu.gpr.set32(ECX, 0xFFFFFFFFu);
            cpu.gpr.set32(EDX, 0);
        });
}

TEST_F(JitParityTest, ChainedSbbCapturesPreviousSbbBorrow) {
    // First SBB borrows; the second SBB must consume that lazy CF.
    check_parity({0x19, 0xD1, 0x19, 0xD1},
        [](CpuState& cpu) {
            cpu.flags.set_cf(true);
            cpu.gpr.set32(ECX, 0);
            cpu.gpr.set32(EDX, 0);
        });
}

TEST_F(JitParityTest, MulThenAdcCapturesSetCarry) {
    // MUL EBX produces a nonzero high half; ADC ECX,0 must consume CF=1.
    check_parity({0xF7, 0xE3, 0x83, 0xD1, 0x00},
        [](CpuState& cpu) {
            cpu.gpr.set32(EAX, 0xFFFFFFFFu);
            cpu.gpr.set32(EBX, 2);
            cpu.gpr.set32(ECX, 10);
        });
}

TEST_F(JitParityTest, MulThenAdcCapturesClearCarry) {
    // MUL EBX fits in EAX; ADC ECX,0 must consume CF=0.
    check_parity({0xF7, 0xE3, 0x83, 0xD1, 0x00},
        [](CpuState& cpu) {
            cpu.gpr.set32(EAX, 3);
            cpu.gpr.set32(EBX, 7);
            cpu.gpr.set32(ECX, 10);
        });
}

TEST_F(JitParityTest, SbbZeroImmediatePreservesBorrowContract) {
    for (bool carry : {false, true}) {
        for (u32 value : {0u, 1u, 0x80000000u, 0xFFFFFFFFu}) {
            check_parity({0x83, 0xD9, 0x00},  // sbb ecx,0
                [=](CpuState& cpu) {
                    cpu.flags.set_cf(carry);
                    cpu.gpr.set32(ECX, value);
                });
        }
    }
}

TEST_F(JitParityTest, AdcSbbZeroImmediatePreservesAuxCarryAndMemoryForms) {
    const struct {
        std::vector<u8> code;
        u8 base_reg;
    } cases[] = {
        {{0x83, 0xD1, 0x00}, ECX},                    // adc ecx,0
        {{0x81, 0xD1, 0, 0, 0, 0}, ECX},             // adc ecx,imm32(0)
        {{0x83, 0xD9, 0x00}, ECX},                    // sbb ecx,0
        {{0x81, 0xD9, 0, 0, 0, 0}, ECX},             // sbb ecx,imm32(0)
        {{0x83, 0x16, 0x00}, ESI},                    // adc dword [esi],0
        {{0x83, 0x1F, 0x00}, EDI},                    // sbb dword [edi],0
    };
    for (const auto& c : cases) {
        for (bool carry : {false, true}) {
            for (u32 value : {0x0Fu, 0x10u, 0xFFFFFFFFu}) {
                ASSERT_TRUE(m_memory->write_u32(0x2000, value).is_ok());
                check_parity(c.code.data(), c.code.size(),
                    [=](CpuState& cpu) {
                        cpu.flags.set_cf(carry);
                        cpu.gpr.set32(c.base_reg, c.base_reg == ECX
                            ? value : 0x2000u);
                    },
                    true, false, false, true);
            }
        }
    }
}

// ============================================================================
// XCHG between a flag producer and a carry consumer
//
// Intel SDM Vol. 2B XCHG: "Flags Affected: None", for every form. The memory
// forms are lowered as a host call, so the carry of the SUB has to be carried
// over that call. Expected values below are worked out from the SDM (SUB:
// CF = borrow; ADC: DEST + SRC + CF; SBB: DEST - (SRC + CF)), not from a run.
// ============================================================================

namespace {

// Runs `code` through the JIT alone so the result can be held against values
// derived from the manual rather than against the interpreter.
CpuState run_jit_only(GuestMemory& memory, std::initializer_list<u8> code,
                      const std::function<void(CpuState&)>& setup) {
    std::vector<u8> bytes(code);
    EXPECT_TRUE(memory.write_bytes(0x1000, bytes.data(), bytes.size()));
    BasicBlock block;
    block.start_addr = 0x1000;
    MemoryByteReader reader(bytes.data(), bytes.size());
    while (reader.remaining() > 0) {
        DecodedInstruction inst;
        if (decode_instruction(reader, DecodeMode::Mode32, inst) !=
            DecodeError::Success) {
            break;
        }
        block.instructions.push_back(inst);
    }
    block.byte_length = static_cast<u32>(reader.position());
    block.instruction_count = static_cast<u32>(block.instructions.size());

    CpuState cpu;
    cpu.init_protected_mode();
    cpu.gpr.set32(ESP, 0x10000);
    cpu.rip = 0x1000;
    setup(cpu);
    JitCompiler jit(memory);
    CompiledBlock* compiled = jit.compile(block);
    EXPECT_NE(compiled, nullptr);
    if (compiled == nullptr) return cpu;
    EXPECT_EQ(test::execute_like_dispatcher(jit, *compiled, cpu),
              JitExecResult::Continue);
    cpu.materialize_lazy_flags();
    return cpu;
}

}  // namespace

TEST_F(JitParityTest, SubThenXchgMem16ThenAdcKeepsBorrow) {
    // SUB EDX,0xAB97E89E ; XCHG [ESP-0x7FF],DX ; ADC EDI,3
    const std::initializer_list<u8> code = {
        0x81, 0xEA, 0x9E, 0xE8, 0x97, 0xAB,
        0x66, 0x87, 0x94, 0x24, 0x01, 0xF8, 0xFF, 0xFF,
        0x81, 0xD7, 0x03, 0x00, 0x00, 0x00};
    const auto setup = [](CpuState& cpu) {
        cpu.gpr.set32(EDX, 0x8916D68Fu);
        cpu.gpr.set32(EDI, 0x1000u);
    };
    ASSERT_TRUE(m_memory->write_u16(0xF801, 0x16D6).is_ok());
    check_parity(code, setup);

    ASSERT_TRUE(m_memory->write_u16(0xF801, 0x16D6).is_ok());
    const CpuState cpu = run_jit_only(*m_memory, code, setup);
    // 0x8916D68F - 0xAB97E89E borrows: EDX = 0xDD7EEDF1, CF = 1.
    EXPECT_EQ(cpu.gpr.get32(EDX), 0xDD7E16D6u);  // DX took the memory word
    u16 stored = 0;
    ASSERT_TRUE(m_memory->read_bytes(0xF801, reinterpret_cast<u8*>(&stored), 2));
    EXPECT_EQ(stored, 0xEDF1u);
    EXPECT_EQ(cpu.gpr.get32(EDI), 0x1004u);      // 0x1000 + 3 + CF
    EXPECT_FALSE(cpu.flags.cf());
    EXPECT_FALSE(cpu.flags.zf());
}

TEST_F(JitParityTest, SubThenXchgMem32ThenAdcKeepsBorrow) {
    // SUB EDX,0xAB97E89E ; XCHG [ESP-0x800],EDX ; ADC EDI,3
    const std::initializer_list<u8> code = {
        0x81, 0xEA, 0x9E, 0xE8, 0x97, 0xAB,
        0x87, 0x94, 0x24, 0x00, 0xF8, 0xFF, 0xFF,
        0x81, 0xD7, 0x03, 0x00, 0x00, 0x00};
    const auto setup = [](CpuState& cpu) {
        cpu.gpr.set32(EDX, 0x8916D68Fu);
        cpu.gpr.set32(EDI, 0x1000u);
    };
    ASSERT_TRUE(m_memory->write_u32(0xF800, 0x11223344u).is_ok());
    check_parity(code, setup);

    ASSERT_TRUE(m_memory->write_u32(0xF800, 0x11223344u).is_ok());
    const CpuState cpu = run_jit_only(*m_memory, code, setup);
    EXPECT_EQ(cpu.gpr.get32(EDX), 0x11223344u);
    u32 stored = 0;
    ASSERT_TRUE(m_memory->read_bytes(0xF800, reinterpret_cast<u8*>(&stored), 4));
    EXPECT_EQ(stored, 0xDD7EEDF1u);
    EXPECT_EQ(cpu.gpr.get32(EDI), 0x1004u);
    EXPECT_FALSE(cpu.flags.cf());
}

TEST_F(JitParityTest, SubThenXchgMem32ThenSbbKeepsBorrow) {
    // SUB EDX,0xAB97E89E ; XCHG [ESP-0x800],EDX ; SBB EDI,3
    const std::initializer_list<u8> code = {
        0x81, 0xEA, 0x9E, 0xE8, 0x97, 0xAB,
        0x87, 0x94, 0x24, 0x00, 0xF8, 0xFF, 0xFF,
        0x81, 0xDF, 0x03, 0x00, 0x00, 0x00};
    const auto setup = [](CpuState& cpu) {
        cpu.gpr.set32(EDX, 0x8916D68Fu);
        cpu.gpr.set32(EDI, 0x1000u);
    };
    check_parity(code, setup);
    const CpuState cpu = run_jit_only(*m_memory, code, setup);
    EXPECT_EQ(cpu.gpr.get32(EDI), 0x0FFCu);      // 0x1000 - (3 + CF)
    EXPECT_FALSE(cpu.flags.cf());
}

TEST_F(JitParityTest, CmpThenXchgMem16ThenAdcWithoutBorrow) {
    // The no-borrow side: SUB EDX,1 ; XCHG [ESP-0x7FF],DX ; ADC EDI,3
    const std::initializer_list<u8> code = {
        0x83, 0xEA, 0x01,
        0x66, 0x87, 0x94, 0x24, 0x01, 0xF8, 0xFF, 0xFF,
        0x81, 0xD7, 0x03, 0x00, 0x00, 0x00};
    const auto setup = [](CpuState& cpu) {
        cpu.gpr.set32(EDX, 0x8916D68Fu);
        cpu.gpr.set32(EDI, 0x1000u);
    };
    check_parity(code, setup);
    const CpuState cpu = run_jit_only(*m_memory, code, setup);
    EXPECT_EQ(cpu.gpr.get32(EDI), 0x1003u);      // CF = 0
}

// XCHG r/m8, r8 with a memory operand is a host call as well, and writes no
// flag (Intel SDM Vol. 2 XCHG, "Flags Affected: None"), so the flags of the
// instruction before it must reach the one after it.
TEST_F(JitParityTest, SubThenXchgMem8ThenAdcKeepsBorrow) {
    // SUB EDX,0xAB97E89E ; XCHG [ESP-0x800],DL ; ADC EDI,3
    const std::initializer_list<u8> code = {
        0x81, 0xEA, 0x9E, 0xE8, 0x97, 0xAB,
        0x86, 0x94, 0x24, 0x00, 0xF8, 0xFF, 0xFF,
        0x81, 0xD7, 0x03, 0x00, 0x00, 0x00};
    const auto setup = [](CpuState& cpu) {
        cpu.gpr.set32(EDX, 0x8916D68Fu);
        cpu.gpr.set32(EDI, 0x1000u);
    };
    ASSERT_TRUE(m_memory->write_u8(0xF800, 0x5C).is_ok());
    check_parity(code, setup);

    ASSERT_TRUE(m_memory->write_u8(0xF800, 0x5C).is_ok());
    const CpuState cpu = run_jit_only(*m_memory, code, setup);
    // 0x8916D68F - 0xAB97E89E borrows: EDX = 0xDD7EEDF1, CF = 1.
    EXPECT_EQ(cpu.gpr.get32(EDX), 0xDD7EED5Cu);  // DL took the memory byte
    u8 stored = 0;
    ASSERT_TRUE(m_memory->read_bytes(0xF800, &stored, 1));
    EXPECT_EQ(stored, 0xF1u);
    EXPECT_EQ(cpu.gpr.get32(EDI), 0x1004u);      // 0x1000 + 3 + CF
}

TEST_F(JitParityTest, SubThenXchgMem8HighThenAdcKeepsBorrow) {
    // SUB EDX,0xAB97E89E ; XCHG [ESP-0x800],DH ; ADC EDI,3
    const std::initializer_list<u8> code = {
        0x81, 0xEA, 0x9E, 0xE8, 0x97, 0xAB,
        0x86, 0xB4, 0x24, 0x00, 0xF8, 0xFF, 0xFF,
        0x81, 0xD7, 0x03, 0x00, 0x00, 0x00};
    const auto setup = [](CpuState& cpu) {
        cpu.gpr.set32(EDX, 0x8916D68Fu);
        cpu.gpr.set32(EDI, 0x1000u);
    };
    ASSERT_TRUE(m_memory->write_u8(0xF800, 0x5C).is_ok());
    check_parity(code, setup);

    ASSERT_TRUE(m_memory->write_u8(0xF800, 0x5C).is_ok());
    const CpuState cpu = run_jit_only(*m_memory, code, setup);
    EXPECT_EQ(cpu.gpr.get32(EDX), 0xDD7E5CF1u);  // DH took the memory byte
    u8 stored = 0;
    ASSERT_TRUE(m_memory->read_bytes(0xF800, &stored, 1));
    EXPECT_EQ(stored, 0xEDu);
    EXPECT_EQ(cpu.gpr.get32(EDI), 0x1004u);
}

TEST_F(JitParityTest, DecThenXchgMem8ThenSetccReadsTheDecFlags) {
    // DEC EDX ; XCHG [ESP-0x800],DH ; SETG AL ; SETE BL
    // 0x4E26C036 - 1 is positive and non-zero: ZF = 0, SF = OF = 0, so
    // "greater" holds and "equal" does not.
    const std::initializer_list<u8> code = {
        0x4A,
        0x86, 0xB4, 0x24, 0x00, 0xF8, 0xFF, 0xFF,
        0x0F, 0x9F, 0xC0,
        0x0F, 0x94, 0xC3};
    const auto setup = [](CpuState& cpu) {
        cpu.gpr.set32(EDX, 0x4E26C036u);
        cpu.gpr.set32(EAX, 0u);
        cpu.gpr.set32(EBX, 0xFFu);
    };
    ASSERT_TRUE(m_memory->write_u8(0xF800, 0x61).is_ok());
    check_parity(code, setup);

    ASSERT_TRUE(m_memory->write_u8(0xF800, 0x61).is_ok());
    const CpuState cpu = run_jit_only(*m_memory, code, setup);
    EXPECT_EQ(cpu.gpr.get32(EDX), 0x4E266135u);
    EXPECT_EQ(cpu.gpr.get32(EAX) & 0xFFu, 1u);
    EXPECT_EQ(cpu.gpr.get32(EBX) & 0xFFu, 0u);
    EXPECT_FALSE(cpu.flags.zf());
}

// ============================================================================
// SUB r,r (CF = 0) feeding SBB EAX,imm32 after an earlier NEG left CF = 1
// ============================================================================

TEST_F(JitParityTest, SubSameRegThenSbbEaxImm32UsesTheSubBorrow) {
    // INC EAX ; BTR DX,0x3C ; NEG DX ; NEG EAX ; XCHG DL,CL ; SUB EDX,EDX ;
    // SBB EAX,0xE23979AF
    const std::initializer_list<u8> code = {
        0x40,
        0x66, 0x0F, 0xBA, 0xF2, 0x3C,
        0x66, 0xF7, 0xDA,
        0xF7, 0xD8,
        0x86, 0xCA,
        0x2B, 0xD2,
        0x1D, 0xAF, 0x79, 0x39, 0xE2};
    const auto setup = [](CpuState& cpu) {
        cpu.gpr.set32(EAX, 0x1E5A08F1u);
        cpu.gpr.set32(ECX, 0x4214220Eu);
        cpu.gpr.set32(EDX, 0x00009808u);
    };
    check_parity(code, setup);
    const CpuState cpu = run_jit_only(*m_memory, code, setup);
    // NEG EAX -> 0xE1A5F70E with CF = 1; SUB EDX,EDX then clears CF, so the
    // SBB subtracts 0xE23979AF alone: 0xFF6C7D5F, with a borrow out.
    EXPECT_EQ(cpu.gpr.get32(EAX), 0xFF6C7D5Fu);
    EXPECT_EQ(cpu.gpr.get32(EDX), 0u);
    EXPECT_EQ(cpu.gpr.get32(ECX), 0x421422F8u);
    EXPECT_TRUE(cpu.flags.cf());
    EXPECT_TRUE(cpu.flags.sf());
    EXPECT_FALSE(cpu.flags.zf());
    EXPECT_FALSE(cpu.flags.of());
}

TEST_F(JitParityTest, NegThenSubSameRegThenSbbEaxImm32) {
    // NEG EAX ; SUB EDX,EDX ; SBB EAX,0xE23979AF
    const std::initializer_list<u8> code = {
        0xF7, 0xD8, 0x2B, 0xD2, 0x1D, 0xAF, 0x79, 0x39, 0xE2};
    const auto setup = [](CpuState& cpu) {
        cpu.gpr.set32(EAX, 0x1E5A08F2u);
        cpu.gpr.set32(EDX, 0x0000770Eu);
    };
    check_parity(code, setup);
    const CpuState cpu = run_jit_only(*m_memory, code, setup);
    EXPECT_EQ(cpu.gpr.get32(EAX), 0xFF6C7D5Fu);
    EXPECT_TRUE(cpu.flags.cf());
}

TEST_F(JitParityTest, NegThenSubSameRegThenAdcEaxImm32) {
    // NEG EAX ; SUB EDX,EDX ; ADC EAX,0x10 -- CF = 0 going into the ADC.
    const std::initializer_list<u8> code = {
        0xF7, 0xD8, 0x2B, 0xD2, 0x15, 0x10, 0x00, 0x00, 0x00};
    const auto setup = [](CpuState& cpu) {
        cpu.gpr.set32(EAX, 0x1E5A08F2u);
        cpu.gpr.set32(EDX, 0x0000770Eu);
    };
    check_parity(code, setup);
    const CpuState cpu = run_jit_only(*m_memory, code, setup);
    EXPECT_EQ(cpu.gpr.get32(EAX), 0xE1A5F71Eu);  // 0xE1A5F70E + 0x10 + 0
}
