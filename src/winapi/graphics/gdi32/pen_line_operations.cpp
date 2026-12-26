// SPDX-License-Identifier: LGPL-2.1-only

/// @file pen_line_operations.cpp
/// @brief CreatePen, MoveToEx and SetROP2: the pen object, and the DC's current
///        position and binary raster operation.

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
// Pen & Line Operations
// =============================================================================

Handle GdiManager::create_pen(i32 style, i32 width, u32 color) {
    ApiLock api_lock(*this);
    Handle h = allocate_gdi_handle(kHandleTypeGdiObject);
    // LOGPEN reports the magnitude of a negative width (s3gdi_bitmap_probe
    // "pen solid-4").
    m_pen_objects[h] = PenInfo{style, width < 0 ? -width : width, color};
    return h;
}

bool GdiManager::move_to_ex(Handle hdc, i32 x, i32 y, i32* prev_x, i32* prev_y) {
    ApiLock api_lock(*this);
    auto it = m_dc_states.find(hdc);
    if (it == m_dc_states.end()) return false;
    if (prev_x) *prev_x = it->second.current_x;
    if (prev_y) *prev_y = it->second.current_y;
    if (path_record_move(hdc, x, y)) return true;  // inside BeginPath: a new figure
    it->second.current_x = x;
    it->second.current_y = y;
    return true;
}

i32 GdiManager::set_rop2(Handle hdc, i32 mode) {
    // SetROP2 keeps the mode's low byte whatever its value, and GetROP2
    // answers it (wine_staples_lib_probe rop2: set_0 / set_17 accepted,
    // SetROP2(-1) then SetROP2 returns 0xff, 0x10d is kept as 0x0d); a bad DC
    // is 0 / ERROR_INVALID_HANDLE (set_null, set_bad).
    ApiLock api_lock(*this);
    auto it = m_dc_states.find(hdc);
    if (it == m_dc_states.end()) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return 0;
    }
    i32 prev = it->second.rop2;
    it->second.rop2 = mode & 0xFF;
    return prev;
}

i32 GdiManager::get_rop2(Handle hdc) const {
    // int GetROP2(HDC): R2_COPYPEN (13) on a new DC; a NULL, deleted or
    // non-DC handle is 0 with the last error untouched (get_null, get_bad,
    // get_region_handle, get_deleted_dc).
    ApiLock api_lock(*this);
    const auto it = m_dc_states.find(hdc);
    return it == m_dc_states.end() ? 0 : it->second.rop2;
}

} // namespace vitreo::winapi::gdi32
