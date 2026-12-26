// SPDX-License-Identifier: LGPL-2.1-only
/// @file status_log.cpp
/// @brief The VITREO_LOG gate for Vitreo's status lines.

#include "core/base/status_log.hpp"

#include "core/base/diag_switches.hpp"

#include <vitreo/common.hpp>

#include <atomic>
#include <cstdlib>

namespace vitreo::diagnostics {

namespace {

// -1: not resolved yet; 0: off; 1: on.
std::atomic<int> g_log_state{-1};

}  // namespace

bool log_enabled() noexcept {
    int state = g_log_state.load(std::memory_order_relaxed);
    if (state < 0) {
        const bool on = ::vitreo::detail::g_trace_enabled ||
                        switches::diag::status_log.read_now();
        int expected = -1;
        g_log_state.compare_exchange_strong(expected, on ? 1 : 0,
                                            std::memory_order_relaxed);
        state = g_log_state.load(std::memory_order_relaxed);
    }
    return state == 1;
}

void enable_log() noexcept {
    ::setenv("VITREO_LOG", "1", 1);
    g_log_state.store(1, std::memory_order_relaxed);
}

}  // namespace vitreo::diagnostics
