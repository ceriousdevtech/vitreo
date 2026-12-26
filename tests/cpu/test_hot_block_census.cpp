// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file test_hot_block_census.cpp
/// @brief Offline census of the code the JIT emits for a set of hot guest
///        blocks, weighted by sampled time. A measurement tool, not a check:
///        skipped unless VITREO_HOT_CENSUS names an input file.
///
/// Input: one block per line, `<guest rip hex>\t<weight>\t<guest bytes hex>`,
/// e.g. built from a VITREO_JIT_MAP capture and the guest image on disk. Each
/// block is compiled from scratch on the stencil tier (with emit attribution)
/// and, when the x64 IR is enabled (VITREO_JIT_IR=64), on the IR tier. The
/// report gives hot ARM words per guest instruction and, for the stencil
/// tier, the emit-attribution category split, each weighted by the block's
/// sampled time. Static words, not executed words: a guide to where emitted
/// code goes, not a timing.

#if defined(__aarch64__)
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "core/cpu/decode/decoder.hpp"
#include "core/cpu/jit/jit_compile_memo.hpp"
#include "core/cpu/jit/jit_compiler.hpp"
#include "core/cpu/jit/linear_fault.hpp"
#include "core/cpu/jit/translation_store.hpp"
#include "core/memory/guest_memory.hpp"
#include "ir_tier1_first_compile.hpp"

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;

namespace {

struct CensusBlock {
    u64 rip = 0;
    double weight = 0;
    std::vector<u8> bytes;
};

std::vector<CensusBlock> read_census(const char* path) {
    std::vector<CensusBlock> out;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream fields(line);
        std::string rip, weight, hex;
        if (!(fields >> rip >> weight >> hex)) continue;
        CensusBlock b;
        b.rip = std::stoull(rip, nullptr, 16);
        b.weight = std::stod(weight);
        for (usize i = 0; i + 1 < hex.size(); i += 2)
            b.bytes.push_back(static_cast<u8>(std::stoul(hex.substr(i, 2), nullptr, 16)));
        if (!b.bytes.empty()) out.push_back(std::move(b));
    }
    return out;
}

const char* category_name(u32 c) {
    static const char* names[] = {"prologue", "body", "address", "mem_fast",
                                  "flags", "gpr_state", "rip", "helper",
                                  "guard", "exit_link", "exit_probe",
                                  "exit_dispatch", "exit_other", "raise",
                                  "cold_mem", "cold_arms", "other"};
    return c < sizeof(names) / sizeof(names[0]) ? names[c] : "?";
}

struct TierTotals {
    double weight = 0;        // sum of weights of blocks that compiled
    double hot_words = 0;     // weighted hot words
    double guest_insns = 0;   // weighted guest instructions
    double cold_words = 0;
    u32 blocks = 0, failed = 0;
};

