// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file metal_direct_display.hpp
/// @brief Keeps the layers above a full-screen swap chain layer clear so
///        WindowServer can scan it out direct-to-display
///        (graphics/common/direct_display.hpp has the rule).

#include "graphics/common/direct_display.hpp"

#include <vitreo/common.hpp>

namespace vitreo::graphics {

/// Per-swap-chain record of what was cleared, to put back. Main thread only.
struct DirectDisplayTree {
    void* window = nullptr;          ///< NSWindow*, identity only (not retained)
    void* window_background = nullptr;  ///< NSColor*, retained
    void* frame_background = nullptr;   ///< CGColorRef, retained (may be null)
    void* content_background = nullptr; ///< CGColorRef, retained (may be null)
    void* host_background = nullptr;    ///< CGColorRef, retained (may be null)
    bool applied = false;
    DirectDisplayBlock last_block = DirectDisplayBlock::Disabled;
    bool logged_once = false;
    u64 last_status = ~0ull;
    u64 last_status_ns = 0;
};

/// Re-evaluate `layer` (a CAMetalLayer*) and clear or restore the tree above
/// it. Call on the main thread after every layer refit.
void direct_display_update(DirectDisplayTree& tree, void* layer,
                           bool composition_mode, bool placement_active);

/// Put back everything `tree` cleared (swap chain teardown). Main thread.
void direct_display_restore(DirectDisplayTree& tree, void* layer);

/// Gather the model inputs for `layer` (exposed for tests). Main thread.
[[nodiscard]] DirectDisplayInputs direct_display_inputs(void* layer,
                                                        bool composition_mode,
                                                        bool placement_active);

}  // namespace vitreo::graphics
