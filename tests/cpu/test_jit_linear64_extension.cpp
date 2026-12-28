// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// The x64 reservation extension (GuestMemory::enable_linear_reservation with
// extend_to_va_limit): guest addresses above the power-of-two core but below
// linear_size() -- the 47-bit high half where allocators that choose their
// own random addresses put half of their reservations -- are backed at
// linear_base + address and served by the range-by-fault fast path itself:
// the check map covers them, so the map load does not fault and no site is
// redirected to the checked helper. Faults, protection, page crossings and
// translated-code pages behave exactly as in the core.

#include "jit_linear_fixture.hpp"

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test;

namespace {

class JitLinear64ExtensionTest : public ::testing::Test {
protected:
    static constexpr usize kCore = usize{1} << 46;  // production x64 core
    static constexpr GuestAddr kCode64 = 0x0000000140000000ull;
    // Above the 2^46 core: a hinted pool in the high half (the pools of a
    // browser engine's renderer land at 0x4087... to 0x7e7f...).
    static constexpr GuestAddr kHigh = 0x00005A1040000000ull;
    static constexpr GuestAddr kHighCode = 0x00006B0000000000ull;

    static void SetUpTestSuite() {
        setenv("VITREO_JIT_LINEAR64", "1", 1);
        ASSERT_TRUE(install_linear_fault_handler());
    }
    static void TearDownTestSuite() { unsetenv("VITREO_JIT_LINEAR64"); }

    void SetUp() override {
        if (const char* knob = std::getenv("VITREO_JIT_RANGE_FAULT");
            knob != nullptr && knob[0] == '0') {
            GTEST_SKIP() << "VITREO_JIT_RANGE_FAULT=0";
        }
        m_memory = std::make_unique<GuestMemory>();
        ASSERT_TRUE(m_memory->enable_linear_reservation(kCore, true));
        if (!m_memory->linear_check_map_ends_at_va_limit()) {
            GTEST_SKIP() << "the VA limit is held by another reservation";
        }
        ASSERT_GT(m_memory->linear_size(), kHighCode + 0x10000);
        ASSERT_TRUE(m_memory->enable_linear_hardware_protection());
        ASSERT_TRUE(register_linear_reservation(m_memory->linear_base(),
                                                m_memory->linear_size()));
        ASSERT_TRUE(m_memory->map_region(kCode64, 0x10000,
                                         MemoryProtection::ReadWrite));
        ASSERT_TRUE(m_memory->map_region(kHigh, 0x10000,
                                         MemoryProtection::ReadWrite));
        m_jit = std::make_unique<JitCompiler>(*m_memory);
        m_cache = std::make_unique<BlockCache>();
        m_jit->set_block_cache(m_cache.get());
    }

    void TearDown() override {
        if (m_memory && m_memory->linear_base() != nullptr) {
            unregister_linear_reservation(m_memory->linear_base());
        }
    }

    BasicBlock build64(GuestAddr at, const std::vector<u8>& code) {
        EXPECT_TRUE(m_memory->write_bytes(at, code.data(), code.size()));
        BasicBlock b;
        b.start_addr = at;
        b.is_64bit = true;
        MemoryByteReader r(code.data(), code.size());
        while (r.remaining() > 0) {
            DecodedInstruction i;
            if (decode_instruction(r, DecodeMode::Mode64, i) !=
                DecodeError::Success) {
                break;
            }
            b.instructions.push_back(i);
        }
        b.byte_length = static_cast<u32>(r.position());
        b.instruction_count = static_cast<u32>(b.instructions.size());
        return b;
    }

    CpuState cpu64(GuestAddr at, GuestAddr rbx) {
        CpuState cpu;
        cpu.init_long_mode();
        cpu.rip = at;
        cpu.gpr.set64(EBX, rbx);
        return cpu;
    }

