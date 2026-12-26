// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_ntdll_ext_unwind_saves.cpp
/// @brief Unit tests for ntdll extended functions (WIN32-086): RtlVirtualUnwind register-save and chain-info handling

#include "ntdll_ext_test_fixture.hpp"

#include <vector>

TEST_F(NtdllExtTest, RtlVirtualUnwindRestoresSaveXmm128) {
    // Learn x64 EH: UWOP_SAVE_XMM128 saves "all 128 bits of a nonvolatile XMM
    // register" at a 16-scaled offset from the frame base. Unwinding restores
    // it into CONTEXT.Xmm<n> and does not change RSP.
    const auto exports = make_ntdll_ext_exports(mgr);
    const auto unwind = std::find_if(
        exports.entries.begin(), exports.entries.end(),
        [](const ExportEntry& candidate) {
            return candidate.name == "RtlVirtualUnwind";
        });
    ASSERT_NE(unwind, exports.entries.end());

    GuestMemory memory;
    constexpr GuestAddr kImage = 0x10000;
    constexpr GuestAddr kCtx = 0x20000;
    constexpr GuestAddr kStack = 0x30000;
    ASSERT_TRUE(memory.map_region(
        kImage, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(
        kCtx, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(
        kStack, 0x1000, MemoryProtection::ReadWrite).is_ok());

    constexpr GuestAddr kFunc = kImage + 0x200;
    constexpr GuestAddr kUnwind = kImage + 0x300;
    constexpr u32 kBeginRva = 0x400;
    ASSERT_TRUE(memory.write_u32(kFunc + 0, kBeginRva).is_ok());
    ASSERT_TRUE(memory.write_u32(kFunc + 4, kBeginRva + 0x80).is_ok());
    ASSERT_TRUE(memory.write_u32(kFunc + 8, 0x300).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 0, 0x01).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 1, 16).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 2, 3).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 3, 0).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 4, 16).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 5, (6u << 4) | 8u).is_ok()); // SAVE_XMM128 xmm6
    ASSERT_TRUE(memory.write_u16(kUnwind + 6, 2).is_ok());             // offset/16
    ASSERT_TRUE(memory.write_u8(kUnwind + 8, 8).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 9, (1u << 4) | 2u).is_ok()); // ALLOC 16

    constexpr GuestAddr kCallerRip = 0x14000ABCDull;
    constexpr GuestAddr kFrameRsp = kStack + 0x100;
    constexpr u64 kXmm6Lo = 0x0123456789ABCDEFull;
    constexpr u64 kXmm6Hi = 0xFEDCBA9876543210ull;
    ASSERT_TRUE(memory.write_u64(kFrameRsp + 16, kCallerRip).is_ok());
    ASSERT_TRUE(memory.write_u64(kFrameRsp + 32, kXmm6Lo).is_ok());
    ASSERT_TRUE(memory.write_u64(kFrameRsp + 40, kXmm6Hi).is_ok());
    ASSERT_TRUE(memory.write_u64(kCtx + 0x98, kFrameRsp).is_ok());

    constexpr GuestAddr kHandlerData = kCtx + 0x600;
    constexpr GuestAddr kEstablisher = kCtx + 0x608;
    cpu::CpuState cpu;
    cpu.init_long_mode();
    cpu.gpr.rsp = kStack + 0x800;
    cpu.gpr.rcx = 0;
    cpu.gpr.rdx = kImage;
    cpu.gpr.r8 = kImage + kBeginRva + 0x20;
    cpu.gpr.r9 = kFunc;
    ASSERT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x28, kCtx).is_ok());
    ASSERT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x30, kHandlerData).is_ok());
    ASSERT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x38, kEstablisher).is_ok());
    ASSERT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x40, 0).is_ok());

    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);
    unwind->handler(marshaler);
    EXPECT_EQ(memory.read_u64(kCtx + 0xF8).value(), kCallerRip);
    EXPECT_EQ(memory.read_u64(kCtx + 0x98).value(), kFrameRsp + 24);
    // CONTEXT.Xmm6 = FltSave.XmmRegisters[6] at 0x1A0 + 6 * 16 (winnt.h).
    EXPECT_EQ(memory.read_u64(kCtx + 0x200).value(), kXmm6Lo);
    EXPECT_EQ(memory.read_u64(kCtx + 0x208).value(), kXmm6Hi);
}

