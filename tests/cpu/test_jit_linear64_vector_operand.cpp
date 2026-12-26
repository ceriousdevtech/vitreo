// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// 16-byte memory operands of 64-bit SSE/AVX code: one permission check and one
// single-copy-atomic access, in the stencil tier and the IR tier.
//
// The expected values come from the contract, not from either engine:
//  - Intel SDM Vol. 3A 6.15: a faulting instruction commits nothing. Windows
//    reports STATUS_ACCESS_VIOLATION with [0] = 0 read / 1 write and [1] = the
//    first inaccessible byte, and a misaligned legacy m128 (#GP, no CR2) as
//    [0] = 0, [1] = all ones.
//  - Intel SDM Vol. 3A "Guaranteed Atomic Operations": a processor with AVX
//    performs an aligned MOVAPS/MOVDQA-class access atomically.
//  - Intel SDM Vol. 3A 8.2.2 (9.2.2 in later editions): loads are not
//    reordered with loads, nor stores with stores.
// Shared fixtures and matchers live in jit_linear_fixture.hpp.

#include "jit_linear_fixture.hpp"
#include "ir_tier1_first_compile.hpp"
#include "core/memory/guard_page_traps.hpp"

#include <optional>

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test;

namespace {

constexpr u8 kRcx = static_cast<u8>(RegIndex::RCX);
constexpr u32 kMrsNzcvMask = ~0x1Fu;

// `op xmm1, [rbx]`. `copy`: a plain move, which the IR tier compiles too.
struct LoadForm {
    const char* name;
    std::vector<u8> code;
    bool aligned;
    bool copy;
};

const std::vector<LoadForm>& load_forms() {
    static const std::vector<LoadForm> f{
        {"movaps", {0x0F, 0x28, 0x0B}, true, true},
        {"movdqa", {0x66, 0x0F, 0x6F, 0x0B}, true, true},
        {"movups", {0x0F, 0x10, 0x0B}, false, true},
        {"movdqu", {0xF3, 0x0F, 0x6F, 0x0B}, false, true},
        {"addps", {0x0F, 0x58, 0x0B}, true, false},
        {"subpd", {0x66, 0x0F, 0x5C, 0x0B}, true, false},
        {"mulps", {0x0F, 0x59, 0x0B}, true, false},
        {"divps", {0x0F, 0x5E, 0x0B}, true, false},
        {"addsubps", {0xF2, 0x0F, 0xD0, 0x0B}, true, false},
        {"minps", {0x0F, 0x5D, 0x0B}, true, false},
        {"maxpd", {0x66, 0x0F, 0x5F, 0x0B}, true, false},
        {"sqrtps", {0x0F, 0x51, 0x0B}, true, false},
        {"rcpps", {0x0F, 0x53, 0x0B}, true, false},
        {"andps", {0x0F, 0x54, 0x0B}, true, false},
        {"xorps", {0x0F, 0x57, 0x0B}, true, false},
        {"cmpps", {0x0F, 0xC2, 0x0B, 0x01}, true, false},
        {"shufps", {0x0F, 0xC6, 0x0B, 0x1B}, true, false},
        {"unpcklps", {0x0F, 0x14, 0x0B}, true, false},
        {"unpckhpd", {0x66, 0x0F, 0x15, 0x0B}, true, false},
        {"cvtdq2ps", {0x0F, 0x5B, 0x0B}, true, false},
        {"cvttps2dq", {0xF3, 0x0F, 0x5B, 0x0B}, true, false},
        {"cvtpd2ps", {0x66, 0x0F, 0x5A, 0x0B}, true, false},
        {"roundps", {0x66, 0x0F, 0x3A, 0x08, 0x0B, 0x01}, true, false},
        {"paddd", {0x66, 0x0F, 0xFE, 0x0B}, true, false},
        {"psubusb", {0x66, 0x0F, 0xD8, 0x0B}, true, false},
        {"pmullw", {0x66, 0x0F, 0xD5, 0x0B}, true, false},
        {"pcmpeqb", {0x66, 0x0F, 0x74, 0x0B}, true, false},
        {"packsswb", {0x66, 0x0F, 0x63, 0x0B}, true, false},
        {"punpckldq", {0x66, 0x0F, 0x62, 0x0B}, true, false},
        {"pshufd", {0x66, 0x0F, 0x70, 0x0B, 0x1B}, true, false},
        {"pshufb", {0x66, 0x0F, 0x38, 0x00, 0x0B}, true, false},
        {"pmulld", {0x66, 0x0F, 0x38, 0x40, 0x0B}, true, false},
        {"haddps", {0xF2, 0x0F, 0x7C, 0x0B}, true, false},
        {"cvttpd2dq", {0x66, 0x0F, 0xE6, 0x0B}, true, false},
        {"blendpd 1", {0x66, 0x0F, 0x3A, 0x0D, 0x0B, 0x01}, true, false},
        {"blendpd 2", {0x66, 0x0F, 0x3A, 0x0D, 0x0B, 0x02}, true, false},
        {"blendpd 3", {0x66, 0x0F, 0x3A, 0x0D, 0x0B, 0x03}, true, false},
        // The operand contributes nothing to these two results and is still read.
        {"blendpd 0", {0x66, 0x0F, 0x3A, 0x0D, 0x0B, 0x00}, true, false},
        {"palignr 32", {0x66, 0x0F, 0x3A, 0x0F, 0x0B, 0x20}, true, false},
        {"palignr 4", {0x66, 0x0F, 0x3A, 0x0F, 0x0B, 0x04}, true, false},
        {"palignr 16", {0x66, 0x0F, 0x3A, 0x0F, 0x0B, 0x10}, true, false},
        {"palignr 20", {0x66, 0x0F, 0x3A, 0x0F, 0x0B, 0x14}, true, false},
        {"pblendw", {0x66, 0x0F, 0x3A, 0x0E, 0x0B, 0x5A}, true, false},
        {"pblendvb", {0x66, 0x0F, 0x38, 0x10, 0x0B}, true, false},
        {"pmaddwd", {0x66, 0x0F, 0xF5, 0x0B}, true, false},
        {"pmaddubsw", {0x66, 0x0F, 0x38, 0x04, 0x0B}, true, false},
        {"pmulhw", {0x66, 0x0F, 0xE5, 0x0B}, true, false},
        {"psadbw", {0x66, 0x0F, 0xF6, 0x0B}, true, false},
        {"packusdw", {0x66, 0x0F, 0x38, 0x2B, 0x0B}, true, false},
        // The count is the low qword; the access is the whole m128.
        {"psrld", {0x66, 0x0F, 0xD2, 0x0B}, true, false},
        {"movntdqa", {0x66, 0x0F, 0x38, 0x2A, 0x0B}, true, false},
        {"aesenc", {0x66, 0x0F, 0x38, 0xDC, 0x0B}, true, false},
        {"vfmadd231ps", {0xC4, 0xE2, 0x71, 0xB8, 0x0B}, false, false},
        {"vfmaddsub231ps", {0xC4, 0xE2, 0x71, 0xB6, 0x0B}, false, false},
        {"vbroadcastf128", {0xC4, 0xE2, 0x7D, 0x1A, 0x0B}, false, false},
        {"vinsertf128", {0xC4, 0xE3, 0x75, 0x18, 0x0B, 0x01}, false, false},
        {"vaddps", {0xC5, 0xF0, 0x58, 0x0B}, false, false},
        {"vpaddd", {0xC5, 0xF1, 0xFE, 0x0B}, false, false},
        {"vpand", {0xC5, 0xF1, 0xDB, 0x0B}, false, false},
    };
    return f;
}

struct StoreForm {
    const char* name;
    std::vector<u8> code;  // `op [rbx], xmm1`
    bool aligned;
};

const std::vector<StoreForm>& store_forms() {
    static const std::vector<StoreForm> f{
        {"movaps", {0x0F, 0x29, 0x0B}, true},
        {"movdqa", {0x66, 0x0F, 0x7F, 0x0B}, true},
        {"movups", {0x0F, 0x11, 0x0B}, false},
        {"movdqu", {0xF3, 0x0F, 0x7F, 0x0B}, false},
    };
    return f;
}

enum class Tier { Stencil, Ir };

class JitLinear64VectorOperandTest : public JitLinear64Test {
protected:
    // Host pages of the data area, 16 KiB each.
    static constexpr GuestAddr kRw = kData64;
    static constexpr GuestAddr kMixed = kData64 + 0x4000;
    static constexpr GuestAddr kNone = kData64 + 0x8000;
    static constexpr GuestAddr kReadOnly = kData64 + 0xC000;
    static constexpr GuestAddr kRw2 = kData64 + 0x10000;
    // Guest pages of kMixed: RW, no access, read-only, armed PAGE_GUARD.
    static constexpr GuestAddr kMixedNone = kMixed + 0x1000;
    static constexpr GuestAddr kMixedRead = kMixed + 0x2000;
    static constexpr GuestAddr kGuard = kMixed + 0x3000;

