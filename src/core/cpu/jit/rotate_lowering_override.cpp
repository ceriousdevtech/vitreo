// SPDX-License-Identifier: LGPL-2.1-only

#include "core/cpu/jit/rotate_lowering_override.hpp"

#include <atomic>

namespace vitreo::cpu::jit {

namespace {
std::atomic<bool> g_native_memory_rotate_imm{false};
}

void set_native_memory_rotate_imm_for_test(bool native) noexcept {
    g_native_memory_rotate_imm.store(native, std::memory_order_relaxed);
}

bool native_memory_rotate_imm_for_test() noexcept {
    return g_native_memory_rotate_imm.load(std::memory_order_relaxed);
}

}  // namespace vitreo::cpu::jit