TEST_F(NtdllExtTest, RtlVirtualUnwindPushMachframeRestoresRipAndRsp) {
    // Learn x64 EH, UWOP_PUSH_MACHFRAME (op info 0): RIP at [RSP], old RSP
    // at [RSP+24]. The machine frame supplies both, so no return address is
    // popped after it.
    const auto exports = make_ntdll_ext_exports(mgr);
    const auto unwind = std::find_if(
        exports.entries.begin(), exports.entries.end(),
        [](const ExportEntry& candidate) {
            return candidate.name == "RtlVirtualUnwind";
        });
    ASSERT_NE(unwind, exports.entries.end());

    GuestMemory memory;
    constexpr GuestAddr kImage = 0x10000;
    constexpr GuestAddr kCtx = 0x20000;
    constexpr GuestAddr kStack = 0x30000;
    ASSERT_TRUE(memory.map_region(
        kImage, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(
        kCtx, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(
        kStack, 0x1000, MemoryProtection::ReadWrite).is_ok());

    constexpr GuestAddr kFunc = kImage + 0x200;
    constexpr GuestAddr kUnwind = kImage + 0x300;
    constexpr u32 kBeginRva = 0x400;
    ASSERT_TRUE(memory.write_u32(kFunc + 0, kBeginRva).is_ok());
    ASSERT_TRUE(memory.write_u32(kFunc + 4, kBeginRva + 0x80).is_ok());
    ASSERT_TRUE(memory.write_u32(kFunc + 8, 0x300).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 0, 0x01).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 1, 4).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 2, 2).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 3, 0).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 4, 4).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 5, (3u << 4) | 2u).is_ok()); // ALLOC 32
    ASSERT_TRUE(memory.write_u8(kUnwind + 6, 0).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 7, (0u << 4) | 10u).is_ok()); // MACHFRAME

    constexpr GuestAddr kFrameRsp = kStack + 0x100;
    constexpr GuestAddr kInterruptedRip = 0x140005555ull;
    constexpr GuestAddr kInterruptedRsp = kStack + 0x700;
    // Machine frame sits right above the 32-byte allocation.
    ASSERT_TRUE(memory.write_u64(kFrameRsp + 32 + 0, kInterruptedRip).is_ok());
    ASSERT_TRUE(memory.write_u64(kFrameRsp + 32 + 24, kInterruptedRsp).is_ok());
    ASSERT_TRUE(memory.write_u64(kCtx + 0x98, kFrameRsp).is_ok());

    constexpr GuestAddr kHandlerData = kCtx + 0x600;
    constexpr GuestAddr kEstablisher = kCtx + 0x608;
    cpu::CpuState cpu;
    cpu.init_long_mode();
    cpu.gpr.rsp = kStack + 0x800;
    cpu.gpr.rcx = 0;
    cpu.gpr.rdx = kImage;
    cpu.gpr.r8 = kImage + kBeginRva + 0x20;
    cpu.gpr.r9 = kFunc;
    ASSERT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x28, kCtx).is_ok());
    ASSERT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x30, kHandlerData).is_ok());
    ASSERT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x38, kEstablisher).is_ok());
    ASSERT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x40, 0).is_ok());

    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);
    unwind->handler(marshaler);
    EXPECT_EQ(memory.read_u64(kCtx + 0xF8).value(), kInterruptedRip);
    EXPECT_EQ(memory.read_u64(kCtx + 0x98).value(), kInterruptedRsp);
}