    void SetUp() override {
        JitLinear64Test::SetUp();
        ASSERT_TRUE(m_memory->map_region(kMixed, 0x10000,
                                         MemoryProtection::ReadWrite));
        for (GuestAddr a = kRw; a < kRw2 + 0x4000; a += 8) {
            ASSERT_TRUE(m_memory->write_u64(a, pattern(a)));
        }
        protect(kMixedNone, 0x1000, MemoryProtection::None);
        protect(kMixedRead, 0x1000, MemoryProtection::Read);
        protect(kGuard, 0x1000, MemoryProtection::None);
        guard_page::arm_range(kGuard, 0x1000, kGuard, kGuard + 0x1000,
                              &m_armed, 3);
        protect(kNone, 0x4000, MemoryProtection::None);
        protect(kReadOnly, 0x4000, MemoryProtection::Read);
    }

    void TearDown() override {
        guard_page::unregister_region(kGuard);
        JitLinear64Test::TearDown();
    }

    void protect(GuestAddr at, usize size, MemoryProtection prot) {
        ASSERT_TRUE(m_memory->protect_region(at, size, prot));
    }

    // Small finite floats in every lane, so every FP form has a real result.
    static u64 pattern(GuestAddr a) {
        const u32 k = static_cast<u32>(a >> 3) & 0xFFu;
        return (u64{0x40000000u + (k << 12)} << 32) | (0x3F800000u + (k << 8));
    }

