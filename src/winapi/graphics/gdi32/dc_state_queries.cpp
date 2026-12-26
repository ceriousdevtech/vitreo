// SPDX-License-Identifier: LGPL-2.1-only

/// @file dc_state_queries.cpp
/// @brief Reads of device context state: GetBkMode, GetTextColor and
///        GetDCOrgEx.
///
/// GetDCOrgEx reports the origin of the client area of the DC's window, and
/// (0,0) for a DC that has no window.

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
// GetBkMode / GetTextColor -- read DC state
// =============================================================================

i32 GdiManager::get_bk_mode(Handle hdc) {
    ApiLock api_lock(*this);
    auto it = m_dc_states.find(hdc);
    if (it == m_dc_states.end()) return 0;
    return it->second.bk_mode;
}

u32 GdiManager::get_text_color(Handle hdc) {
    ApiLock api_lock(*this);
    auto it = m_dc_states.find(hdc);
    if (it == m_dc_states.end()) return 0xFFFFFFFF; // CLR_INVALID
    return it->second.text_color;
}




// =============================================================================
// GetPixel -- read pixel from DC bitmap
// =============================================================================

// =============================================================================
// GetDCOrgEx -- DC origin: the window's client origin, (0,0) without a window
// =============================================================================

bool GdiManager::get_dc_org_ex(Handle hdc, GuestAddr lppt) {
    // Learn GetDCOrgEx: the final translation origin, in screen coordinates.
    // dc_org_probe: an invalid HDC returns FALSE with the last error untouched
    // and the POINT unwritten.
    ApiLock api_lock(*this);
    if (!m_guest_memory || lppt == 0) return false;
    auto dc_it = m_dc_states.find(hdc);
    if (dc_it == m_dc_states.end()) return false;
    const auto origin = dc_screen_origin(dc_it->second);
    if (!origin) return false;
    (void)m_guest_memory->write_u32(lppt, static_cast<u32>(origin->x));
    (void)m_guest_memory->write_u32(lppt + 4, static_cast<u32>(origin->y));
    return true;
}

} // namespace vitreo::winapi::gdi32