    std::unique_ptr<GuestMemory> m_memory;
    std::unique_ptr<JitCompiler> m_jit;
    std::unique_ptr<BlockCache> m_cache;
};

struct Form {
    std::vector<u8> code;
    bool store;
    int width;
};

const Form kForms[] = {
    {{0x48, 0x8B, 0x03}, false, 8},   // mov rax,[rbx]
    {{0x48, 0x89, 0x03}, true, 8},    // mov [rbx],rax
    {{0x8B, 0x03}, false, 4},         // mov eax,[rbx]
    {{0x89, 0x03}, true, 4},          // mov [rbx],eax
    {{0x66, 0x8B, 0x03}, false, 2},   // mov ax,[rbx]
    {{0x66, 0x89, 0x03}, true, 2},    // mov [rbx],ax
    {{0x8A, 0x03}, false, 1},         // mov al,[rbx]
    {{0x88, 0x03}, true, 1},          // mov [rbx],al
    {{0x0F, 0x10, 0x03}, false, 16},  // movups xmm0,[rbx]
    {{0x0F, 0x11, 0x03}, true, 16},   // movups [rbx],xmm0
};

// Every scalar width and the 128-bit form, in the core and in the extension,
// through one compiled site: the values match, and the site is never
// redirected (its map load did not fault for the high-half address).
TEST_F(JitLinear64ExtensionTest, HighHalfAccessesStayOnTheFastPath) {
    GuestAddr code_at = kCode64;
    for (const Form& f : kForms) {
        SCOPED_TRACE(::testing::Message() << "width=" << f.width
                                          << " store=" << f.store);
        code_at += 0x40;
        BasicBlock block = build64(code_at, f.code);
        CompiledBlock* compiled = m_jit->compile(block);
        ASSERT_NE(compiled, nullptr);
        const u64 before = range_backpatch_count();
        for (const GuestAddr at : {kHigh + 0x100, kCode64 + 0x8000,
                                   kHigh + 0x7F00}) {
            SCOPED_TRACE(::testing::Message() << std::hex << at);
            ASSERT_TRUE(m_memory->write_u64(at, 0x1122334455667788ull));
            ASSERT_TRUE(m_memory->write_u64(at + 8, 0x99AABBCCDDEEFF00ull));
            CpuState cpu = cpu64(code_at, at);
            cpu.gpr.rax = 0x0123456789ABCDEFull;
            for (int i = 0; i < 16; ++i) {
                cpu.sse.xmm[0].u8_[i] = static_cast<u8>(0xC0u + i);
            }
            EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *compiled, cpu),
                      JitExecResult::Continue);
            ASSERT_FALSE(cpu.pending_raise.active);
            if (f.store) {
                const u64 mask = f.width >= 8 ? ~0ull
                                              : (1ull << (8 * f.width)) - 1;
                const u64 value = f.width == 16 ? 0xC7C6C5C4C3C2C1C0ull
                                                : 0x0123456789ABCDEFull;
                EXPECT_EQ(m_memory->read_u64(at).value(),
                          (0x1122334455667788ull & ~mask) | (value & mask));
                u64 host = 0;
                std::memcpy(&host, m_memory->linear_base() + at, 8);
                EXPECT_EQ(host, m_memory->read_u64(at).value())
                    << "the store did not land at linear_base + address";
            } else if (f.width == 16) {
                EXPECT_EQ(cpu.sse.xmm[0].u64_[0], 0x1122334455667788ull);
                EXPECT_EQ(cpu.sse.xmm[0].u64_[1], 0x99AABBCCDDEEFF00ull);
            } else {
                const u64 mask = f.width == 8 ? ~0ull
                                              : (1ull << (8 * f.width)) - 1;
                EXPECT_EQ(cpu.gpr.rax & mask, 0x1122334455667788ull & mask);
            }
        }
        EXPECT_EQ(range_backpatch_count(), before)
            << "a high-half access inside the extension left the fast path";
    }
}

