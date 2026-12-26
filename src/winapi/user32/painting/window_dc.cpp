// SPDX-License-Identifier: LGPL-2.1-only

/// @file window_dc.cpp
/// @brief Window device contexts: GetDC, GetDCEx, GetWindowDC, WindowFromDC and
///        ReleaseDC.
///
/// Hands out the client-area and whole-window DCs of a window (or the screen
/// DC for a NULL window), maps a DC back to its window, and releases it.

#include "winapi/user32/painting/sys_colors.hpp"
#include "winapi/user32/ansi_text.hpp"
#include "winapi/user32/user32_ext.hpp"
#include "winapi/user32/user32_internal.hpp"
#include "winapi/user32/user32_errors.hpp"
#include "winapi/user32/classes/system_classes.hpp"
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
#include "winapi/user32/windows/draw_item_layout.hpp"
#include "winapi/user32/windows/sdk_creation_layouts.hpp"
#include "winapi/user32/dialogs/dialog.hpp"
#include "winapi/user32/windows/show_window.hpp"
#include "winapi/user32/resources/resources.hpp"
#include "core/pe/parser/pe_structures.hpp"
#include "vitreo/result.hpp"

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

void User32ExtManager::impl_GetWindowDC(Marshaler& m) {
    u32 hwnd = static_cast<u32>(m.arg(0));
    // Without a GdiManager there is no DC to hand out: return the documented
    // failure, NULL (https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getwindowdc).
    // The production RuntimeContext always wires one (runtime_context.cpp).
    if (!m_gdi_mgr) {
        m.set_return(0u);
        return;
    }
    auto h = m_gdi_mgr->get_window_dc(static_cast<Handle>(hwnd));
    VITREO_TRACE("[u32ext] GetWindowDC hwnd=0x%x -> hdc=0x%x\n", hwnd, h);
    m.set_return(static_cast<u64>(h));
}

void User32ExtManager::impl_ReleaseDC(Marshaler& m) {
    auto hwnd = static_cast<u64>(m.arg(0));
    auto hdc  = static_cast<u64>(m.arg(1));
    // 1 when a window or screen DC was released, 0 for a DC released
    // already or never handed out ("ReleaseDC=1 again=0").
    const i32 released =
        m_gdi_mgr ? m_gdi_mgr->release_dc(static_cast<Handle>(hwnd), static_cast<Handle>(hdc)) : 0;
    m.set_return(static_cast<u32>(released));
}

void User32ExtManager::impl_GetDC(Marshaler& m) {
    auto hwnd = static_cast<u64>(m.arg(0));
    // A handle that is not a window: NULL, error untouched ("GetDC(bad)=NULL").
    if (hwnd != 0 && m_paint_mgr != nullptr && !m_paint_mgr->is_window(hwnd)) {
        m.set_return(0u);
        return;
    }
    if (m_gdi_mgr) {
        auto h = m_gdi_mgr->get_dc(static_cast<Handle>(hwnd));
        // Attribute the call to guest code. GetDC is a common-DC cache on
        // Windows, so an unbalanced caller is a leak that must eventually fail
        // rather than hand out unlimited DCs; the caller RVA names the loop.
        if (::vitreo::detail::g_trace_enabled) {
            u64 caller_ret = 0;
            if (auto* cpu = m.cpu()) {
                auto r = m.memory().read_u32(cpu->sp());
                if (r.is_ok()) caller_ret = static_cast<u64>(r.value());
            }
            VITREO_TRACE( "[user32_ext] GetDC(0x%llx) → GdiManager hdc=0x%x caller_ret=0x%llx\n",
                         hwnd, h, static_cast<unsigned long long>(caller_ret));
        }
        m.set_return(static_cast<u64>(h));
    } else {
        // No GdiManager, no DC: the documented failure is NULL
        // (https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getdc).
        m.set_return(0u);
    }
}

void User32ExtManager::impl_WindowFromDC(Marshaler& m) {
    const Handle hdc = static_cast<Handle>(m.arg(0));
    const Handle hwnd = m_gdi_mgr ? m_gdi_mgr->window_from_dc(hdc) : 0;
    VITREO_TRACE("[user32_ext] WindowFromDC(0x%x) -> 0x%x\n", hdc, hwnd);
    m.set_return(static_cast<u64>(hwnd));
}

void User32ExtManager::impl_GetDCEx(Marshaler& m) {
    // HDC GetDCEx(HWND hWnd, HRGN hrgnClip, DWORD flags)
    // Vitreo's GDI does not implement per-DC clip regions or the DCX_* caching
    // flags, so this returns the same window DC as GetDC. The stdcall arity
    // is 12 bytes: leaving the three arguments on the stack corrupts the
    // caller.
    auto hwnd = static_cast<u64>(m.arg(0));
    (void)m.arg(1); // hrgnClip -- clip region not modeled
    u32 flags = static_cast<u32>(m.arg(2));
    if (hwnd != 0 && m_paint_mgr != nullptr && !m_paint_mgr->is_window(hwnd)) {
        m.set_return(0u);
        return;
    }
    if (m_gdi_mgr) {
        auto h = m_gdi_mgr->get_dc(static_cast<Handle>(hwnd));
        VITREO_TRACE("[user32_ext] GetDCEx(0x%llx, flags=0x%x) → hdc=0x%x\n",
                     hwnd, flags, h);
        m.set_return(static_cast<u64>(h));
    } else {
        // No GdiManager, no DC: the documented failure is NULL
        // (https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getdcex).
        m.set_return(0u);
    }
}

} // namespace vitreo::winapi::user32