TEST_F(NtdllExtTest, RtlVirtualUnwindSaveNonvolIsRelativeToFrameBase) {
    // Learn x64 EH: with a frame register, an offset-taking code is relative
    // to FP - 16 * FrameOffset, not to RSP. Here RSP has moved 0x40 below
    // the fixed allocation (alloca) after the prolog.
    const auto exports = make_ntdll_ext_exports(mgr);
    const auto unwind = std::find_if(
        exports.entries.begin(), exports.entries.end(),
        [](const ExportEntry& candidate) {
            return candidate.name == "RtlVirtualUnwind";
        });
    ASSERT_NE(unwind, exports.entries.end());

    GuestMemory memory;
    constexpr GuestAddr kImage = 0x10000;
    constexpr GuestAddr kCtx = 0x20000;
    constexpr GuestAddr kStack = 0x30000;
    ASSERT_TRUE(memory.map_region(
        kImage, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(
        kCtx, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(
        kStack, 0x1000, MemoryProtection::ReadWrite).is_ok());

    // Prolog: push rbp (1); sub rsp,0x20 (5); lea rbp,[rsp] (9);
    //         mov [rbp+0x10],rsi (13)
    constexpr GuestAddr kFunc = kImage + 0x200;
    constexpr GuestAddr kUnwind = kImage + 0x300;
    constexpr u32 kBeginRva = 0x400;
    ASSERT_TRUE(memory.write_u32(kFunc + 0, kBeginRva).is_ok());
    ASSERT_TRUE(memory.write_u32(kFunc + 4, kBeginRva + 0x80).is_ok());
    ASSERT_TRUE(memory.write_u32(kFunc + 8, 0x300).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 0, 0x01).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 1, 13).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 2, 5).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 3, 5).is_ok()); // RBP, offset 0
    ASSERT_TRUE(memory.write_u8(kUnwind + 4, 13).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 5, (6u << 4) | 4u).is_ok()); // SAVE_NONVOL rsi
    ASSERT_TRUE(memory.write_u16(kUnwind + 6, 0x10 / 8).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 8, 9).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 9, 3u).is_ok());            // SET_FPREG
    ASSERT_TRUE(memory.write_u8(kUnwind + 10, 5).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 11, (3u << 4) | 2u).is_ok()); // ALLOC 32
    ASSERT_TRUE(memory.write_u8(kUnwind + 12, 1).is_ok());
    ASSERT_TRUE(memory.write_u8(kUnwind + 13, (5u << 4) | 0u).is_ok()); // PUSH rbp

    constexpr GuestAddr kFrameBase = kStack + 0x200;  // RBP == fixed alloc base
    constexpr GuestAddr kCurrentRsp = kFrameBase - 0x40;
    constexpr u64 kSavedRsi = 0x5151515151515151ull;
    constexpr u64 kCallerRbp = 0x6262626262626262ull;
    constexpr GuestAddr kCallerRip = 0x140007777ull;
    ASSERT_TRUE(memory.write_u64(kFrameBase + 0x10, kSavedRsi).is_ok());
    ASSERT_TRUE(memory.write_u64(kCurrentRsp + 0x10, 0xBADBADBADull).is_ok());
    ASSERT_TRUE(memory.write_u64(kFrameBase + 0x20, kCallerRbp).is_ok());
    ASSERT_TRUE(memory.write_u64(kFrameBase + 0x28, kCallerRip).is_ok());
    ASSERT_TRUE(memory.write_u64(kCtx + 0x98, kCurrentRsp).is_ok());
    ASSERT_TRUE(memory.write_u64(kCtx + 0xA0, kFrameBase).is_ok());

    constexpr GuestAddr kHandlerData = kCtx + 0x600;
    constexpr GuestAddr kEstablisher = kCtx + 0x608;
    cpu::CpuState cpu;
    cpu.init_long_mode();
    cpu.gpr.rsp = kStack + 0x800;
    cpu.gpr.rcx = 0;
    cpu.gpr.rdx = kImage;
    cpu.gpr.r8 = kImage + kBeginRva + 0x40;
    cpu.gpr.r9 = kFunc;
    ASSERT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x28, kCtx).is_ok());
    ASSERT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x30, kHandlerData).is_ok());
    ASSERT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x38, kEstablisher).is_ok());
    ASSERT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x40, 0).is_ok());

    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);
    unwind->handler(marshaler);
    EXPECT_EQ(memory.read_u64(kCtx + 0xA8).value(), kSavedRsi);
    EXPECT_EQ(memory.read_u64(kCtx + 0xA0).value(), kCallerRbp);
    EXPECT_EQ(memory.read_u64(kCtx + 0xF8).value(), kCallerRip);
    EXPECT_EQ(memory.read_u64(kCtx + 0x98).value(), kFrameBase + 0x30);
    EXPECT_EQ(memory.read_u64(kEstablisher).value(), kFrameBase);
}