// Above linear_size(), below 2^47: the check map's all-ones tail sends the
// access to the checked helper without a fault, so the site is NOT
// redirected -- a site in a shared translation image cannot be rewritten,
// and used to fault on every such access. The scattered region is served by
// the helper; an unmapped address there is a guest access violation. Only an
// EA at or above 2^47 still faults on the map load and redirects the site.
TEST_F(JitLinear64ExtensionTest, AboveTheExtensionTheHelperServesWithoutAFault) {
    constexpr GuestAddr kTop = 0x00007FFFFFFE0000ull;
    ASSERT_GE(kTop, m_memory->linear_size());
    ASSERT_TRUE(m_memory->map_region(kTop, 0x10000,
                                     MemoryProtection::ReadWrite));
    ASSERT_TRUE(m_memory->write_u64(kTop + 0x80, 0x5566778899AABBCCull));
    BasicBlock block = build64(kCode64 + 0x40, {0x48, 0x8B, 0x03});
    CompiledBlock* compiled = m_jit->compile(block);
    ASSERT_NE(compiled, nullptr);
    const u64 before = range_backpatch_count();
    for (int i = 0; i < 3; ++i) {
        CpuState cpu = cpu64(kCode64 + 0x40, kTop + 0x80);
        EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *compiled, cpu),
                  JitExecResult::Continue);
        ASSERT_FALSE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.gpr.rax, 0x5566778899AABBCCull);
    }
    EXPECT_EQ(range_backpatch_count(), before)
        << "an above-window EA below 2^47 must not fault on the map load";
    // Unmapped above the window: the helper raises the guest AV.
    {
        constexpr GuestAddr kUnmapped = 0x00007FC402C18F48ull;
        ASSERT_GE(kUnmapped, m_memory->linear_size());
        CpuState cpu = cpu64(kCode64 + 0x40, kUnmapped);
        (void)test::execute_like_dispatcher(*m_jit, *compiled, cpu);
        EXPECT_TRUE(cpu.pending_raise.active)
            << "a load from unmapped guest memory is an access violation";
        EXPECT_EQ(range_backpatch_count(), before);
    }
    // At 2^47 (not a user address): the map load faults past the VA limit,
    // the site is redirected once, and the access is an AV.
    {
        CpuState cpu = cpu64(kCode64 + 0x40, 0x0000800000000000ull);
        (void)test::execute_like_dispatcher(*m_jit, *compiled, cpu);
        EXPECT_TRUE(cpu.pending_raise.active);
        EXPECT_EQ(range_backpatch_count(), before + 1);
    }
    ASSERT_TRUE(m_memory->unmap_region(kTop, 0x10000));
}

