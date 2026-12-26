// SPDX-License-Identifier: LGPL-2.1-only

/// @file current_cursor.cpp
/// @brief The current cursor: SetCursor, SetSystemCursor and the host cursor
///        they drive.
///
/// Selects an HCURSOR as the cursor on screen, installs its image in the
/// host, reapplies it when needed, and shows or hides the native cursor.
/// Cursor objects themselves are in windows/icon_cursor.cpp.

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

void User32ExtManager::impl_SetCursor(Marshaler& m) {
    // HCURSOR SetCursor(HCURSOR hCursor)
    //
    // A NULL cursor removes it from the screen -- that is the documented way to
    // hide it, including from WM_SETCURSOR when the window captures the mouse
    // or draws its own pointer. Ignoring the argument leaves the macOS cursor
    // floating over the guest's own.
    const auto cursor = static_cast<u32>(m.arg(0));
    const u32 previous = m_current_cursor;
    apply_cursor(cursor);
    const bool input_diag = windowing::diag::input_diag();
    if (input_diag) {
        std::fprintf(stderr, "[input] SetCursor cursor=0x%x previous=0x%x\n",
                     cursor, previous);
        // Which guest code chose this cursor: the first few NULL and non-NULL
        // settings list the code-looking values on the guest stack so the
        // deciding frame can be symbolized offline against module exports.
        static int dumped_null = 0;
        static int dumped_shape = 0;
        int& dumped = cursor == 0 ? dumped_null : dumped_shape;
        if (dumped < 3 && m.has_cpu()) {
            ++dumped;
            const bool is64 = m.cpu_is_64bit();
            const GuestAddr sp = static_cast<GuestAddr>(m.cpu()->sp());
            const u32 slot = is64 ? 8u : 4u;
            std::fprintf(stderr, "[input]   SetCursor(0x%x) stack sp=0x%llx:",
                         cursor, static_cast<unsigned long long>(sp));
            for (u32 i = 0; i < 256; ++i) {
                const GuestAddr at = sp + static_cast<GuestAddr>(i) * slot;
                const u64 v = is64 ? m.read_u64(at).value_or(0)
                                   : m.read_u32(at).value_or(0);
                const bool code_like =
                    is64 ? (v >= 0x7ff000000000ull && v < 0x800000000000ull)
                         : (v >= 0x00400000ull && v < 0x80000000ull);
                if (code_like) {
                    std::fprintf(stderr, " 0x%llx",
                                 static_cast<unsigned long long>(v));
                }
            }
            std::fprintf(stderr, "\n");
        }
    }
    m.set_return(previous);
}

namespace {
/// Push one decoded cursor to the host, animated when it has frames.
[[nodiscard]] bool install_cursor_image(windowing::User32Host& host,
                                        const ResourceManager::CursorImage& image) {
    if (windowing::diag::input_diag()) {
        usize opaque = 0;
        for (usize i = 3; i < image.rgba.size(); i += 4) opaque += image.rgba[i] != 0;
        std::fprintf(stderr,
                     "[input] install cursor %ux%u hot=%u,%u frames=%zu "
                     "opaque_pixels=%zu/%zu\n",
                     image.width, image.height, image.hotspot_x, image.hotspot_y,
                     image.frames.size(), opaque, image.rgba.size() / 4u);
    }
    // An animated cursor is one shape to the guest -- SetCursor names it once
    // and the frames advance on their own -- so the fallback when the host
    // cannot animate is frame 0, not failure.
    if (image.frames.size() > 1 &&
        host.set_animated_cursor_rgba(image.width, image.height,
                                      image.hotspot_x, image.hotspot_y,
                                      image.frames, image.frame_delays_ms)) {
        return true;
    }
    return host.set_custom_cursor_rgba(image.width, image.height,
                                       image.hotspot_x, image.hotspot_y,
                                       image.rgba.data(), image.rgba.size());
}
} // namespace

