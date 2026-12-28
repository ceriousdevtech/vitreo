// SPDX-License-Identifier: LGPL-2.1-only
/// @file pointer_state.hpp
/// @brief Whether this process hides the pointer over its windows.

#pragma once

#include <atomic>

namespace vitreo::windowing {

namespace detail {
inline constinit std::atomic<bool> g_pointer_hidden{false};
inline constinit std::atomic<bool> g_pointer_told_hidden{false};
}

/// What the guest last asked for (ShowCursor, SetCursor(NULL), a Direct3D 9
/// device's cursor), whether or not the pointer is over one of its windows.
/// Any thread.
[[nodiscard]] inline bool pointer_hidden() noexcept {
    return detail::g_pointer_hidden.load(std::memory_order_relaxed);
}

inline void note_pointer_hidden(bool hidden) noexcept {
    detail::g_pointer_hidden.store(hidden, std::memory_order_relaxed);
}

/// What other processes are told of it, with this process's windows. Some
/// guests hide and show the pointer with every frame; they count as showing it.
[[nodiscard]] inline bool pointer_told_hidden() noexcept {
    return detail::g_pointer_told_hidden.load(std::memory_order_relaxed);
}

inline void tell_pointer_hidden(bool hidden) noexcept {
    detail::g_pointer_told_hidden.store(hidden, std::memory_order_relaxed);
}

} // namespace vitreo::windowing