// A reservation that starts inside the window and runs past linear_size()
// is backed scattered as a whole; its in-window part is a window hole whose
// check bytes send every translated access to the helper, which resolves the
// region table. Before, those pages were the extension's never-materialized
// placeholder at linear_base + address: every scalar width and the 128-bit
// form faulted on committed memory (a guest access violation).
TEST_F(JitLinear64ExtensionTest, RegionStraddlingTheTopIsServedByTheHelper) {
    const usize top = m_memory->linear_size();
    const GuestAddr base = static_cast<GuestAddr>(top - (usize{8} << 30));
    ASSERT_TRUE(m_memory->map_region(base, usize{16} << 30, MemoryProtection::ReadWrite,
                                     /*committed=*/false));
    ASSERT_TRUE(m_memory->commit_region(base + 0x200000, 0x10000,
                                        MemoryProtection::ReadWrite));
    ASSERT_TRUE(m_memory->commit_region(top, 0x10000, MemoryProtection::ReadWrite));
    GuestAddr code_at = kCode64 + 0x2000;
    for (const Form& f : kForms) {
        SCOPED_TRACE(::testing::Message() << "width=" << f.width
                                          << " store=" << f.store);
        code_at += 0x40;
        BasicBlock block = build64(code_at, f.code);
        CompiledBlock* compiled = m_jit->compile(block);
        ASSERT_NE(compiled, nullptr);
        for (const GuestAddr at : {base + 0x200100, base + 0x20FF00,
                                   static_cast<GuestAddr>(top + 0x80)}) {
            SCOPED_TRACE(::testing::Message() << std::hex << at);
            ASSERT_TRUE(m_memory->write_u64(at, 0x1122334455667788ull));
            ASSERT_TRUE(m_memory->write_u64(at + 8, 0x99AABBCCDDEEFF00ull));
            CpuState cpu = cpu64(code_at, at);
            cpu.gpr.rax = 0x0123456789ABCDEFull;
            for (int i = 0; i < 16; ++i) {
                cpu.sse.xmm[0].u8_[i] = static_cast<u8>(0xC0u + i);
            }
            EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *compiled, cpu),
                      JitExecResult::Continue);
            ASSERT_FALSE(cpu.pending_raise.active)
                << "committed memory of the straddling region faulted";
            if (f.store) {
                const u64 mask = f.width >= 8 ? ~0ull
                                              : (1ull << (8 * f.width)) - 1;
                const u64 value = f.width == 16 ? 0xC7C6C5C4C3C2C1C0ull
                                                : 0x0123456789ABCDEFull;
                EXPECT_EQ(m_memory->read_u64(at).value(),
                          (0x1122334455667788ull & ~mask) | (value & mask));
            } else if (f.width == 16) {
                EXPECT_EQ(cpu.sse.xmm[0].u64_[0], 0x1122334455667788ull);
                EXPECT_EQ(cpu.sse.xmm[0].u64_[1], 0x99AABBCCDDEEFF00ull);
            } else {
                const u64 mask = f.width == 8 ? ~0ull
                                              : (1ull << (8 * f.width)) - 1;
                EXPECT_EQ(cpu.gpr.rax & mask, 0x1122334455667788ull & mask);
            }
        }
    }
}

// Guest faults in the extension are the core's: an uncommitted (reserved)
// page and a NOACCESS page fault with the access direction and address
// (STATUS_ACCESS_VIOLATION, ExceptionInformation[0] = 0 read / 1 write,
// [1] = the address), a read-only page refuses a store and keeps its
// contents, and the faulting load leaves its destination untouched.
TEST_F(JitLinear64ExtensionTest, HighHalfFaultsMatchTheCore) {
    constexpr GuestAddr kReserved = kHigh + 0x100000;
    constexpr GuestAddr kReadOnly = kHigh + 0x200000;
    ASSERT_TRUE(m_memory->map_region(kReserved, 0x10000,
                                     MemoryProtection::None));
    ASSERT_TRUE(m_memory->map_region(kReadOnly, 0x10000,
                                     MemoryProtection::ReadWrite));
    ASSERT_TRUE(m_memory->write_u64(kReadOnly + 0x40, 0xFEEDFACECAFEBEEFull));
    ASSERT_TRUE(m_memory->protect_region(kReadOnly, 0x10000,
                                         MemoryProtection::Read));
    struct Case {
        GuestAddr addr;
        bool store;
        bool faults;
    };
    // Never mapped: the extension's host pages there are still the
    // max-protection-NONE placeholder (GuestMemory::m_linear_materialized).
    constexpr GuestAddr kNeverMapped = 0x0000612345678000ull;
    constexpr GuestAddr kUntouchedCore = kCore / 2;
    const Case cases[] = {
        {kUntouchedCore, false, true},
        {kUntouchedCore, true, true},
        {kNeverMapped, false, true},
        {kNeverMapped, true, true},
        {kReserved + 0x40, false, true},
        {kReserved + 0x40, true, true},
        {kReadOnly + 0x40, false, false},
        {kReadOnly + 0x40, true, true},
    };
    GuestAddr code_at = kCode64;
    for (const Case& c : cases) {
        SCOPED_TRACE(::testing::Message() << std::hex << c.addr
                                          << (c.store ? " store" : " load"));
        code_at += 0x40;
        BasicBlock block = build64(code_at, c.store
                                                ? std::vector<u8>{0x48, 0x89, 0x03}
                                                : std::vector<u8>{0x48, 0x8B, 0x03});
        CompiledBlock* compiled = m_jit->compile(block);
        ASSERT_NE(compiled, nullptr);
        CpuState cpu = cpu64(code_at, c.addr);
        cpu.gpr.rax = 0x0123456789ABCDEFull;
        EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *compiled, cpu),
                  JitExecResult::Continue);
        if (!c.faults) {
            EXPECT_FALSE(cpu.pending_raise.active);
            EXPECT_EQ(cpu.gpr.rax, 0xFEEDFACECAFEBEEFull);
            continue;
        }
        ASSERT_TRUE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.pending_raise.code, 0xC0000005u);
        EXPECT_EQ(cpu.pending_raise.args[0], c.store ? 1u : 0u);
        EXPECT_EQ(cpu.pending_raise.args[1], c.addr);
        EXPECT_EQ(cpu.gpr.rax, 0x0123456789ABCDEFull);
    }
    EXPECT_EQ(m_memory->read_u64(kReadOnly + 0x40).value(),
              0xFEEDFACECAFEBEEFull);
}

