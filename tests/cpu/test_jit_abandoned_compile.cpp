// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// A compile that is given up part way must leave nothing for the next one. The
// lists of out-of-line code to emit hold word positions of the attempt that
// recorded them; one that survives makes the next block branch to an arm of
// the abandoned block, from whatever instruction sits at that position.

#include "jit_linear_fixture.hpp"

#include <algorithm>

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test;

namespace {

// With the delegates off, CPUID inside the span of a forward branch is an
// instruction the compiler can neither translate nor leave the block at.
constexpr const char* kNoDelegate = "VITREO_JIT_NO_DELEGATE";

usize words(const CompiledBlock& block) {
    usize n = 0;
    for (const WordRange& r : block_word_ranges(block)) n += static_cast<usize>(r.end - r.begin);
    return n;
}

TEST_F(JitLinear64Test, AnAbandonedCompileLeavesNoAlignmentCheck) {
    ScopedEnvironmentFlag no_delegate(kNoDelegate, "1");
    const std::vector<u8> abandoned = {
        0x0F, 0x28, 0x0B,        // movaps xmm1, [rbx]
        0x85, 0xC0,              // test eax, eax
        0x74, 0x02,              // jz over
        0x0F, 0xA2,              // cpuid
        0x01, 0xC8,              // over: add eax, ecx
    };
    const std::vector<u8> next = {
        0x48, 0x8B, 0x03,        // mov rax, [rbx]
        0x48, 0x01, 0xC1,        // add rcx, rax
        0x48, 0x89, 0x4B, 0x08,  // mov [rbx+8], rcx
        0x48, 0x8B, 0x53, 0x10,  // mov rdx, [rbx+10h]
    };
    ASSERT_TRUE(m_memory->write_bytes(kCode64, next.data(), next.size()));
    JitCompiler clean(*m_memory);
    CompiledBlock* expected = clean.compile(build64(next));
    ASSERT_NE(expected, nullptr);

    ScopedCompileMemoIsolation isolate;
    ASSERT_TRUE(m_memory->write_bytes(kCode64, abandoned.data(), abandoned.size()));
    ASSERT_EQ(m_jit->compile(build64(abandoned)), nullptr);
    ASSERT_TRUE(m_memory->write_bytes(kCode64, next.data(), next.size()));
    CompiledBlock* actual = m_jit->compile(build64(next));
    ASSERT_NE(actual, nullptr);
    EXPECT_EQ(words(*actual), words(*expected));

    const u64 values[3] = {5, 0, 9};
    ASSERT_TRUE(m_memory->write_bytes(kData64, reinterpret_cast<const u8*>(values), 24));
    CpuState cpu = cpu64(kData64);
    cpu.gpr.set64(static_cast<int>(RegIndex::RCX), 7);
    (void)execute_like_dispatcher(*m_jit, *actual, cpu);
    EXPECT_FALSE(cpu.pending_raise.active);
    EXPECT_EQ(cpu.gpr.get64(static_cast<int>(RegIndex::RCX)), 12u);
    EXPECT_EQ(cpu.gpr.get64(static_cast<int>(RegIndex::RDX)), 9u);
}

/// A word without what depends on where the block was placed: branch
/// displacements and ADR / ADRP immediates.
u32 placed_word(u32 w) {
    if ((w & 0x7C000000u) == 0x14000000u) return w & 0xFC000000u;  // B, BL
    if ((w & 0x7E000000u) == 0x34000000u) return w & 0xFF00001Fu;  // CBZ, CBNZ
    if ((w & 0x7E000000u) == 0x36000000u) return w & 0xFFF8001Fu;  // TBZ, TBNZ
    if ((w & 0xFF000000u) == 0x54000000u) return w & 0xFF00001Fu;  // B.cond
    if ((w & 0x1F000000u) == 0x10000000u) return w & 0x9F00001Fu;  // ADR, ADRP
    return w;
}

std::vector<u32> placed_words(const CompiledBlock& block) {
    std::vector<u32> out;
    for (const WordRange& r : block_word_ranges(block)) {
        for (const u32* w = r.begin; w != r.end; ++w) out.push_back(placed_word(*w));
    }
    return out;
}

// Every kind of block after every kind of abandoned one: the code is that of
// a compiler that never abandoned anything.
TEST_F(JitLinear64Test, AnAbandonedCompileLeavesTheNextBlockAsItWas) {
    ScopedEnvironmentFlag no_delegate(kNoDelegate, "1");
    ScopedCompileMemoIsolation isolate;
    const std::vector<std::vector<u8>> bodies = {
        {0x0F, 0x28, 0x0B, 0x0F, 0x58, 0xC1, 0x0F, 0x29, 0x43, 0x10},  // movaps / addps / movaps
        {0x0F, 0x10, 0x0B, 0x0F, 0x11, 0x4B, 0x18},                    // movups load and store
        {0xF3, 0x0F, 0x10, 0x03, 0xF3, 0x0F, 0x5D, 0x43, 0x04},        // movss / minss
        {0x51, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x0B,
         0x48, 0x83, 0xC4, 0x20, 0x59},                                // push / sub / mov / add / pop
        {0x48, 0x89, 0x4B, 0x08, 0x48, 0x8B, 0x53, 0x10},              // store / load
        {0xF0, 0x48, 0x0F, 0xC1, 0x0B},                                // lock xadd
        {0x48, 0x31, 0xD2, 0x48, 0xF7, 0xF1},                          // xor / div
        {0x48, 0x39, 0xC8, 0x0F, 0x92, 0xC2, 0x48, 0x11, 0xC8},        // cmp / setb / adc
        {0x48, 0xD3, 0xE0, 0x48, 0xD1, 0xC9},                          // shl cl / ror 1
        {0xF3, 0x48, 0xAB},                                            // rep stosq
        {0xDD, 0x03, 0xDC, 0x43, 0x08, 0xDD, 0x5B, 0x10},              // fld / fadd / fstp
        {0x66, 0x0F, 0x38, 0x00, 0x0B, 0x66, 0x0F, 0x3A, 0x0F, 0xC1, 0x04},  // pshufb / palignr
        {0xFF, 0x13},                                                  // call [rbx]
        {0xE8, 0x10, 0x00, 0x00, 0x00},                                // call
        {0xC3},                                                        // ret
        {0x85, 0xC0, 0x74, 0x03, 0x48, 0xFF, 0xC1, 0x48, 0x01, 0xC8},  // jz over inc
        {0x48, 0xFF, 0xC9, 0x75, 0xFB},                                // dec / jnz self
    };
    const auto compile = [&](JitCompiler& jit, const std::vector<u8>& bytes) {
        EXPECT_TRUE(m_memory->write_bytes(kCode64, bytes.data(), bytes.size()));
        return jit.compile(build64(bytes));
    };
    // A word that differs between two clean compiles (a counter's address, the
    // block's number) says nothing about the abandoned one.
    std::vector<std::vector<u32>> expected;
    std::vector<std::vector<bool>> stable;
    usize compared = 0;
    for (const auto& body : bodies) {
        std::vector<std::vector<u32>> seen;
        for (int i = 0; i < 3; ++i) {
            JitCompiler clean(*m_memory);
            CompiledBlock* block = compile(clean, body);
            ASSERT_NE(block, nullptr);
            seen.push_back(placed_words(*block));
            ASSERT_EQ(seen.back().size(), seen.front().size());
        }
        std::vector<bool> same(seen[0].size());
        for (usize i = 0; i < same.size(); ++i) {
            same[i] = seen[0][i] == seen[1][i] && seen[0][i] == seen[2][i];
            compared += same[i];
        }
        EXPECT_GT(std::count(same.begin(), same.end(), true),
                  static_cast<std::ptrdiff_t>(same.size() * 3 / 4));
        expected.push_back(std::move(seen[0]));
        stable.push_back(std::move(same));
    }
    ASSERT_GT(compared, 0u);
    u32 abandoned = 0;
    for (usize a = 0; a < bodies.size(); ++a) {
        std::vector<u8> bytes = bodies[a];
        bytes.insert(bytes.end(), {0x85, 0xC0, 0x74, 0x02, 0x0F, 0xA2, 0x01, 0xC8});
        for (usize b = 0; b < bodies.size(); ++b) {
            JitCompiler jit(*m_memory);
            abandoned += compile(jit, bytes) == nullptr;
            CompiledBlock* block = compile(jit, bodies[b]);
            ASSERT_NE(block, nullptr);
            const std::vector<u32> got = placed_words(*block);
            ASSERT_EQ(got.size(), expected[b].size()) << "body " << b << " after " << a;
            for (usize i = 0; i < got.size(); ++i) {
                if (!stable[b][i] || got[i] == expected[b][i]) continue;
                ADD_FAILURE() << "body " << b << " after " << a << ": word " << i << " is "
                              << std::hex << got[i] << ", not " << expected[b][i];
                break;
            }
        }
    }
    EXPECT_GT(abandoned, bodies.size() * bodies.size() / 2);
}

}  // namespace
