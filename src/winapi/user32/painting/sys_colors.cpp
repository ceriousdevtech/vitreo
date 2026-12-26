// SPDX-License-Identifier: LGPL-2.1-only

/// @file sys_colors.cpp
/// @brief System colors: GetSysColor, GetSysColorBrush and SetSysColors.
///
/// The COLOR_* table a guest reads and may override, and the stock brushes
/// that paint with it. The default values are in sys_colors.hpp.

#include "winapi/user32/user32_ext.hpp"
#include "windowing/model/diag_flags.hpp"
#include "winapi/user32/painting/sys_colors.hpp"
#include "winapi/user32/user32_internal.hpp"
#include "winapi/common/display_device_identity.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/user32/messages/message_loop.hpp"
#include "winapi/user32/messages/message_send.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "windowing/model/hwnd_manager.hpp"
#include "ipc/ipc_gate.hpp"
#include "ipc/hwnd_registry.hpp"
#include "windowing/resources/dialog_template.hpp"
#include "windowing/resources/resource_walker.hpp"
#include "winapi/user32/classes/window_class.hpp"
#include "winapi/user32/windows/window.hpp"
#include "winapi/user32/dialogs/dialog.hpp"
#include "winapi/user32/windows/show_window.hpp"
#include "winapi/user32/resources/resources.hpp"
#include "core/pe/parser/pe_structures.hpp"
#include "vitreo/result.hpp"

#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>

#include <unistd.h>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline user32 {

void User32ExtManager::impl_GetSysColorBrush(Marshaler& m) {
    u32 nIndex = static_cast<u32>(m.arg(0));
    // sys_color_brush_probe: an undefined index is NULL, last error untouched.
    if (nIndex >= sys_colors::kCount) {
        m.set_return(0u);
        return;
    }
    u32 h = static_cast<u32>(sys_colors::kSysBrushBase) | nIndex;
    VITREO_TRACE("[u32ext] GetSysColorBrush index=%u -> 0x%x\n", nIndex, h);
    m.set_return(h);
}

u32 User32ExtManager::sys_color(u32 index) const {
    return sys_colors::get(index);
}

void User32ExtManager::impl_GetSysColor(Marshaler& m) {
    u32 nIndex = static_cast<u32>(m.arg(0));
    // sys_color_brush_probe: an undefined index reads 0 with
    // ERROR_INVALID_PARAMETER.
    if (nIndex >= sys_colors::kCount) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    const u32 color = sys_color(nIndex);
    VITREO_TRACE( "[user32_ext] GetSysColor(%u) → 0x%06X\n", nIndex, color);
    m.set_return(color);
}

void User32ExtManager::impl_SetSysColors(Marshaler& m) {
    // BOOL SetSysColors(int cElements, const INT* lpaElements,
    //                   const COLORREF* lpaRgbValues)
    // Record the overrides so GetSysColor reflects them. Prior to this the
    // missing-export stub returned 0xFFFFFFFF without popping its 12 bytes of
    // arguments, corrupting the caller's stack.
    i32 count = static_cast<i32>(m.arg(0));
    GuestAddr elements = m.arg_ptr(1);
    GuestAddr rgb_values = m.arg_ptr(2);
    if (count < 0) count = 0;
    if (count > 64) count = 64; // sanity clamp
    u32 applied = 0;
    if (elements && rgb_values) {
        for (i32 i = 0; i < count; ++i) {
            auto idx = m.read_u32(elements + static_cast<u32>(i) * 4);
            auto rgb = m.read_u32(rgb_values + static_cast<u32>(i) * 4);
            if (idx.is_ok() && rgb.is_ok()) {
                sys_colors::set(idx.value(), rgb.value());
                ++applied;
            }
        }
    }
    VITREO_TRACE("[user32_ext] SetSysColors(count=%d) → applied %u overrides\n",
                 count, applied);
    m.set_return(1); // TRUE
}

} // namespace vitreo::winapi::user32
