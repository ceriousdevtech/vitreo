// SPDX-License-Identifier: LGPL-2.1-only

/// @file text_drawing.cpp
/// @brief USER text output: DrawTextExA/W and TabbedTextOutA/W.
///
/// DrawTextEx marshals into the DrawText engine of the painting manager;
/// TabbedTextOut reports a fixed extent and draws nothing.

#include "winapi/user32/painting/frame_drawing.hpp"
#include "winapi/user32/user32_ext.hpp"
#include "winapi/user32/painting/sys_colors.hpp"
#include "winapi/user32/user32_internal.hpp"
#include "winapi/common/display_device_identity.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/user32/messages/message_loop.hpp"
#include "winapi/user32/messages/message_send.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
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
#include "capsule/vfs/path_encoding.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline user32 {

void User32ExtManager::impl_DrawTextExA(Marshaler& m) {
    draw_text_ex_impl(m, /*wide=*/false);
}

void User32ExtManager::impl_DrawTextExW(Marshaler& m) {
    draw_text_ex_impl(m, /*wide=*/true);
}

void User32ExtManager::draw_text_ex_impl(Marshaler& m, bool wide) {
    // int DrawTextEx(HDC, LPTSTR, int, LPRECT, UINT, LPDRAWTEXTPARAMS)
    GdiManager* gdi = m_gdi_mgr != nullptr ? m_gdi_mgr : (m_paint_mgr != nullptr ? m_paint_mgr->gdi() : nullptr);
    PaintingManager::marshal_draw_text(gdi, m, wide, /*ex=*/true);
}

void User32ExtManager::impl_TabbedTextOutA(Marshaler& m) {
    impl_TabbedTextOutW(m);
}

void User32ExtManager::impl_TabbedTextOutW(Marshaler& m) {
    (void)m.arg(0); (void)m.arg(1); (void)m.arg(2);
    (void)m.arg_ptr(3); (void)m.arg(4); (void)m.arg(5);
    (void)m.arg_ptr(6); (void)m.arg(7);
    u32 result = 8u | (16u << 16); // MAKELONG(width=8, height=16)
    VITREO_TRACE("[u32ext] TabbedTextOutW -> 0x%x\n", result);
    m.set_return(result);
}

} // namespace vitreo::winapi::user32