    void use_tier(Tier tier) {
        m_tier1.reset();
        m_tier0.reset();
        if (tier == Tier::Ir) m_tier1.emplace();
        else m_tier0.emplace();
        m_jit = std::make_unique<JitCompiler>(*m_memory);
        m_cache = std::make_unique<BlockCache>();
        m_jit->set_block_cache(m_cache.get());
    }

    CompiledBlock* compile(JitCompiler& jit, const std::vector<u8>& code,
                           GuestAddr at = kCode64) {
        EXPECT_TRUE(m_memory->write_bytes(at, code.data(), code.size()));
        BasicBlock block = build64(code);
        block.start_addr = at;
        EXPECT_EQ(block.byte_length, code.size()) << "test bytes do not decode";
        return jit.compile(block);
    }

    CpuState seeded(GuestAddr rbx) {
        CpuState cpu = cpu64(rbx);
        for (u8 x = 0; x < 16; ++x) {
            cpu.sse.xmm[x].u64_[0] = 0x3F8000003F000000ull + (u64{x} << 20);
            cpu.sse.xmm[x].u64_[1] = 0x4080000040400000ull + (u64{x} << 52 >> 8);
            cpu.avx.ymm_high[x].u64_[0] = 0x4000000040800000ull + x;
            cpu.avx.ymm_high[x].u64_[1] = 0x3F80000041000000ull + x;
        }
        return cpu;
    }

    static void expect_xmm(const CpuState& got, const CpuState& want) {
        for (u8 x = 0; x < 16; ++x) {
            EXPECT_EQ(got.sse.xmm[x].u64_[0], want.sse.xmm[x].u64_[0]) << "xmm" << +x;
            EXPECT_EQ(got.sse.xmm[x].u64_[1], want.sse.xmm[x].u64_[1]) << "xmm" << +x;
            EXPECT_EQ(got.avx.ymm_high[x].u64_[0], want.avx.ymm_high[x].u64_[0]) << "ymm" << +x;
            EXPECT_EQ(got.avx.ymm_high[x].u64_[1], want.avx.ymm_high[x].u64_[1]) << "ymm" << +x;
        }
    }

    static void expect_raise(const CpuState& cpu, bool write, u64 address) {
        ASSERT_TRUE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.pending_raise.code, 0xC0000005u);
        ASSERT_EQ(cpu.pending_raise.num_args, 2u);
        EXPECT_EQ(cpu.pending_raise.args[0], write ? 1u : 0u);
        EXPECT_EQ(cpu.pending_raise.args[1], address) << std::hex << address;
        EXPECT_EQ(cpu.rip, kCode64 + 3) << "RIP names the faulting instruction";
    }

