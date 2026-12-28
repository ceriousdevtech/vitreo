// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file test_x64_corpus.cpp
/// @brief Programs with recorded Intel results (x64_corpus_runner.hpp), run by
///        the interpreter and by each translated tier.
///
/// tests/cpu/x64_corpus holds short excerpts of a larger generated set, each
/// named after the case that its programs cover.

#include <gtest/gtest.h>

#include "x64_corpus_runner.hpp"

#include <string>

#if defined(__aarch64__)

namespace {

using namespace vitreo;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test::x64_corpus;

struct LinksOn {
    bool before = JitCompiler::jit_link_enabled();
    LinksOn() { JitCompiler::enable_jit_link(); }
    ~LinksOn() { if (!before) JitCompiler::disable_jit_link(); }
};

/// The recorded end of every run of @p file, in every tier.
void run_file(const char* file, u32 programs) {
    const LinksOn links;
    Machine machine;
    ASSERT_TRUE(machine.prepare());
    u32 read = 0;
    u64 promoted = 0;
    ASSERT_TRUE(for_each_program(
        (std::string(VITREO_TEST_SOURCE_DIR) + "/x64_corpus/" + file).c_str(),
        [&](const Program& program) {
            ++read;
            for (const Tier tier : {Tier::Interpreter, Tier::Stencils, Tier::Optimized,
                                    Tier::Promoted}) {
                for (const std::string& line : machine.run(program, tier)) ADD_FAILURE() << line;
                for (const std::string& line : machine.take_refused())
                    ADD_FAILURE() << "no native code: " << line;
                // A tier that left the work to another one proves nothing.
                const Machine::Counts counts = machine.take_counts();
                if (tier == Tier::Interpreter) continue;
                EXPECT_GT(counts.entered, 0u) << program.id << " " << tier_name(tier);
                EXPECT_EQ(counts.interpreted, 0u) << program.id << " " << tier_name(tier);
                if (tier == Tier::Optimized && JitCompiler::ir_enabled_for(true))
                    EXPECT_GT(counts.optimized, 0u) << program.id;
                if (tier == Tier::Promoted) promoted += counts.optimized;
            }
        }));
    EXPECT_EQ(read, programs);
    // Not every program enters a block often enough; every file has some that do.
    if (JitCompiler::ir_enabled_for(true))
        EXPECT_GT(promoted, 0u) << "no block went from tier 0 to tier 1";
}

TEST(X64Corpus, AFaultingCompareExchangeNamesItsInstruction) {
    run_file("cmpxchg_fault.jsonl", 11);
}

TEST(X64Corpus, AnImmediateBitNumberStaysInsideTheOperand) {
    run_file("bit_number.jsonl", 20);
}

TEST(X64Corpus, AFaultingReadModifyWriteIsAWrite) {
    run_file("rewrite_fault.jsonl", 10);
}

TEST(X64Corpus, AQuotientThatDoesNotFitIsAnOverflow) {
    run_file("divide_overflow.jsonl", 10);
}

}  // namespace
#endif
