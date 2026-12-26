// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <cstdio>
#include <mutex>
#include <set>
#include <string>

/// @file warn_once.hpp
/// @brief One stderr line per distinct unimplemented-path text, shared by the
///        Vulkan command parts.

namespace vitreo::winapi::vulkan_diag {

/// Report `text` as an unimplemented vulkan-1 path the first time it is seen
/// in this process; later calls with the same text print nothing.
inline void warn_once(const std::string& text) {
    static std::mutex mutex;
    static std::set<std::string> seen;
    std::lock_guard lock(mutex);
    if (seen.insert(text).second) std::fprintf(stderr, "[vitreo] UNIMPLEMENTED vulkan-1!%s\n", text.c_str());
}

/// Report `text` about vulkan-1 the first time it is seen in this process.
inline void note_once(const std::string& text) {
    static std::mutex mutex;
    static std::set<std::string> seen;
    std::lock_guard lock(mutex);
    if (seen.insert(text).second) std::fprintf(stderr, "[vitreo] vulkan-1!%s\n", text.c_str());
}

} // namespace vitreo::winapi::vulkan_diag
