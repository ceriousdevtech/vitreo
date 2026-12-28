// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file metal_pass_access.hpp
/// @brief What the vertex stages of a render pass wait for.

#include <vitreo/types.hpp>

#include <algorithm>

namespace vitreo::graphics {

/// Positions in one recorder's own order (MetalCommandRecorder::sequence_of).
struct MetalPassAccess {
    /// The two positions cover all that the vertex stages read. Otherwise they
    /// wait for what stage_barrier named.
    bool exact{false};
    u64 fragment{0};  ///< the last fragment stage that wrote any of it
    u64 compute{0};   ///< the last compute or blit encoder that did
    /// All that the pass writes carries the position of its fragment stage
    /// (GpuWriteMark), so nobody has to wait for the pass without reading it.
    bool writes_marked{false};

    /// Two passes' vertex stages wait for what either needs.
    void join(const MetalPassAccess& other) noexcept {
        exact = exact && other.exact;
        fragment = std::max(fragment, other.fragment);
        compute = std::max(compute, other.compute);
        writes_marked = writes_marked && other.writes_marked;
    }
};

}  // namespace vitreo::graphics
