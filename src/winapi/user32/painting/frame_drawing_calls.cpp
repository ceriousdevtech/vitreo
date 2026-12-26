// SPDX-License-Identifier: LGPL-2.1-only

/// @file frame_drawing_calls.cpp
/// @brief DrawEdge and DrawFrameControl: the guest entry points.
///
/// Argument marshalling only; the pixels are drawn by user_draw in
/// frame_drawing.cpp.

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

void User32ExtManager::impl_DrawEdge(Marshaler& m) {
    // BOOL DrawEdge(HDC, LPRECT, UINT edge, UINT grfFlags): frame_drawing.cpp.
    const auto hdc = static_cast<Handle>(m.arg(0));
    const GuestAddr rect = m.arg_ptr(1);
    Rect rc{};
    if (m_gdi_mgr == nullptr || rect == 0 ||
        m.memory().read_bytes(rect, reinterpret_cast<u8*>(&rc), sizeof(rc)).is_err()) {
        m.set_return(0u);
        return;
    }
    const bool ok = user_draw::draw_edge(*m_gdi_mgr, hdc, rc, m.arg32(2), m.arg32(3));
    if (ok) (void)m.memory().write_bytes(rect, reinterpret_cast<const u8*>(&rc), sizeof(rc));
    m.set_return(ok ? 1u : 0u);
}

void User32ExtManager::impl_DrawFrameControl(Marshaler& m) {
    // BOOL DrawFrameControl(HDC, LPRECT, UINT type, UINT state): frame_drawing.cpp.
    const auto hdc = static_cast<Handle>(m.arg(0));
    const GuestAddr rect = m.arg_ptr(1);
    Rect rc{};
    if (m_gdi_mgr == nullptr || rect == 0 ||
        m.memory().read_bytes(rect, reinterpret_cast<u8*>(&rc), sizeof(rc)).is_err()) {
        m.set_return(0u);
        return;
    }
    m.set_return(user_draw::draw_frame_control(*m_gdi_mgr, hdc, rc, m.arg32(2), m.arg32(3)) ? 1u : 0u);
}

} // namespace vitreo::winapi::user32
