// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file translation_image_runtime.hpp
/// @brief Mapping and building shared translation images for this process
///        (translation_image_runtime.cpp).

#pragma once

#include <vitreo/types.hpp>
#include "winapi/fwd.hpp"

namespace vitreo {
class GuestMemory;
}

namespace vitreo::cli {

/// A dispatcher miss at @p rip: the first miss in each clean PE image queues
/// its translation image to be loaded or built.
void translation_image_on_miss(GuestMemory& memory, winapi::ThunkRegistry& thunks, u64 rip,
                               bool is_64bit);

/// Cancel queued work and join the workers before guest memory is destroyed.
void stop_translation_image_workers();

}  // namespace vitreo::cli
