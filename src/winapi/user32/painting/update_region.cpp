// SPDX-License-Identifier: LGPL-2.1-only

/// @file update_region.cpp
/// @brief The update region: GetUpdateRect, GetUpdateRgn and RedrawWindow.
///
/// Reads the part of a window that is waiting to be painted, and
/// invalidates, validates or repaints it on request.

#include "winapi/user32/user32_ext.hpp"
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

void User32ExtManager::impl_GetUpdateRect(Marshaler& m) {
    // BOOL GetUpdateRect(HWND hWnd, LPRECT lpRect, BOOL bErase)
    const u32 hwnd = static_cast<u32>(m.arg(0));
    const GuestAddr rect_ptr = m.arg_ptr(1);
    const bool erase = m.arg(2) != 0;

    if (hwnd == 0) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    // "GetUpdateRect(bad hwnd)=0 err=57005".
    if (m_paint_mgr != nullptr && !m_paint_mgr->is_window(hwnd)) {
        m.set_return(0u);
        return;
    }
    if (m_paint_mgr == nullptr) {
        if (rect_ptr != 0) {
            (void)m.write_u32(rect_ptr + 0, 0);
            (void)m.write_u32(rect_ptr + 4, 0);
            (void)m.write_u32(rect_ptr + 8, 0);
            (void)m.write_u32(rect_ptr + 12, 0);
        }
        m.set_return(0u);
        return;
    }

    Rect update{};
    const bool has_update =
        m_paint_mgr->get_update_rect(hwnd, update, erase);
    if (rect_ptr != 0) {
        (void)m.write_u32(rect_ptr + 0, static_cast<u32>(update.left));
        (void)m.write_u32(rect_ptr + 4, static_cast<u32>(update.top));
        (void)m.write_u32(rect_ptr + 8, static_cast<u32>(update.right));
        (void)m.write_u32(rect_ptr + 12, static_cast<u32>(update.bottom));
    }
    VITREO_TRACE(
        "[u32ext] GetUpdateRect hwnd=0x%x erase=%u -> %s {%d,%d,%d,%d}\n",
        hwnd, erase ? 1u : 0u, has_update ? "TRUE" : "FALSE",
        update.left, update.top, update.right, update.bottom);
    // WIN_DIAG: first-paint / Login sizing without enabling full VITREO_TRACE.
    static const bool win_diag_on = std::getenv("VITREO_WIN_DIAG") != nullptr;
    if (has_update && win_diag_on) {
        static thread_local u32 s_logged = 0;
        if (s_logged < 16) {
            ++s_logged;
            std::fprintf(stderr,
                "[win-diag] GetUpdateRect hwnd=0x%x erase=%u -> TRUE {%d,%d,%d,%d}\n",
                hwnd, erase ? 1u : 0u,
                update.left, update.top, update.right, update.bottom);
        }
    }
    m.set_return(has_update ? 1u : 0u);
}

void User32ExtManager::impl_GetUpdateRgn(Marshaler& m) {
    // int GetUpdateRgn(HWND hWnd, HRGN hRgn, BOOL bErase)
    constexpr u64 kError = 0;
    constexpr u64 kNullRegion = 1;
    constexpr u64 kSimpleRegion = 2;
    const u32 hwnd = static_cast<u32>(m.arg(0));
    const u32 hrgn = static_cast<u32>(m.arg(1));
    const bool erase = m.arg(2) != 0;
    if (hwnd == 0 || hrgn == 0) {
        m.set_return(kError);
        return;
    }
    // The region itself, copied into @p hrgn ("GetUpdateRgn=3" for two
    // invalidated rectangles).
    u64 result = kNullRegion;
    (void)kSimpleRegion;
    if (m_paint_mgr != nullptr) {
        ClipRect region{};
        result = static_cast<u64>(m_paint_mgr->get_update_region(hwnd, region, erase));
        if (m_gdi_mgr != nullptr && !m_gdi_mgr->set_region(static_cast<Handle>(hrgn), region)) {
            result = kError;
        }
    }
    VITREO_TRACE("[u32ext] GetUpdateRgn hwnd=0x%x hrgn=0x%x erase=%u -> %llu\n",
                 hwnd, hrgn, erase ? 1u : 0u,
                 static_cast<unsigned long long>(result));
    m.set_return(result);
}

void User32ExtManager::impl_RedrawWindow(Marshaler& m) {
    auto hwnd  = static_cast<windowing::HWND>(m.arg(0));
    const GuestAddr rect_ptr = m.arg_ptr(1);
    const auto hrgn = static_cast<u64>(m.arg(2));
    auto flags = static_cast<u32>(m.arg32(3));
    // Not a window: FALSE, error untouched ("RedrawWindow(bad hwnd)=0").
    if (hwnd != windowing::NULL_HWND && m_paint_mgr != nullptr && !m_paint_mgr->is_window(hwnd)) {
        m.set_return(0u);
        return;
    }
    // The rectangle (or region) scopes RDW_INVALIDATE / RDW_VALIDATE ("WM_PAINT
    // ... rc=1,2,3,4" for RedrawWindow(hwnd, {1,2,3,4}, ...)).
    Rect part{};
    const bool has_rect = rect_ptr != 0 &&
        m.memory().read_bytes(rect_ptr, reinterpret_cast<u8*>(&part), sizeof(part)).is_ok();

    // RDW flag constants
    constexpr u32 RDW_INVALIDATE  = 0x0001;
    constexpr u32 RDW_ERASE       = 0x0004;
    constexpr u32 RDW_VALIDATE    = 0x0008;
    constexpr u32 RDW_UPDATENOW   = 0x0100;
    constexpr u32 RDW_ERASENOW    = 0x0200;

    VITREO_TRACE("[user32_ext] RedrawWindow hwnd=0x%x flags=0x%x\n", hwnd, flags);

    if (flags & RDW_VALIDATE) {
        if (m_paint_mgr) {
            if (hrgn != 0) (void)m_paint_mgr->validate_rgn(static_cast<u64>(hwnd), hrgn);
            else (void)m_paint_mgr->validate_rect(static_cast<u64>(hwnd), has_rect ? &part : nullptr);
        }
    }

    if (flags & RDW_INVALIDATE) {
        if (m_paint_mgr) {
            bool erase = (flags & (RDW_ERASE | RDW_ERASENOW)) != 0;
            if (hrgn != 0) (void)m_paint_mgr->invalidate_rgn(static_cast<u64>(hwnd), hrgn, erase);
            else (void)m_paint_mgr->invalidate_rect(static_cast<u64>(hwnd), has_rect ? &part : nullptr, erase);
        }
    }

    if (flags & RDW_UPDATENOW) {
        if (m_paint_mgr && m_msgloop_mgr &&
            m_paint_mgr->needs_paint(static_cast<u64>(hwnd))) {
            windowing::MSG paint_msg{};
            paint_msg.hwnd    = hwnd;
            paint_msg.message = windowing::WM::PAINT;
            m_msgloop_mgr->dispatch_message(paint_msg);
        }
    }

    m.set_return(1); // TRUE
}

} // namespace vitreo::winapi::user32
