// The code arena's budget while its process is the one being used
// (JitCodeArena::note_window_standing).
#include <gtest/gtest.h>

#include "core/cpu/jit/jit_code_arena.hpp"
#include "core/memory/host_memory_floor.hpp"

using namespace vitreo;
using vitreo::cpu::jit::JitCodeArena;

namespace {

constexpr usize kMB = 1024 * 1024;

TEST(JitArenaFrontGame, BudgetFollowsInstalledMemoryWithinBounds) {
    EXPECT_EQ(JitCodeArena::front_game_soft_budget(0), 512 * kMB);  // unknown
    EXPECT_EQ(JitCodeArena::front_game_soft_budget(4096ull * kMB), 512 * kMB);
    EXPECT_EQ(JitCodeArena::front_game_soft_budget(12288ull * kMB), 1024 * kMB);
    EXPECT_EQ(JitCodeArena::front_game_soft_budget(24576ull * kMB), 2048 * kMB);
    EXPECT_EQ(JitCodeArena::front_game_soft_budget(131072ull * kMB), 2048 * kMB);
}

TEST(JitArenaFrontGame, MemoryPressureFallsOnTheProgramsBehind) {
    JitCodeArena::ensure_initialized();
    if (JitCodeArena::arena_soft_budget() != 512 * kMB) {
        GTEST_SKIP() << "the arena's budget is set by hand";
    }
    memory::HostMemoryReadings readings{};
    memory::set_host_memory_readings_override(&readings);
    const auto budget = [&](memory::HostMemoryPressure pressure) {
        readings.pressure = pressure;
        memory::set_host_memory_readings_override(&readings);
        return JitCodeArena::arena_current_soft_budget() / kMB;
    };
    using P = memory::HostMemoryPressure;
    JitCodeArena::reset_soft_budget_learning();
    JitCodeArena::note_window_standing(false, false);
    EXPECT_EQ(budget(P::normal), 512u);
    EXPECT_EQ(budget(P::warn), 256u);
    EXPECT_EQ(budget(P::critical), 128u);
    // In focus, and not a game: what it always had, whatever the pressure.
    JitCodeArena::note_window_standing(true, false);
    EXPECT_EQ(budget(P::normal), 512u);
    EXPECT_EQ(budget(P::critical), 512u);
    // A game: room for a large working set from the start, and it keeps that
    // when somebody looks at another window for a moment.
    const usize game =
        JitCodeArena::front_game_soft_budget(memory::host_physical_bytes()) / kMB;
    JitCodeArena::note_window_standing(true, true);
    EXPECT_EQ(budget(P::critical), game);
    JitCodeArena::note_window_standing(false, false);
    EXPECT_EQ(budget(P::warn), game);
    EXPECT_EQ(JitCodeArena::arena_soft_budget_raises(), 0u);
    JitCodeArena::reset_soft_budget_learning();
    EXPECT_EQ(budget(P::warn), 256u);
    memory::set_host_memory_readings_override(nullptr);
}

}  // namespace
