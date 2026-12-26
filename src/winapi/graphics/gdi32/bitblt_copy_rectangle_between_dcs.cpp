// SPDX-License-Identifier: LGPL-2.1-only

/// @file bitblt_copy_rectangle_between_dcs.cpp
/// @brief Holds no definitions. BitBlt (GdiManager::bit_blt) is implemented in
///        raster_ops.cpp and the ternary raster operation codes it uses are in
///        gdi32_internal.hpp.

#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/graphics/gdi32/gdi32_internal.hpp"
#include "winapi/common/display_device_identity.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/core/marshaler.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "core/memory/guest_memory.hpp"
#include "windowing/cocoa/cocoa_bridge.hpp"
#include "windowing/model/hwnd_manager.hpp"
#include "ipc/hwnd_registry.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include <cmath>
#include <cstring>
#include <algorithm>
#include <array>
#include <cstdio>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <unistd.h>

namespace vitreo::winapi::inline gdi32 {

// =============================================================================
// BitBlt -- Copy rectangle between DCs
// =============================================================================

// Common ternary raster operations for source blits

} // namespace vitreo::winapi::gdi32
