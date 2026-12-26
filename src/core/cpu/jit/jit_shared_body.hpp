// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include "jit_code_arena.hpp"
#include <atomic>

namespace vitreo::cpu::jit::shared_body {

// Only code inside the caller's chunk can share its lifetime. The arena
// clears this directory after the last reader drains, not at retirement:
// a retired caller may still need to take a precise fault. A full directory
// or an unrepresented chunk simply keeps its ordinary private lowering.
inline constexpr usize kChunks = 1024;
struct Site {
    std::atomic<uintptr_t> start{};
    u32 words{};
};
inline Site sites[kChunks][64]{};
static_assert(std::atomic<uintptr_t>::is_always_lock_free);
inline constexpr uintptr_t kReserved = 1;

inline void reclaim(usize index) noexcept {
    if (index < kChunks)
        for (auto& site : sites[index]) site.start.store(0, std::memory_order_release);
}

// The shared fast path and private recovery copy have identical instruction
// offsets. X30 names the latter. Restart there before ordered-site patching,
// guard handling or pin recovery. No guest operation before the fault repeats.
inline uintptr_t private_pc(uintptr_t pc, uintptr_t caller) noexcept {
    const auto* p = reinterpret_cast<const void*>(pc);
    if (!JitCodeArena::in_far_branch_island(p, p)) return 0;
    const auto index = JitCodeArena::arena_chunk_index(p);
    if (index >= kChunks) return 0;
    for (const auto& site : sites[index]) {
        const auto start = site.start.load(std::memory_order_acquire);
        if (start > kReserved && pc - start < site.words * sizeof(u32))
            return caller + (pc - start);
    }
    return 0;
}
} // namespace vitreo::cpu::jit::shared_body