TEST_F(NtdllExtTest, RtlVirtualUnwindFollowsChainInfoToPrimaryHandler) {
    // Learn x64 EH: UNW_FLAG_CHAININFO ends with a RUNTIME_FUNCTION for
    // the primary UNWIND_INFO. The language handler is on the primary;
    // popping RIP on the chained node skips the catcher.
    const auto exports = make_ntdll_ext_exports(mgr);
    const auto unwind = std::find_if(
        exports.entries.begin(), exports.entries.end(),
        [](const ExportEntry& candidate) {
            return candidate.name == "RtlVirtualUnwind";
        });
    ASSERT_NE(unwind, exports.entries.end());

    GuestMemory memory;
    constexpr GuestAddr kImage = 0x10000;
    constexpr GuestAddr kCtx = 0x20000;
    constexpr GuestAddr kStack = 0x30000;
    ASSERT_TRUE(memory.map_region(
        kImage, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(
        kCtx, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(
        kStack, 0x1000, MemoryProtection::ReadWrite).is_ok());

    constexpr GuestAddr kChainFunc = kImage + 0x200;
    constexpr GuestAddr kPrimaryUnwind = kImage + 0x300;
    constexpr GuestAddr kChainUnwind = kImage + 0x340;
    constexpr u32 kPrimaryBegin = 0x400;
    constexpr u32 kChainBegin = 0x450;
    constexpr u32 kHandlerRva = 0x600;
    constexpr u32 kFuncInfoRva = 0x700;

    ASSERT_TRUE(memory.write_u32(kChainFunc + 0, kChainBegin).is_ok());
    ASSERT_TRUE(memory.write_u32(kChainFunc + 4, kChainBegin + 0x30).is_ok());
    ASSERT_TRUE(memory.write_u32(kChainFunc + 8, 0x340).is_ok());

    // Primary: PUSH RBP + EHANDLER. Version 1, flags=1 → 0x09.
    ASSERT_TRUE(memory.write_u8(kPrimaryUnwind + 0, 0x09).is_ok());
    ASSERT_TRUE(memory.write_u8(kPrimaryUnwind + 1, 4).is_ok());
    ASSERT_TRUE(memory.write_u8(kPrimaryUnwind + 2, 1).is_ok());
    ASSERT_TRUE(memory.write_u8(kPrimaryUnwind + 3, 0).is_ok());
    ASSERT_TRUE(memory.write_u8(kPrimaryUnwind + 4, 4).is_ok());
    ASSERT_TRUE(memory.write_u8(kPrimaryUnwind + 5, (5u << 4) | 0u).is_ok());
    ASSERT_TRUE(memory.write_u16(kPrimaryUnwind + 6, 0).is_ok());
    ASSERT_TRUE(memory.write_u32(kPrimaryUnwind + 8, kHandlerRva).is_ok());
    ASSERT_TRUE(memory.write_u32(kPrimaryUnwind + 12, kFuncInfoRva).is_ok());

    // Chained fragment: ALLOC_SMALL 16 + CHAININFO. Version 1, flags=4 → 0x21.
    ASSERT_TRUE(memory.write_u8(kChainUnwind + 0, 0x21).is_ok());
    ASSERT_TRUE(memory.write_u8(kChainUnwind + 1, 8).is_ok());
    ASSERT_TRUE(memory.write_u8(kChainUnwind + 2, 1).is_ok());
    ASSERT_TRUE(memory.write_u8(kChainUnwind + 3, 0).is_ok());
    ASSERT_TRUE(memory.write_u8(kChainUnwind + 4, 8).is_ok());
    ASSERT_TRUE(memory.write_u8(kChainUnwind + 5, (1u << 4) | 2u).is_ok());
    ASSERT_TRUE(memory.write_u16(kChainUnwind + 6, 0).is_ok());
    ASSERT_TRUE(memory.write_u32(kChainUnwind + 8, kPrimaryBegin).is_ok());
    ASSERT_TRUE(memory.write_u32(kChainUnwind + 12, kPrimaryBegin + 0x80).is_ok());
    ASSERT_TRUE(memory.write_u32(kChainUnwind + 16, 0x300).is_ok());

    constexpr GuestAddr kCallerRip = 0x14000CAFEull;
    constexpr GuestAddr kSavedRbp = 0x0000000000FEEDBACEull;
    constexpr GuestAddr kFrameRsp = kStack + 0x100;
    ASSERT_TRUE(memory.write_u64(kFrameRsp + 16, kSavedRbp).is_ok());
    ASSERT_TRUE(memory.write_u64(kFrameRsp + 24, kCallerRip).is_ok());
    ASSERT_TRUE(memory.write_u64(kCtx + 0x98, kFrameRsp).is_ok());

    constexpr GuestAddr kHandlerData = kCtx + 0x600;
    constexpr GuestAddr kEstablisher = kCtx + 0x608;
    cpu::CpuState cpu;
    cpu.init_long_mode();
    cpu.gpr.rsp = kStack + 0x800;
    // HandlerType: UNW_FLAG_EHANDLER, the kind the primary declares (Learn,
    // RtlVirtualUnwind: only a handler of a requested kind is returned).
    cpu.gpr.rcx = 1;
    cpu.gpr.rdx = kImage;
    cpu.gpr.r8 = kImage + kChainBegin + 0x10;
    cpu.gpr.r9 = kChainFunc;
    ASSERT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x28, kCtx).is_ok());
    ASSERT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x30, kHandlerData).is_ok());
    ASSERT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x38, kEstablisher).is_ok());
    ASSERT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x40, 0).is_ok());

    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);
    unwind->handler(marshaler);

    EXPECT_EQ(cpu.gpr.rax, kImage + kHandlerRva);
    EXPECT_EQ(memory.read_u64(kCtx + 0xF8).value(), kCallerRip);
    EXPECT_EQ(memory.read_u64(kCtx + 0x98).value(), kFrameRsp + 32);
    EXPECT_EQ(memory.read_u64(kCtx + 0xA0).value(), kSavedRbp);
    EXPECT_EQ(memory.read_u64(kHandlerData).value(), kPrimaryUnwind + 12);
}