    // Word positions of the hot path end at the single LDR/STR Q.
    static std::vector<u32> words_of(const CompiledBlock& cb) {
        const auto* w = static_cast<const u32*>(cb.code);
        return {w, w + cb.code_size / sizeof(u32)};
    }

    u8 m_armed = 0;
    std::optional<IrTier1FirstCompile> m_tier1;
    std::optional<IrTier0FirstCompile> m_tier0;
};

// Every form is one check byte and one LDR Q; no 8-byte halves, and no host
// NZCV save in front of the access even with a compare's flags live.
TEST_F(JitLinear64VectorOperandTest, OneCheckAndOneAccessPerOperand) {
    for (const LoadForm& f : load_forms()) {
        SCOPED_TRACE(f.name);
        use_tier(Tier::Stencil);  // one compiler per form at this address
        std::vector<u8> code{0x39, 0xC8, 0x90};  // cmp eax,ecx ; nop
        code.insert(code.end(), f.code.begin(), f.code.end());
        CompiledBlock* cb = compile(*m_jit, code);
        ASSERT_NE(cb, nullptr);
        const std::vector<u32> w = words_of(*cb);
        const auto ldr = std::find_if(w.begin(), w.end(), [](u32 x) {
            return is_linear_q_access(x, false);
        });
        ASSERT_NE(ldr, w.end()) << "no single 16-byte access";
        const u32 check = arm64::ldrb_reg(3, REG_LINEAR64_CHECK_MAP, 3);
        EXPECT_EQ(std::count(w.begin(), ldr, check), 1);
        EXPECT_EQ(std::count_if(w.begin(), w.end(), [](u32 x) {
            return (x & 0xFFFFFC00u) == 0xF8BFC000u;  // LDAPR X
        }), 0) << "an 8-byte half remains";
        EXPECT_EQ(std::count_if(w.begin(), ldr, [](u32 x) {
            return (x & kMrsNzcvMask) == (arm64::mrs_nzcv(0) & kMrsNzcvMask);
        }), 0) << "the hot path saves flags the access never writes";
        // The fence that orders the load follows it directly.
        EXPECT_EQ(*(ldr + 1), kDmbIsh);
    }
}

TEST_F(JitLinear64VectorOperandTest, LoadFaultsAreExactInBothTiers) {
    struct Place {
        const char* name;
        GuestAddr ea;
        std::optional<u64> fault;  // the address Windows reports
        bool needs_unaligned;
    };
    const u64 gp = ~u64{0};
    const std::vector<Place> places{
        {"rw", kRw + 0x100, {}, false},
        {"last 16 bytes of a host page", kRw + 0x3FF0, {}, false},
        {"mixed host page, readable page", kMixed + 0xFF0, {}, false},
        {"mixed host page, read-only page", kMixedRead + 0x20, {}, false},
        {"mixed host page, no-access page", kMixedNone + 0x40, kMixedNone + 0x40, false},
        {"armed guard page", kGuard + 0x80, kGuard + 0x80, false},
        {"no-access host page", kNone + 0x100, kNone + 0x100, false},
        {"read-only host page", kReadOnly + 0x100, {}, false},
        {"unmapped", kUnmapped64, kUnmapped64, false},
        {"above the reservation", GuestAddr{1} << 40, u64{1} << 40, false},
        {"non-canonical", GuestAddr{1} << 60, gp, false},
        {"misaligned", kRw + 0x108, {}, true},
        {"crosses a guest page into no-access", kMixedNone - 8, kMixedNone, true},
        {"crosses a host page, both readable", kMixed - 8, {}, true},
        {"crosses a host page into no-access", kNone + 0x4000 - 8, kNone + 0x3FF8, true},
        {"crosses a host page out of a guard page", kNone - 8, kNone - 8, true},
        {"crosses into read-only", kReadOnly + 0x4000 - 8, {}, true},
    };
    for (Tier tier : {Tier::Stencil, Tier::Ir}) {
        for (const LoadForm& f : load_forms()) {
            if (tier == Tier::Ir && !f.copy) continue;
            SCOPED_TRACE(::testing::Message()
                         << f.name << (tier == Tier::Ir ? " ir" : " stencil"));
            use_tier(tier);
            std::vector<u8> code{0x4C, 0x89, 0xC0};  // mov rax,r8
            code.insert(code.end(), f.code.begin(), f.code.end());
            CompiledBlock* cb = compile(*m_jit, code);
            ASSERT_NE(cb, nullptr);
            if (tier == Tier::Ir) ASSERT_TRUE(m_jit->ir_emit_active());
            // Twice over: a site that faulted once is patched to its variant.
            for (int pass = 0; pass < 2; ++pass) {
                for (const Place& p : places) {
                    SCOPED_TRACE(::testing::Message() << p.name << " pass " << pass);
                    const bool gp_fault = f.aligned && (p.ea & 15) != 0;
                    CpuState cpu = seeded(p.ea);
                    cpu.gpr.set64(8, 0x1234);
                    const CpuState before = cpu;
                    CpuState want = cpu;
                    EXPECT_EQ(execute_like_dispatcher(*m_jit, *cb, cpu),
                              JitExecResult::Continue);
                    EXPECT_EQ(cpu.gpr.get64(EAX), 0x1234u);
                    if (gp_fault || p.fault) {
                        expect_raise(cpu, false, gp_fault ? gp : *p.fault);
                        expect_xmm(cpu, before);
                        Interpreter interpreter(want, *m_memory);
                        EXPECT_EQ(interpreter.run(2), ExecResult::Exception);
                        EXPECT_EQ(interpreter.context().exception_addr,
                                  gp_fault ? gp : *p.fault) << "interpreter";
                        expect_xmm(want, before);
                        continue;
                    }
                    ASSERT_FALSE(cpu.pending_raise.active);
                    Interpreter interpreter(want, *m_memory);
                    ASSERT_EQ(interpreter.run(2), ExecResult::Continue);
                    expect_xmm(cpu, want);
                }
            }
            EXPECT_TRUE(guard_page::is_armed(kGuard + 0x80))
                << "the dispatcher, not the access, clears PAGE_GUARD";
        }
    }
}