// An access straddling two 16 KiB host pages of the extension: both halves
// come from the right pages (load) or land on them (store).
TEST_F(JitLinear64ExtensionTest, HostPageCrossingInTheHighHalf) {
    const GuestAddr at = kHigh + 0x4000 - 3;
    ASSERT_TRUE(m_memory->write_u64(at - 5, 0x0706050403020100ull));
    ASSERT_TRUE(m_memory->write_u64(at + 3, 0x0F0E0D0C0B0A0908ull));
    BasicBlock load = build64(kCode64 + 0x40, {0x48, 0x8B, 0x03});
    CompiledBlock* lc = m_jit->compile(load);
    ASSERT_NE(lc, nullptr);
    CpuState cpu = cpu64(kCode64 + 0x40, at);
    EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *lc, cpu),
              JitExecResult::Continue);
    ASSERT_FALSE(cpu.pending_raise.active);
    EXPECT_EQ(cpu.gpr.rax, 0x0C0B0A0908070605ull);  // bytes at..at+7

    BasicBlock store = build64(kCode64 + 0x80, {0x48, 0x89, 0x03});
    CompiledBlock* sc = m_jit->compile(store);
    ASSERT_NE(sc, nullptr);
    CpuState scpu = cpu64(kCode64 + 0x80, at);
    scpu.gpr.rax = 0x8877665544332211ull;
    EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *sc, scpu),
              JitExecResult::Continue);
    ASSERT_FALSE(scpu.pending_raise.active);
    EXPECT_EQ(m_memory->read_u64(at).value(), 0x8877665544332211ull);
}

// Code in the extension: a block translated from a high-half page, then a
// store onto that page through an ordinary compiled site, must invalidate it
// (kLinearCheckHoldsCode is published for extension pages like core ones).
TEST_F(JitLinear64ExtensionTest, StoreOntoHighHalfCodeInvalidatesIt) {
    ASSERT_TRUE(m_memory->map_region(kHighCode, 0x10000,
                                     MemoryProtection::ReadWrite));
    const std::vector<u8> victim = {0xB8, 0x11, 0x22, 0x33, 0x44, 0xC3};
    BasicBlock vblock = build64(kHighCode, victim);
    ASSERT_NE(m_jit->compile(vblock), nullptr);
    m_cache->insert(vblock);
    ASSERT_EQ(m_cache->size(), 1u);
    const u8 check =
        m_memory->linear_check_page_map()[kHighCode >> kLinearHostPageShift];
    EXPECT_NE(check & kLinearCheckHoldsCode, 0)
        << "the extension page holding code is not marked in the check map";

    BasicBlock sblock = build64(kCode64 + 0x40, {0x89, 0x03});  // mov [rbx],eax
    CompiledBlock* scb = m_jit->compile(sblock);
    ASSERT_NE(scb, nullptr);
    CpuState cpu = cpu64(kCode64 + 0x40, kHighCode);
    cpu.gpr.rax = 0x90909090u;
    (void)test::execute_like_dispatcher(*m_jit, *scb, cpu);
    EXPECT_FALSE(cpu.pending_raise.active);
    EXPECT_EQ(m_memory->read_u32(kHighCode).value_or(0), 0x90909090u);
    EXPECT_TRUE(m_jit->synchronize_executable_writes());
    EXPECT_EQ(m_cache->size(), 0u)
        << "a store onto high-half code did not invalidate its translation";
}