namespace {

// Replays cases of tools/oracle_probe/virtual_unwind_pointers_probe (its
// .expected is the Windows recording): code bytes and UNWIND_INFO in the
// image, a stack of tagged values (stack[i] = 0x5A5A000000000000 | i).
struct VirtualUnwindRig {
    static constexpr GuestAddr kImage = 0x10000;
    static constexpr GuestAddr kCtx = 0x20000;
    static constexpr GuestAddr kStack = 0x30000;
    static constexpr GuestAddr kPointers = kCtx + 0x700;  // KNONVOLATILE_CONTEXT_POINTERS
    static constexpr GuestAddr kHandlerData = kCtx + 0x600;
    static constexpr GuestAddr kEstablisher = kCtx + 0x608;
    static constexpr u64 kDataSentinel = 0x0BADF00D0BADF00Dull;

    GuestMemory memory;
    GuestAddr handler = 0;

    VirtualUnwindRig() {
        EXPECT_TRUE(memory.map_region(kImage, 0x2000, MemoryProtection::ReadWrite).is_ok());
        EXPECT_TRUE(memory.map_region(kCtx, 0x1000, MemoryProtection::ReadWrite).is_ok());
        EXPECT_TRUE(memory.map_region(kStack, 0x1000, MemoryProtection::ReadWrite).is_ok());
    }
    static GuestAddr slot(unsigned i) { return kStack + i * 8; }
    static u64 tagged(unsigned i) { return 0x5A5A000000000000ull | i; }

    void function(u32 entry_rva, u32 begin_rva, const std::vector<u8>& code,
                  u32 unwind_rva, const std::vector<u8>& unwind) {
        ASSERT_TRUE(memory.write_u32(kImage + entry_rva + 0, begin_rva).is_ok());
        ASSERT_TRUE(memory.write_u32(kImage + entry_rva + 4,
                                     begin_rva + static_cast<u32>(code.size())).is_ok());
        ASSERT_TRUE(memory.write_u32(kImage + entry_rva + 8, unwind_rva).is_ok());
        ASSERT_TRUE(memory.write_bytes(kImage + begin_rva, code.data(), code.size()).is_ok());
        ASSERT_TRUE(memory.write_bytes(kImage + unwind_rva, unwind.data(), unwind.size()).is_ok());
    }

    void run(const ExportEntry& unwind, u32 handler_type, GuestAddr control_pc,
             u32 entry_rva, unsigned rsp_slot, u64 rbp) {
        for (unsigned i = 0; i < 128; ++i) ASSERT_TRUE(memory.write_u64(slot(i), tagged(i)).is_ok());
        for (unsigned r = 0; r < 16; ++r)
            ASSERT_TRUE(memory.write_u64(kCtx + 0x78 + r * 8, 0xC0DE000000000000ull | r).is_ok());
        ASSERT_TRUE(memory.write_u64(kCtx + 0x98, slot(rsp_slot)).is_ok());
        ASSERT_TRUE(memory.write_u64(kCtx + 0xA0, rbp).is_ok());
        for (unsigned i = 0; i < 32; ++i)
            ASSERT_TRUE(memory.write_u64(kPointers + i * 8, 0x1100 + i).is_ok());
        ASSERT_TRUE(memory.write_u64(kHandlerData, kDataSentinel).is_ok());
        ASSERT_TRUE(memory.write_u64(kEstablisher, 0).is_ok());
        cpu::CpuState cpu;
        cpu.init_long_mode();
        cpu.gpr.rsp = kStack + 0xC00;
        cpu.gpr.rcx = handler_type;
        cpu.gpr.rdx = kImage;
        cpu.gpr.r8 = control_pc;
        cpu.gpr.r9 = kImage + entry_rva;
        ASSERT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x28, kCtx).is_ok());
        ASSERT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x30, kHandlerData).is_ok());
        ASSERT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x38, kEstablisher).is_ok());
        ASSERT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x40, kPointers).is_ok());
        Marshaler marshaler(memory);
        marshaler.attach_cpu(cpu);
        unwind.handler(marshaler);
        handler = static_cast<GuestAddr>(cpu.gpr.rax);
    }
    u64 reg(unsigned r) { return memory.read_u64(kCtx + 0x78 + r * 8).value(); }
    u64 rip() { return memory.read_u64(kCtx + 0xF8).value(); }
    u64 establisher() { return memory.read_u64(kEstablisher).value(); }
    u64 integer_pointer(unsigned r) { return memory.read_u64(kPointers + 0x80 + r * 8).value(); }
    u64 floating_pointer(unsigned r) { return memory.read_u64(kPointers + r * 8).value(); }
    u64 handler_data() { return memory.read_u64(kHandlerData).value(); }
};