TEST_F(JitLinear64VectorOperandTest, StoreFaultsAreExactAndWriteNothing) {
    struct Place {
        const char* name;
        GuestAddr ea;
        std::optional<u64> fault;
    };
    const std::vector<Place> places{
        {"rw", kRw + 0x100, {}},
        {"mixed host page, writable page", kMixed + 0x40, {}},
        {"mixed host page, read-only page", kMixedRead + 0x20, kMixedRead + 0x20},
        {"mixed host page, no-access page", kMixedNone + 0x40, kMixedNone + 0x40},
        {"armed guard page", kGuard + 0x80, kGuard + 0x80},
        {"no-access host page", kNone + 0x100, kNone + 0x100},
        {"read-only host page", kReadOnly + 0x100, kReadOnly + 0x100},
        {"unmapped", kUnmapped64, kUnmapped64},
        {"misaligned", kRw + 0x208, {}},
        {"crosses a guest page into no-access", kMixedNone - 8, kMixedNone},
        {"crosses a host page, both writable", kMixed - 8, {}},
        {"crosses a host page from read-only", kRw2 - 8, kRw2 - 8},
        {"last 16 bytes", kRw2 + 0x3FF0, {}},
    };
    for (Tier tier : {Tier::Stencil, Tier::Ir}) {
        for (const StoreForm& f : store_forms()) {
            SCOPED_TRACE(::testing::Message()
                         << f.name << (tier == Tier::Ir ? " ir" : " stencil"));
            use_tier(tier);
            std::vector<u8> code{0x4C, 0x89, 0xC0};  // mov rax,r8
            code.insert(code.end(), f.code.begin(), f.code.end());
            CompiledBlock* cb = compile(*m_jit, code);
            ASSERT_NE(cb, nullptr);
            if (tier == Tier::Ir) ASSERT_TRUE(m_jit->ir_emit_active());
            for (int pass = 0; pass < 2; ++pass) {
                for (const Place& p : places) {
                    SCOPED_TRACE(::testing::Message() << p.name << " pass " << pass);
                    const bool gp_fault = f.aligned && (p.ea & 15) != 0;
                    // Read around the operand through the host mapping: the
                    // guest pages may be unreadable.
                    CpuState cpu = seeded(p.ea);
                    cpu.gpr.set64(8, 0x1234);
                    cpu.sse.xmm[1].u64_[0] = 0xA0A1A2A3A4A5A600ull + pass;
                    cpu.sse.xmm[1].u64_[1] = 0xB0B1B2B3B4B5B600ull + pass;
                    const bool below_ok = p.ea != kUnmapped64 && p.ea != kNone + 0x100;
                    const auto lo = below_ok ? m_memory->read_u64(p.ea) : m_memory->read_u64(kRw);
                    EXPECT_EQ(execute_like_dispatcher(*m_jit, *cb, cpu),
                              JitExecResult::Continue);
                    if (gp_fault || p.fault) {
                        expect_raise(cpu, !gp_fault, gp_fault ? ~u64{0} : *p.fault);
                        const auto after = below_ok ? m_memory->read_u64(p.ea)
                                                    : m_memory->read_u64(kRw);
                        ASSERT_EQ(lo.is_ok(), after.is_ok());
                        if (lo.is_ok()) {
                            EXPECT_EQ(after.value(), lo.value()) << "a faulting store wrote its first half";
                        }
                        continue;
                    }
                    ASSERT_FALSE(cpu.pending_raise.active);
                    EXPECT_EQ(m_memory->read_u64(p.ea).value(), 0xA0A1A2A3A4A5A600ull + pass);
                    EXPECT_EQ(m_memory->read_u64(p.ea + 8).value(), 0xB0B1B2B3B4B5B600ull + pass);
                }
            }
        }
    }
}