// The lowerings that bound an address with one shift (the block-entry stack
// proof, PUSH/POP, widened vector accesses, a memory read-modify-write, LOCK)
// used to bound it by the 2^46 core, so every one of them left for a C++
// helper when the guest's stack or heap sat in the extension: right values,
// at a hundred times the cost, for as long as the process lived. Each runs
// here with its data in the core, in the extension and above the window, and
// the helper table counts who was called.
std::atomic<u64> g_helper_calls{0};

struct GuardedForm {
    const char* name;
    std::vector<u8> code;  // addresses memory through RSP or RBX
};

const GuardedForm kGuardedForms[] = {
    // mov rax,[rsp+8]; mov rcx,[rsp+16]; mov rdx,[rsp+24]; add rax,rcx
    {"stack loads", {0x48, 0x8B, 0x44, 0x24, 0x08, 0x48, 0x8B, 0x4C, 0x24, 0x10,
                     0x48, 0x8B, 0x54, 0x24, 0x18, 0x48, 0x01, 0xC8}},
    // push rbx; push rax; push rcx; pop rdx; pop rcx; pop rax
    {"push and pop", {0x53, 0x50, 0x51, 0x5A, 0x59, 0x58}},
    // movups xmm0,[rbx]; movups xmm1,[rbx+16]; movups [rbx+32],xmm0;
    // movups [rbx+48],xmm1
    {"vector copy", {0x0F, 0x10, 0x03, 0x0F, 0x10, 0x4B, 0x10,
                     0x0F, 0x11, 0x43, 0x20, 0x0F, 0x11, 0x4B, 0x30}},
    // vmovdqu ymm0,[rbx]; vmovdqu [rbx+32],ymm0
    {"256-bit copy", {0xC5, 0xFE, 0x6F, 0x03, 0xC5, 0xFE, 0x7F, 0x43, 0x20}},
    // add [rbx+8],eax; mov ecx,[rbx+8]
    {"add to memory", {0x01, 0x43, 0x08, 0x8B, 0x4B, 0x08}},
    // lock add [rbx+8],eax; mov ecx,[rbx+8]
    {"lock add", {0xF0, 0x01, 0x43, 0x08, 0x8B, 0x4B, 0x08}},
};