const ExportEntry& find_virtual_unwind(const DllExports& exports) {
    return *std::find_if(exports.entries.begin(), exports.entries.end(),
                         [](const ExportEntry& e) { return e.name == "RtlVirtualUnwind"; });
}

// Probe function A: push rbp/rbx/rsi; sub rsp,0x68; movaps [rsp+0x40],xmm6;
// mov [rsp+0x60],rdi; body; add rsp,0x68; pop rsi; pop rbx; pop rbp; ret.
const std::vector<u8> kCodeA = {
    0x55, 0x53, 0x56, 0x48, 0x83, 0xEC, 0x68, 0x0F, 0x29, 0x74, 0x24, 0x40,
    0x48, 0x89, 0x7C, 0x24, 0x60, 0x90, 0x90, 0x90, 0x90,
    0x48, 0x83, 0xC4, 0x68, 0x5E, 0x5B, 0x5D, 0xC3};
std::vector<u8> unwind_a(u32 handler_rva) {
    std::vector<u8> u = {0x19, 0x11, 8, 0x00, 0x11, 0x74, 0x0C, 0x00, 0x0C, 0x68, 0x04, 0x00,
                         0x07, 0xC2, 0x03, 0x60, 0x02, 0x30, 0x01, 0x50};
    for (int i = 0; i < 4; ++i) u.push_back(static_cast<u8>(handler_rva >> (8 * i)));
    for (u8 b : {0x78, 0x56, 0x34, 0x12}) u.push_back(b);
    return u;
}

}  // namespace

TEST_F(NtdllExtTest, RtlVirtualUnwindFillsContextPointersLikeWindows) {
    // Probe: "case=A pc=13 ... handler=code+3f0 data=xdata+18 ... I.rbx=@3e
    // I.rbp=@3f I.rsi=@3d I.rdi=@3c F.xmm6=@38". CoreCLR's funclets load and
    // store the caller's nonvolatiles through these pointers.
    const auto exports = make_ntdll_ext_exports(mgr);
    VirtualUnwindRig rig;
    rig.function(0x100, 0x400, kCodeA, 0x200, unwind_a(0x7F0));
    rig.run(find_virtual_unwind(exports), 1, VirtualUnwindRig::kImage + 0x400 + 0x13, 0x100, 0x30,
            0xCA11E4BB00000005ull);
    EXPECT_EQ(rig.rip(), VirtualUnwindRig::tagged(0x40));
    EXPECT_EQ(rig.reg(4), VirtualUnwindRig::slot(0x41));
    EXPECT_EQ(rig.establisher(), VirtualUnwindRig::slot(0x30));
    EXPECT_EQ(rig.handler, VirtualUnwindRig::kImage + 0x7F0);
    EXPECT_EQ(rig.handler_data(), VirtualUnwindRig::kImage + 0x200 + 0x18);
    EXPECT_EQ(rig.integer_pointer(3), VirtualUnwindRig::slot(0x3E));
    EXPECT_EQ(rig.integer_pointer(5), VirtualUnwindRig::slot(0x3F));
    EXPECT_EQ(rig.integer_pointer(6), VirtualUnwindRig::slot(0x3D));
    EXPECT_EQ(rig.integer_pointer(7), VirtualUnwindRig::slot(0x3C));
    EXPECT_EQ(rig.floating_pointer(6), VirtualUnwindRig::slot(0x38));
    // Registers the unwind did not restore keep the caller's entries.
    EXPECT_EQ(rig.integer_pointer(12), 0x1100u + 16 + 12);
    EXPECT_EQ(rig.floating_pointer(7), 0x1100u + 7);
}