void User32ExtManager::apply_cursor(u32 hcursor) {
    const u32 previous = m_current_cursor;
    m_current_cursor = hcursor;

    auto reinstall_last_custom = [this]() -> bool {
        if (m_last_custom_cursor == 0 || m_resource_mgr == nullptr) {
            return false;
        }
        // Already the installed shape: nothing to push, and pushing anyway
        // costs a main-thread round trip per call.
        if (m_installed_custom_cursor == m_last_custom_cursor) {
            return true;
        }
        auto image = m_resource_mgr->cursor_image(m_last_custom_cursor);
        if (!image || image->is_system || image->rgba.empty()) {
            return false;
        }
        const bool ok = install_cursor_image(m_host, *image);
        if (ok) m_installed_custom_cursor = m_last_custom_cursor;
        return ok;
    };

    // Learn SetCursor: return immediately when the handle is unchanged.
    if (hcursor != previous && hcursor != 0 && m_resource_mgr != nullptr) {
        if (auto image = m_resource_mgr->cursor_image(hcursor)) {
            if (image->is_system) {
                // A stock arrow from LoadCursor / DefWindowProc / WM_SETCURSOR
                // must not replace a custom cursor installed for a software
                // pointer. That replacement happens when a loading screen
                // appears and exclusive fullscreen starts.
                if ((image->system_id == idc::IDC_ARROW || hcursor == 1) &&
                    reinstall_last_custom()) {
                    // keep game shape
                } else {
                    m_host.set_system_cursor(image->system_id);
                    m_installed_custom_cursor = 0;
                }
                if (windowing::diag::input_diag()) {
                    std::fprintf(stderr,
                                 "[input] apply_cursor 0x%x system id=%u\n",
                                 hcursor, image->system_id);
                }
            } else if (!image->rgba.empty()) {
                const bool ok = install_cursor_image(m_host, *image);
                if (!ok) {
                    std::fprintf(stderr,
                                 "[input] SetCursor 0x%x custom %ux%u "
                                 "host install failed\n",
                                 hcursor, image->width, image->height);
                } else {
                    m_last_custom_cursor = hcursor;
                    m_installed_custom_cursor = hcursor;
                }
            }
        } else {
            std::fprintf(stderr,
                         "[input] SetCursor 0x%x has no cursor image\n",
                         hcursor);
        }
    }
    // Learn ShowCursor: the cursor is displayed only while the display
    // count is >= 0. SetCursor(NULL) after a custom image is the software
    // cursor path: keep the last custom shape.
    if (hcursor == 0 && m_last_custom_cursor != 0 &&
        m_cursor_display_count >= 0) {
        (void)reinstall_last_custom();
        set_native_cursor_visible(true);
        return;
    }
    set_native_cursor_visible(hcursor != 0 && m_cursor_display_count >= 0);
}

void User32ExtManager::refresh_current_cursor() {
    const u32 current = m_current_cursor;
    if (current == 0) return;
    // apply_cursor returns early for an unchanged handle, and a custom
    // shape it already installed is skipped; both must be redone because
    // the handle now shows a different image.
    m_current_cursor = 0;
    if (m_last_custom_cursor == current) m_installed_custom_cursor = 0;
    apply_cursor(current);
}

void User32ExtManager::impl_SetSystemCursor(Marshaler& m) {
    // BOOL SetSystemCursor(HCURSOR hcur, DWORD id) -- ResourceManager::
    // set_system_cursor holds the measured contract.
    const auto hcursor = static_cast<u32>(m.arg(0));
    const auto id = static_cast<u32>(m.arg(1));
    if (m_resource_mgr == nullptr) {
        set_last_error(1402);  // ERROR_INVALID_CURSOR_HANDLE: no cursor table
        m.set_return(0);
        return;
    }
    u32 error = 0;
    const bool ok = m_resource_mgr->set_system_cursor(hcursor, id, error);
    if (!ok) {
        if (error != 0) set_last_error(error);
        m.set_return(0);
        return;
    }
    refresh_current_cursor();
    m.set_return(1);
}

void User32ExtManager::set_native_cursor_visible(bool visible) {
    if (windowing::diag::input_diag()) {
        std::fprintf(stderr,
                     "[input] native cursor visible=%u current=0x%x "
                     "count=%d last_custom=0x%x installed_custom=0x%x\n",
                     visible ? 1u : 0u, m_current_cursor,
                     m_cursor_display_count, m_last_custom_cursor,
                     m_installed_custom_cursor);
    }
    m_host.set_cursor_visible(visible);
}

} // namespace vitreo::winapi::user32