TEST_F(JitLinear64ExtensionTest, ShiftBoundedFormsStayInlineInTheHighHalf) {
    EXPECT_EQ(m_memory->linear_check_map_span_bits(), 47);
    JitContext& ctx = m_jit->jit_context_for_test();
    ctx.read32 = [](JitContext* c, GuestAddr a) -> u32 {
        ++g_helper_calls;
        return jit_mem_read32(c, a);
    };
    ctx.read64 = [](JitContext* c, GuestAddr a) -> u64 {
        ++g_helper_calls;
        return jit_mem_read64(c, a);
    };
    ctx.write32 = [](JitContext* c, GuestAddr a, u32 v) {
        ++g_helper_calls;
        jit_mem_write32(c, a, v);
    };
    ctx.write64 = [](JitContext* c, GuestAddr a, u64 v) {
        ++g_helper_calls;
        jit_mem_write64(c, a, v);
    };
    ctx.write_span = [](JitContext* c, GuestAddr a, const u8* lo, const u8* hi,
                        u64 n) {
        ++g_helper_calls;
        jit_mem_write_span(c, a, lo, hi, n);
    };
    ctx.lock_add32 = [](CpuState* cpu, GuestMemory* mem, u64 a, u32 v) {
        ++g_helper_calls;
        jit_lock_add32(cpu, mem, a, v);
    };

    constexpr GuestAddr kTop = 0x00007FFFFFFE0000ull;
    ASSERT_GE(kTop, m_memory->linear_size());
    ASSERT_TRUE(m_memory->map_region(kTop, 0x10000, MemoryProtection::ReadWrite));

    const auto run = [&](const GuardedForm& f, GuestAddr code_at, GuestAddr data,
                         CompiledBlock* compiled, u64& helpers) {
        for (u32 i = 0; i < 16; ++i) {
            EXPECT_TRUE(m_memory->write_u64(data - 64 + i * 8,
                                            0x1111111111111111ull * (i & 7) + i));
        }
        CpuState cpu = cpu64(code_at, data);
        cpu.gpr.set64(ESP, data);
        cpu.gpr.rax = 0x0123456789ABCDEFull;
        cpu.gpr.rcx = 0x1020304050607080ull;
        const u64 before = g_helper_calls.load();
        const JitExecResult result =
            test::execute_like_dispatcher(*m_jit, *compiled, cpu);
        helpers = g_helper_calls.load() - before;
        if (data >= m_memory->linear_size() && result != JitExecResult::Continue) {
            // A block-entry stack proof that fails hands the whole block to
            // the interpreter before instruction zero.
            EXPECT_EQ(cpu.rip, code_at);
            EXPECT_EQ(cpu.gpr.rsp, data);
            EXPECT_EQ(cpu.gpr.rax, 0x0123456789ABCDEFull);
            EXPECT_EQ(cpu.gpr.rcx, 0x1020304050607080ull);
            return std::vector<u64>{};
        }
        EXPECT_EQ(result, JitExecResult::Continue);
        EXPECT_FALSE(cpu.pending_raise.active) << f.name;
        // PUSH RBX stores the data address itself, which differs by design.
        const auto neutral = [&](u64 v) { return v == data ? u64{0} : v; };
        std::vector<u64> out = {neutral(cpu.gpr.rax), neutral(cpu.gpr.rcx),
                                neutral(cpu.gpr.rdx), cpu.gpr.rsp - data};
        for (u32 i = 0; i < 16; ++i) {
            out.push_back(neutral(m_memory->read_u64(data - 64 + i * 8).value_or(~0ull)));
        }
        return out;
    };

    GuestAddr code_at = kCode64 + 0x4000;
    for (const GuardedForm& f : kGuardedForms) {
        SCOPED_TRACE(f.name);
        code_at += 0x40;
        BasicBlock block = build64(code_at, f.code);
        CompiledBlock* compiled = m_jit->compile(block);
        ASSERT_NE(compiled, nullptr);
        u64 core_helpers = 0, high_helpers = 0, top_helpers = 0;
        const auto core = run(f, code_at, kCode64 + 0x8100, compiled, core_helpers);
        const auto high = run(f, code_at, kHigh + 0x8100, compiled, high_helpers);
        const auto top = run(f, code_at, kTop + 0x8100, compiled, top_helpers);
        EXPECT_EQ(core_helpers, 0u);
        EXPECT_EQ(high_helpers, 0u) << "an extension address left the inline path";
        EXPECT_EQ(high, core);
        if (!top.empty()) EXPECT_EQ(top, core) << "a page past the window must still be served";
    }
    ASSERT_TRUE(m_memory->unmap_region(kTop, 0x10000));
}

}  // namespace
