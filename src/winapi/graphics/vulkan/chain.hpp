// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"

#include <algorithm>
#include <initializer_list>
#include <vector>

/// @file chain.hpp
/// @brief Walking a guest `pNext` chain of input structures.
///
/// Vulkan spec "Valid Usage for Structure Pointer Chains": every component
/// "must skip over, without processing (other than reading the sType and
/// pNext members) any extending structures in the chain not defined by core
/// versions or extensions supported by that component". A command therefore
/// handles the structures it supports and lets this walk skip the rest.

namespace vitreo::winapi::vulkan_chain {

/// Walks `chain`. Each sType may appear once (the `sType-unique` implicit
/// valid usage) except those in `repeatable`, which a command's VUID exempts.
/// `visit(sType, node)` returns false when the structure is invalid usage;
/// it ignores (returns true for) structures it does not handle. Returns false
/// when the chain is unreadable, too long, repeats an sType, or a visit fails.
template <class Visit>
[[nodiscard]] bool walk(Marshaler& m, GuestAddr chain, Visit&& visit, std::initializer_list<u32> repeatable = {}) {
    namespace layout = vulkan_instance_layout;
    const bool wide = m.cpu_is_64bit();
    std::vector<u32> seen;
    for (u32 i = 0; chain; ++i) {
        if (i >= 256) return false;
        const auto kind = m.memory().read_u32(chain + layout::BaseOutStructure_sType(wide));
        const auto tail = m.read_ptr(chain + layout::BaseOutStructure_pNext(wide));
        if (!kind || !tail) return false;
        if (std::ranges::find(repeatable, kind.value()) == repeatable.end()) {
            if (std::ranges::find(seen, kind.value()) != seen.end()) return false;
            seen.push_back(kind.value());
        }
        if (!visit(kind.value(), chain)) return false;
        chain = tail.value();
    }
    return true;
}

} // namespace vitreo::winapi::vulkan_chain
