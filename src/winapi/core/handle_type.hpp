// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file handle_type.hpp
/// @brief The Windows HANDLE value type, for headers that name a handle without needing the handle table.

#include <vitreo/types.hpp>

namespace vitreo::winapi {

/// Windows HANDLE value (opaque 32-bit value for 32-bit guests)
using Handle = u32;

}  // namespace vitreo::winapi