// The hot path no longer saves NZCV around these loads, so the paths that call
// a helper must: a compare's flags are read after the access by SETcc.
TEST_F(JitLinear64VectorOperandTest, FlagsSurviveTheLoadsColdPaths) {
    for (const LoadForm& f : load_forms()) {
        SCOPED_TRACE(f.name);
        use_tier(Tier::Stencil);  // one compiler per form at this address
        std::vector<u8> code{0x39, 0xC8};  // cmp eax,ecx
        code.insert(code.end(), f.code.begin(), f.code.end());
        code.insert(code.end(), {0x41, 0x0F, 0x92, 0xC0});  // setb r8b
        code.insert(code.end(), {0x41, 0x0F, 0x94, 0xC1});  // sete r9b
        CompiledBlock* cb = compile(*m_jit, code);
        ASSERT_NE(cb, nullptr);
        for (GuestAddr ea : {kRw + 0x100, kMixed + 0x100, kMixedRead + 0x100,
                             f.aligned ? kRw + 0x200 : kMixed - 8,
                             f.aligned ? kRw + 0x300 : kReadOnly + 0x3FF8 - 0x1000}) {
            for (u32 ecx : {5u, 7u, 9u}) {
                SCOPED_TRACE(::testing::Message() << std::hex << ea << " ecx " << ecx);
                CpuState cpu = seeded(ea);
                cpu.gpr.set64(EAX, 7);
                cpu.gpr.set64(kRcx, ecx);
                EXPECT_EQ(execute_like_dispatcher(*m_jit, *cb, cpu),
                          JitExecResult::Continue);
                ASSERT_FALSE(cpu.pending_raise.active);
                EXPECT_EQ(cpu.gpr.get64(8) & 0xFF, 7u < ecx ? 1u : 0u);
                EXPECT_EQ(cpu.gpr.get64(9) & 0xFF, 7u == ecx ? 1u : 0u);
            }
        }
    }
}

