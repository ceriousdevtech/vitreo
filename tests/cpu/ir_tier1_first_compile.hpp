// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file ir_tier1_first_compile.hpp
/// @brief Scopes that pin which tier a block's first compile uses.
///
/// The IR backend suites compile a block once and assert on the IR's
/// emission; they pin the threshold to 0 (IrTier1FirstCompile) so that holds
/// whatever VITREO_JIT_IR_TIER_THRESHOLD says. The default threshold is 1
/// (IR on first compile, jit_compiler_cold_residency.hpp), so suites that
/// assert stencil (tier-0) emission or tier-0-only features pin tiering on
/// (IrTier0FirstCompile); the tier-up itself is test_jit_ir_tier.cpp's.

#pragma once

#include "core/cpu/jit/jit_compiler.hpp"

namespace vitreo::cpu::jit::test {

struct IrTier1FirstCompile {
    IrTier1FirstCompile() { JitCompiler::set_ir_tier_threshold_for_test(0); }
    ~IrTier1FirstCompile() { JitCompiler::set_ir_tier_threshold_for_test(-1); }
    IrTier1FirstCompile(const IrTier1FirstCompile&) = delete;
    IrTier1FirstCompile& operator=(const IrTier1FirstCompile&) = delete;
};

/// First compiles are tier 0 (stencils plus an entry counter) for the
/// scope's duration: the threshold is pinned to the former default, 512.
struct IrTier0FirstCompile {
    static constexpr int kTieredThreshold = 512;
    IrTier0FirstCompile() { JitCompiler::set_ir_tier_threshold_for_test(kTieredThreshold); }
    ~IrTier0FirstCompile() { JitCompiler::set_ir_tier_threshold_for_test(-1); }
    IrTier0FirstCompile(const IrTier0FirstCompile&) = delete;
    IrTier0FirstCompile& operator=(const IrTier0FirstCompile&) = delete;
};

}  // namespace vitreo::cpu::jit::test