TEST_F(NtdllExtTest, RtlVirtualUnwindPrologAndEpilogReportNoHandlerAndKeepHandlerData) {
    // Probe "case=A pc=c ... handler=0 data=untouched ... F.xmm6=@38" and
    // "case=A pc=1a rip=s40 rsp=@41 frame=@3e ... I.rbx=@3e I.rbp=@3f".
    const auto exports = make_ntdll_ext_exports(mgr);
    VirtualUnwindRig rig;
    rig.function(0x100, 0x400, kCodeA, 0x200, unwind_a(0x7F0));
    rig.run(find_virtual_unwind(exports), 1, VirtualUnwindRig::kImage + 0x40C, 0x100, 0x30, 0);
    EXPECT_EQ(rig.handler, 0u);
    EXPECT_EQ(rig.handler_data(), VirtualUnwindRig::kDataSentinel);
    EXPECT_EQ(rig.floating_pointer(6), VirtualUnwindRig::slot(0x38));
    EXPECT_EQ(rig.integer_pointer(7), 0x1100u + 16 + 7);

    rig.run(find_virtual_unwind(exports), 1, VirtualUnwindRig::kImage + 0x41A, 0x100, 0x3E, 0);
    EXPECT_EQ(rig.rip(), VirtualUnwindRig::tagged(0x40));
    EXPECT_EQ(rig.establisher(), VirtualUnwindRig::slot(0x3E));
    EXPECT_EQ(rig.handler, 0u);
    EXPECT_EQ(rig.handler_data(), VirtualUnwindRig::kDataSentinel);
    EXPECT_EQ(rig.integer_pointer(3), VirtualUnwindRig::slot(0x3E));
    EXPECT_EQ(rig.integer_pointer(5), VirtualUnwindRig::slot(0x3F));
    EXPECT_EQ(rig.integer_pointer(6), 0x1100u + 16 + 6);
}

TEST_F(NtdllExtTest, RtlVirtualUnwindFrameRegisterCountsOnlyAfterSetFpreg) {
    // Probe function B (rbp = rsp+0x20): "case=B pc=6 ... frame=@30" while
    // RBP still holds the caller's value, and "case=B pc=1c ... frame=@3a"
    // (RSP at the ret) in the frame-pointer epilog.
    const std::vector<u8> code = {
        0x55, 0x53, 0x48, 0x83, 0xEC, 0x40, 0x48, 0x8D, 0x6C, 0x24, 0x20,
        0x4C, 0x89, 0x64, 0x24, 0x30, 0x48, 0x81, 0xEC, 0x00, 0x01, 0x00, 0x00, 0x90,
        0x48, 0x8D, 0x65, 0x20, 0x5B, 0x5D, 0xC3};
    const std::vector<u8> unwind = {0x01, 0x10, 6, 0x25, 0x10, 0xC4, 0x06, 0x00,
                                    0x0B, 0x03, 0x06, 0x72, 0x02, 0x30, 0x01, 0x50};
    const auto exports = make_ntdll_ext_exports(mgr);
    VirtualUnwindRig rig;
    rig.function(0x100, 0x400, code, 0x200, unwind);
    rig.run(find_virtual_unwind(exports), 0, VirtualUnwindRig::kImage + 0x406, 0x100, 0x30,
            0xCA11E4BB00000005ull);
    EXPECT_EQ(rig.establisher(), VirtualUnwindRig::slot(0x30));
    EXPECT_EQ(rig.rip(), VirtualUnwindRig::tagged(0x3A));
    EXPECT_EQ(rig.reg(5), VirtualUnwindRig::tagged(0x39));

    rig.run(find_virtual_unwind(exports), 0, VirtualUnwindRig::kImage + 0x417, 0x100, 0x10,
            VirtualUnwindRig::slot(0x34));
    EXPECT_EQ(rig.establisher(), VirtualUnwindRig::slot(0x30));
    EXPECT_EQ(rig.reg(12), VirtualUnwindRig::tagged(0x36));
    EXPECT_EQ(rig.integer_pointer(12), VirtualUnwindRig::slot(0x36));

    rig.run(find_virtual_unwind(exports), 0, VirtualUnwindRig::kImage + 0x41C, 0x100, 0x38,
            VirtualUnwindRig::slot(0x34));
    EXPECT_EQ(rig.establisher(), VirtualUnwindRig::slot(0x3A));
    EXPECT_EQ(rig.rip(), VirtualUnwindRig::tagged(0x3A));
}