// Another thread changes the page's protection while the block runs. Every run
// either sees the page accessible (and gets the right bytes) or raises at the
// right address; once the change has returned, the next run sees it.
TEST_F(JitLinear64VectorOperandTest, ProtectionChangedByAnotherThread) {
    struct Case { const char* name; std::vector<u8> code; bool store; };
    const std::vector<Case> cases{
        {"movaps load", {0x0F, 0x28, 0x0B}, false},
        {"paddd load", {0x66, 0x0F, 0xFE, 0x0B}, false},
        {"movaps store", {0x0F, 0x29, 0x0B}, true},
    };
    for (Tier tier : {Tier::Stencil, Tier::Ir}) {
        for (const Case& c : cases) {
            if (tier == Tier::Ir && c.code[0] == 0x66) continue;
            // A whole host page, and one guest page of a mixed host page.
            for (const auto& [page, size] : {std::pair<GuestAddr, usize>{kRw2, 0x4000},
                                             std::pair<GuestAddr, usize>{kRw2, 0x1000}}) {
                SCOPED_TRACE(::testing::Message()
                             << c.name << (tier == Tier::Ir ? " ir " : " stencil ") << size);
                use_tier(tier);
                std::vector<u8> code{0x4C, 0x89, 0xC0};
                code.insert(code.end(), c.code.begin(), c.code.end());
                CompiledBlock* cb = compile(*m_jit, code);
                ASSERT_NE(cb, nullptr);
                const MemoryProtection denied =
                    c.store ? MemoryProtection::Read : MemoryProtection::None;
                const GuestAddr ea = page + 0x140;
                CpuState reference = seeded(ea);
                ASSERT_EQ(execute_like_dispatcher(*m_jit, *cb, reference),
                          JitExecResult::Continue);
                ASSERT_FALSE(reference.pending_raise.active);

                std::atomic<bool> stop{false};
                std::atomic<u32> flips{0};
                std::thread other([&] {
                    while (!stop.load(std::memory_order_relaxed)) {
                        (void)m_memory->protect_region(page, size, denied);
                        (void)m_memory->protect_region(page, size,
                                                       MemoryProtection::ReadWrite);
                        flips.fetch_add(1, std::memory_order_relaxed);
                    }
                });
                u32 raised = 0, done = 0, wrong = 0;
                for (u32 i = 0; i < 200000 && (i < 20000 || raised == 0 || done == 0); ++i) {
                    CpuState cpu = seeded(ea);
                    (void)execute_like_dispatcher(*m_jit, *cb, cpu);
                    if (cpu.pending_raise.active) {
                        ++raised;
                        wrong += cpu.pending_raise.code != 0xC0000005u ||
                                 cpu.pending_raise.args[0] != (c.store ? 1u : 0u) ||
                                 cpu.pending_raise.args[1] != ea ||
                                 cpu.rip != kCode64 + 3;
                    } else {
                        ++done;
                        wrong += cpu.sse.xmm[1].u64_[0] != reference.sse.xmm[1].u64_[0] ||
                                 cpu.sse.xmm[1].u64_[1] != reference.sse.xmm[1].u64_[1];
                    }
                }
                stop.store(true);
                other.join();
                EXPECT_EQ(wrong, 0u);
                EXPECT_GT(flips.load(), 0u);
                EXPECT_GT(done, 0u);
                protect(page, size, denied);
                CpuState cpu = seeded(ea);
                (void)execute_like_dispatcher(*m_jit, *cb, cpu);
                expect_raise(cpu, c.store, ea);
                protect(page, size, MemoryProtection::ReadWrite);
                cpu = seeded(ea);
                (void)execute_like_dispatcher(*m_jit, *cb, cpu);
                EXPECT_FALSE(cpu.pending_raise.active);
            }
        }
    }
}

// One thread stores {n, n} with MOVAPS; another reads the operand through each
// kind of lowering. A load made of two 8-byte halves returns {n, n+1}.
TEST_F(JitLinear64VectorOperandTest, AlignedSixteenBytesAreNeverTorn) {
    const GuestAddr ea = kRw + 0x180;
    const std::vector<std::pair<const char*, std::vector<u8>>> readers{
        {"movaps xmm1,[rbx]", {0x0F, 0x28, 0x0B}},
        // xmm1 is zero on entry, so these leave the operand itself in it.
        {"paddq xmm1,[rbx]", {0x66, 0x0F, 0xD4, 0x0B}},
        {"orps xmm1,[rbx]", {0x0F, 0x56, 0x0B}},
        {"pshufd xmm1,[rbx],0xe4", {0x66, 0x0F, 0x70, 0x0B, 0xE4}},
        {"vpor xmm1,xmm1,[rbx]", {0xC5, 0xF1, 0xEB, 0x0B}},
    };
    use_tier(Tier::Stencil);
    JitCompiler writer(*m_memory);
    BlockCache writer_cache;
    writer.set_block_cache(&writer_cache);
    CompiledBlock* store = compile(writer, {0x0F, 0x29, 0x0B}, kCode64 + 0x800);
    ASSERT_NE(store, nullptr);
    for (const auto& [name, code] : readers) {
        SCOPED_TRACE(name);
        CompiledBlock* load = compile(*m_jit, code);
        ASSERT_NE(load, nullptr);
        ASSERT_TRUE(m_memory->write_u64(ea, 0));
        ASSERT_TRUE(m_memory->write_u64(ea + 8, 0));
        std::atomic<bool> stop{false};
        std::thread other([&] {
            for (u64 n = 1; !stop.load(std::memory_order_relaxed); ++n) {
                CpuState cpu = cpu64(ea);
                cpu.rip = kCode64 + 0x800;
                cpu.sse.xmm[1].u64_[0] = n;
                cpu.sse.xmm[1].u64_[1] = n;
                (void)writer.execute(*store, cpu);
            }
        });
        u32 torn = 0, backwards = 0;
        u64 last = 0;
        for (u32 i = 0; i < 300000; ++i) {
            CpuState cpu = cpu64(ea);
            (void)m_jit->execute(*load, cpu);
            const u64 lo = cpu.sse.xmm[1].u64_[0], hi = cpu.sse.xmm[1].u64_[1];
            torn += lo != hi;
            backwards += lo < last;
            last = lo;
        }
        stop.store(true);
        other.join();
        EXPECT_EQ(torn, 0u);
        EXPECT_EQ(backwards, 0u);
        EXPECT_GT(last, 0u) << "the reader never overlapped the writer";
    }
}