TEST(HotBlockCensus, WeightedEmittedWords) {
    const char* path = std::getenv("VITREO_HOT_CENSUS");
    if (path == nullptr || path[0] == '\0')
        GTEST_SKIP() << "set VITREO_HOT_CENSUS to a census input file";
    const auto blocks = read_census(path);
    ASSERT_FALSE(blocks.empty());

    const bool memo = JitCompileMemo::s_compiled_memo_enabled.exchange(false);
    // The runtime enables block linking once after JIT init; without it every
    // exit compiles to its unlinked dispatch shape. Compile-only here, so no
    // stale chain can be entered.
    const bool linking = JitCompiler::jit_link_enabled();
    JitCompiler::enable_jit_link();
    GuestMemory memory;
    // Production x64 guests run on the linear64 hardware-protected memory
    // model, whose inline accesses are much shorter than the region-cache
    // path; VITREO_TEST_IR_LINEAR64 selects it here as IrEmit64Memory does.
    const bool linear = std::getenv("VITREO_TEST_IR_LINEAR64") != nullptr;
    constexpr usize reservation = usize{16} << 30;
    if (linear) {
        ASSERT_TRUE(install_linear_fault_handler());
        ASSERT_TRUE(memory.enable_linear_reservation(reservation));
        ASSERT_TRUE(memory.enable_linear_hardware_protection());
        ASSERT_TRUE(register_linear_reservation(memory.linear_base(), reservation));
    }
    std::set<u64> mapped;
    for (const auto& b : blocks) {
        for (u64 page = b.rip & ~u64{0xFFF}; page < b.rip + b.bytes.size();
             page += 0x1000) {
            if (mapped.insert(page).second) {
                ASSERT_TRUE(memory.map_region(page, 0x1000,
                                              MemoryProtection::ReadWriteExecute));
            }
        }
        ASSERT_TRUE(memory.write_bytes(b.rip, b.bytes.data(), b.bytes.size()));
    }
    // VITREO_HOT_CENSUS_VOLATILE: the sampled modules' MSVC volatile metadata
    // ("m <base> <end>", then "r <rva> <size>" / "a <rva>" lines, hex), so an
    // image census prices the relaxed accesses (GuestVolatileMetadata).
    // Registered after the writes above, which mark the pages modified.
    if (const char* vpath = std::getenv("VITREO_HOT_CENSUS_VOLATILE")) {
        std::FILE* vf = std::fopen(vpath, "r");
        ASSERT_NE(vf, nullptr) << vpath;
        VolatileMetadataModule mod;
        char kind = 0;
        unsigned long long x = 0, y = 0;
        char line[128];
        const auto flush = [&] {
            if (mod.end > mod.base) {
                std::sort(mod.accesses.begin(), mod.accesses.end());
                std::sort(mod.ranges.begin(), mod.ranges.end());
                memory.volatile_metadata().register_module(std::move(mod));
            }
            mod = VolatileMetadataModule{};
        };
        while (std::fgets(line, sizeof line, vf)) {
            const int n = std::sscanf(line, " %c %llx %llx", &kind, &x, &y);
            if (n >= 3 && kind == 'm') {
                flush();
                mod.base = x;
                mod.end = y;
            } else if (n >= 3 && kind == 'r') {
                mod.ranges.emplace_back(static_cast<u32>(x), static_cast<u32>(y));
            } else if (n >= 2 && kind == 'a') {
                mod.accesses.push_back(static_cast<u32>(x));
            }
        }
        flush();
        std::fclose(vf);
    }

    const auto decode = [&](const CensusBlock& b, BasicBlock& block) {
        block = BasicBlock{};
        block.start_addr = b.rip;
        block.is_64bit = true;
        MemoryByteReader reader(b.bytes.data(), b.bytes.size());
        while (reader.remaining()) {
            DecodedInstruction insn;
            if (decode_instruction(reader, DecodeMode::Mode64, insn) !=
                DecodeError::Success) break;
            block.instructions.push_back(insn);
        }
        block.byte_length = static_cast<u32>(reader.position());
        block.instruction_count = static_cast<u32>(block.instructions.size());
        return block.instruction_count > 0;
    };

    TierTotals stencil, ir;
    double cat_hot[EmitAttribution::Count]{};
    double cat_cold[EmitAttribution::Count]{};
    const bool ir_on = JitCompiler::ir_enabled_for(true);
    std::FILE* per_block = nullptr;
    if (const char* rows = std::getenv("VITREO_HOT_CENSUS_ROWS"))
        per_block = std::fopen(rows, "w");
    // VITREO_HOT_CENSUS_LAYOUT: per block, the stencil hot part as one tag
    // letter per word (see kTagLetters) plus its words, for layout studies.
    std::FILE* layout = nullptr;
    if (const char* path = std::getenv("VITREO_HOT_CENSUS_LAYOUT"))
        layout = std::fopen(path, "w");
    static const char kTagLetters[] = "PBAMFGRHULQDOXCK?";

    for (const auto& b : blocks) {
        BasicBlock block;
        if (!decode(b, block)) { ++stencil.failed; continue; }
        const double insns = block.instruction_count;

        // Stencil tier, attributed.
        u32 s_words = 0;
        {
            JitCompiler jit(memory);
            reset_emit_attribution();
            set_emit_attribution(true);
            auto* native = jit.compile(block);
            set_emit_attribution(false);
            if (native == nullptr || jit.ir_emit_active()) {
                ++stencil.failed;
            } else {
                const auto a = emit_attribution();
                s_words = native->code_size / 4;
                stencil.weight += b.weight;
                stencil.hot_words += b.weight * s_words;
                stencil.cold_words += b.weight * (native->cold_size / 4.0);
                stencil.guest_insns += b.weight * insns;
                ++stencil.blocks;
                for (u32 c = 0; c < EmitAttribution::Count; ++c) {
                    cat_hot[c] += b.weight * static_cast<double>(a.hot[c]);
                    cat_cold[c] += b.weight * static_cast<double>(a.cold[c]);
                }
                if (layout) {
                    std::vector<u8> tags;
                    usize hot = 0;
                    last_block_emit_tags(tags, hot);
                    hot = std::min<usize>(hot, native->code_size / 4);
                    std::fprintf(layout, "%#llx\t%.0f\t%u\t%u\t",
                                 static_cast<unsigned long long>(b.rip), b.weight,
                                 block.instruction_count, native->link_code_offset);
                    for (usize i = 0; i < hot; ++i)
                        std::fputc(i < tags.size() && tags[i] < sizeof(kTagLetters) - 1
                                       ? kTagLetters[tags[i]] : '?', layout);
                    std::fputc('\t', layout);
                    const auto* w = static_cast<const u32*>(native->code);
                    for (usize i = 0; i < hot; ++i) std::fprintf(layout, "%08x", w[i]);
                    std::fputc('\n', layout);
                }
            }
        }
        // IR tier.
        u32 i_words = 0;
        if (ir_on) {
            BasicBlock again;
            decode(b, again);
            JitCompiler jit(memory);
            vitreo::cpu::jit::test::IrTier1FirstCompile tier1;
            const bool lowered = jit.ir_build_block(again).ok;
            auto* native = lowered ? jit.compile(again) : nullptr;
            if (native == nullptr || !jit.ir_emit_active()) {
                ++ir.failed;
            } else {
                i_words = native->code_size / 4;
                ir.weight += b.weight;
                ir.hot_words += b.weight * i_words;
                ir.cold_words += b.weight * (native->cold_size / 4.0);
                ir.guest_insns += b.weight * insns;
                ++ir.blocks;
            }
        }
        if (per_block) {
            std::fprintf(per_block, "%#llx\t%.0f\t%u\t%u\t%u\n",
                         static_cast<unsigned long long>(b.rip), b.weight,
                         block.instruction_count, s_words, i_words);
        }
    }
    // VITREO_HOT_CENSUS_IMAGE: the shape production runs for hot blocks of a
    // translation image -- image-mode emission (inline TSO, uncounted), IR
    // tier 1 where the IR accepts the block -- with the hot part's words
    // attributed per category. Weighted by sampled time, hot part only.
    if (std::getenv("VITREO_HOT_CENSUS_IMAGE") != nullptr) {
        double img_cat[EmitAttribution::Count]{};
        double img_words = 0, img_cold = 0, img_insns = 0, img_weight = 0;
        u32 img_blocks = 0, img_declined = 0;
        std::FILE* img_layout = nullptr;
        if (const char* path = std::getenv("VITREO_HOT_CENSUS_IMAGE_LAYOUT"))
            img_layout = std::fopen(path, "w");
        for (const auto& b : blocks) {
            BasicBlock block;
            if (!decode(b, block)) continue;
            JitCompiler jit(memory);
            vitreo::cpu::jit::test::IrTier1FirstCompile tier1;
            StoredEmission em;
            reset_emit_attribution();
            set_emit_attribution(true);
            const bool ok = jit.compile_for_image(block, em);
            set_emit_attribution(false);
            if (!ok) { ++img_declined; continue; }
            std::vector<u8> tags;
            usize hot = 0;
            last_block_emit_tags(tags, hot);
            hot = em.hot_end_pos != 0 ? em.hot_end_pos : em.words.size();
            ++img_blocks;
            img_weight += b.weight;
            img_insns += b.weight * block.instruction_count;
            img_words += b.weight * static_cast<double>(hot);
            img_cold += b.weight * static_cast<double>(em.words.size() - hot);
            for (usize i = 0; i < hot && i < tags.size(); ++i)
                img_cat[tags[i] < EmitAttribution::Count ? tags[i] : EmitAttribution::Other] += b.weight;
            if (img_layout) {
                std::fprintf(img_layout, "%#llx\t%.0f\t%u\t%u\t",
                             static_cast<unsigned long long>(b.rip), b.weight,
                             block.instruction_count, em.link_entry_pos * 4);
                for (usize i = 0; i < hot; ++i)
                    std::fputc(i < tags.size() && tags[i] < sizeof(kTagLetters) - 1
                                   ? kTagLetters[tags[i]] : '?', img_layout);
                std::fputc('\t', img_layout);
                for (usize i = 0; i < hot; ++i) std::fprintf(img_layout, "%08x", em.words[i]);
                std::fputc('\n', img_layout);
            }
        }
        if (img_layout) std::fclose(img_layout);
        std::printf("[census] image   blocks=%u declined=%u weight=%.0f hot ARM words/guest insn=%.2f "
                    "(cold %.2f)\n", img_blocks, img_declined, img_weight,
                    img_insns > 0 ? img_words / img_insns : 0.0,
                    img_insns > 0 ? img_cold / img_insns : 0.0);
        for (u32 c = 0; c < EmitAttribution::Count; ++c) {
            if (img_cat[c] == 0) continue;
            std::printf("[census] image   %-13s hot %5.1f%%  %.2f words/guest insn\n",
                        category_name(c), img_words > 0 ? 100.0 * img_cat[c] / img_words : 0.0,
                        img_insns > 0 ? img_cat[c] / img_insns : 0.0);
        }
    }
    if (per_block) std::fclose(per_block);
    if (layout) std::fclose(layout);
    JitCompileMemo::s_compiled_memo_enabled.store(memo);
    if (!linking) JitCompiler::disable_jit_link();
    std::printf("[census] memory model: %s\n", linear ? "linear64" : "region cache");
    if (linear) unregister_linear_reservation(memory.linear_base());

    const auto report = [](const char* name, const TierTotals& t) {
        std::printf("[census] %-7s blocks=%u failed=%u weight=%.0f "
                    "hot ARM words/guest insn=%.2f (cold %.2f)\n",
                    name, t.blocks, t.failed, t.weight,
                    t.guest_insns > 0 ? t.hot_words / t.guest_insns : 0.0,
                    t.guest_insns > 0 ? t.cold_words / t.guest_insns : 0.0);
    };
    report("stencil", stencil);
    if (ir_on) report("ir", ir);
    double total = 0;
    for (u32 c = 0; c < EmitAttribution::Count; ++c) total += cat_hot[c];
    for (u32 c = 0; c < EmitAttribution::Count; ++c) {
        if (cat_hot[c] == 0 && cat_cold[c] == 0) continue;
        std::printf("[census] stencil %-13s hot %5.1f%%  %.2f words/guest insn"
                    "  (cold %.2f)\n",
                    category_name(c), total > 0 ? 100.0 * cat_hot[c] / total : 0.0,
                    stencil.guest_insns > 0 ? cat_hot[c] / stencil.guest_insns : 0.0,
                    stencil.guest_insns > 0 ? cat_cold[c] / stencil.guest_insns : 0.0);
    }
    EXPECT_GT(stencil.blocks, 0u);
}

}  // namespace
#endif  // __aarch64__