TEST_F(NtdllExtTest, RtlVirtualUnwindRecognizesTailCallEpilogs) {
    // Probe function C: push rbx; sub rsp,0x20, then `add rsp,0x20; pop rbx`
    // ending in a jmp. Out of the function it is an epilog ("pc=a ...
    // rip=s35 ... rbx=s34"); back into it, it is not ("pc=26 rip=s39").
    const std::vector<u8> prolog = {0x53, 0x48, 0x83, 0xEC, 0x20, 0x90};
    const std::vector<u8> unwind = {0x01, 0x05, 2, 0x00, 0x05, 0x32, 0x01, 0x30};
    struct Case { std::vector<u8> tail; u64 expected_rip; };
    const Case cases[] = {
        {{0xE9, 0x80, 0x00, 0x00, 0x00}, VirtualUnwindRig::tagged(0x35)},       // jmp rel32 out
        {{0xFF, 0x25, 0, 0, 0, 0}, VirtualUnwindRig::tagged(0x35)},             // jmp [rip]
        {{0x48, 0xFF, 0x25, 0, 0, 0, 0}, VirtualUnwindRig::tagged(0x35)},       // rex.w jmp [rip]
        {{0xF3, 0xC3}, VirtualUnwindRig::tagged(0x35)},                         // rep ret
        {{0xEB, 0x40}, VirtualUnwindRig::tagged(0x35)},                         // jmp rel8 out
        {{0xEB, 0xF8}, VirtualUnwindRig::tagged(0x39)},                         // jmp rel8 -> body
        {{0xFF, 0xE0}, VirtualUnwindRig::tagged(0x39)},                         // jmp rax
    };
    const auto exports = make_ntdll_ext_exports(mgr);
    for (const Case& c : cases) {
        std::vector<u8> code = prolog;
        for (u8 b : {0x48, 0x83, 0xC4, 0x20, 0x5B}) code.push_back(b);
        code.insert(code.end(), c.tail.begin(), c.tail.end());
        VirtualUnwindRig rig;
        rig.function(0x100, 0x400, code, 0x200, unwind);
        // At the pop: RSP = @34 (rbx), return address @35.
        rig.run(find_virtual_unwind(exports), 0, VirtualUnwindRig::kImage + 0x40A, 0x100, 0x34, 0);
        EXPECT_EQ(rig.rip(), c.expected_rip) << "tail byte 0x" << std::hex << int(c.tail[0]);
    }
}

TEST_F(NtdllExtTest, RtlVirtualUnwindAppliesWholeChainedParentBelowControlPc) {
    // Probe "case=D-below pc=4 rip=s35 rsp=@36 frame=@30 ... rbx=s34
    // I.rbx=@34": a cold block placed below its chained primary is past the
    // primary's prolog.
    const std::vector<u8> primary = {0x53, 0x48, 0x83, 0xEC, 0x20, 0x90, 0x90, 0x90,
                                     0x48, 0x83, 0xC4, 0x20, 0x5B, 0xC3};
    const std::vector<u8> unwind = {0x01, 0x05, 2, 0x00, 0x05, 0x32, 0x01, 0x30};
    const auto exports = make_ntdll_ext_exports(mgr);
    VirtualUnwindRig rig;
    rig.function(0x100, 0x600, primary, 0x200, unwind);
    std::vector<u8> chain = {0x21, 0, 0, 0};
    for (u32 v : {0x600u, 0x600u + 14u, 0x200u})
        for (int i = 0; i < 4; ++i) chain.push_back(static_cast<u8>(v >> (8 * i)));
    rig.function(0x10C, 0x500, std::vector<u8>(16, 0x90), 0x240, chain);
    rig.run(find_virtual_unwind(exports), 0, VirtualUnwindRig::kImage + 0x504, 0x10C, 0x30, 0);
    EXPECT_EQ(rig.rip(), VirtualUnwindRig::tagged(0x35));
    EXPECT_EQ(rig.reg(4), VirtualUnwindRig::slot(0x36));
    EXPECT_EQ(rig.reg(3), VirtualUnwindRig::tagged(0x34));
    EXPECT_EQ(rig.integer_pointer(3), VirtualUnwindRig::slot(0x34));
    EXPECT_EQ(rig.establisher(), VirtualUnwindRig::slot(0x30));
}
