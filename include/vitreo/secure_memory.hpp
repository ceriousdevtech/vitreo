// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <vitreo/common.hpp>

#include <span>

namespace vitreo {

/// Erase secret bytes before releasing storage. Volatile writes keep dead
/// store elimination from removing the wipe.
inline void secure_erase(std::span<u8> bytes) noexcept {
    volatile u8* output = bytes.data();
    for (usize i = 0; i < bytes.size(); ++i) output[i] = 0;
}

} // namespace vitreo