// Message passing: `movaps [data],xmm1 ; mov [flag],rax` against
// `mov rax,[flag] ; op xmm1,[data]`, and the same with the vector access as
// the flag. TSO forbids seeing the new flag with the old data.
TEST_F(JitLinear64VectorOperandTest, VectorAccessesKeepLoadAndStoreOrder) {
    const GuestAddr base = kRw + 0x400;  // rbx: flag; rbx+0x800: data
    struct Case { const char* name; std::vector<u8> writer, reader; bool vector_flag; };
    const std::vector<Case> cases{
        {"vector data, scalar flag",
         {0x0F, 0x29, 0x8B, 0x00, 0x08, 0x00, 0x00,        // movaps [rbx+800h],xmm1
          0x48, 0x89, 0x03},                               // mov [rbx],rax
         {0x48, 0x8B, 0x03,                                // mov rax,[rbx]
          0x66, 0x0F, 0xD4, 0x8B, 0x00, 0x08, 0x00, 0x00}, // paddq xmm1,[rbx+800h]
         false},
        {"scalar data, vector flag",
         {0x48, 0x89, 0x83, 0x00, 0x08, 0x00, 0x00,        // mov [rbx+800h],rax
          0x0F, 0x29, 0x0B},                               // movaps [rbx],xmm1
         {0x66, 0x0F, 0xD4, 0x0B,                          // paddq xmm1,[rbx]
          0x48, 0x8B, 0x83, 0x00, 0x08, 0x00, 0x00},       // mov rax,[rbx+800h]
         true},
    };
    use_tier(Tier::Stencil);
    for (const Case& c : cases) {
        SCOPED_TRACE(c.name);
        JitCompiler writer(*m_memory);
        BlockCache writer_cache;
        writer.set_block_cache(&writer_cache);
        CompiledBlock* store = compile(writer, c.writer, kCode64 + 0x800);
        CompiledBlock* load = compile(*m_jit, c.reader, kCode64 + 0x1000);
        ASSERT_NE(store, nullptr);
        ASSERT_NE(load, nullptr);
        for (u64 off : {0x000u, 0x008u, 0x800u, 0x808u})
            ASSERT_TRUE(m_memory->write_u64(base + off, 0));
        std::atomic<bool> stop{false};
        std::thread other([&] {
            for (u64 n = 1; !stop.load(std::memory_order_relaxed); ++n) {
                CpuState cpu = cpu64(base);
                cpu.rip = kCode64 + 0x800;
                cpu.gpr.set64(EAX, n);
                cpu.sse.xmm[1].u64_[0] = n;
                cpu.sse.xmm[1].u64_[1] = n;
                (void)writer.execute(*store, cpu);
            }
        });
        u32 reordered = 0;
        u64 seen = 0;
        for (u32 i = 0; i < 300000; ++i) {
            CpuState cpu = cpu64(base);
            cpu.rip = kCode64 + 0x1000;
            (void)m_jit->execute(*load, cpu);
            const u64 vec = cpu.sse.xmm[1].u64_[0], gpr = cpu.gpr.get64(EAX);
            const u64 flag = c.vector_flag ? vec : gpr;
            const u64 data = c.vector_flag ? gpr : vec;
            reordered += data < flag;
            seen = flag;
        }
        stop.store(true);
        other.join();
        EXPECT_EQ(reordered, 0u) << "the data is older than the flag";
        EXPECT_GT(seen, 0u);
    }
}

}  // namespace
