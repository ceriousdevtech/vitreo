// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <memory>

namespace vitreo::test {

/// A layer-backed NSView of `width` x `height` points, owned by the result.
std::shared_ptr<void> make_vulkan_test_view(unsigned width, unsigned height);

}  // namespace vitreo::test
