// SPDX-License-Identifier: LGPL-2.1-only

/// @file control_bars.cpp
/// @brief Toolbar dispatch and native-control printing (the status bar is control_statusbar.cpp).

#include "winapi/user32/user32_internal.hpp"
#include "windowing/resources/resource_walker.hpp"

#include "winapi/user32/messages/message_send_internal.hpp"
#include "winapi/user32/ansi_text.hpp"
#include "winapi/user32/messages/ansi_char_message.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "core/memory/guest_memory.hpp"
#include "windowing/model/diag_flags.hpp"
#include "ipc/ipc_gate.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include "winapi/user32/messages/cross_process_send.hpp"
#include "ipc/hwnd_registry.hpp"
#include "ipc/process_registry.hpp"
#include <unistd.h>
#include <algorithm>
#include <pthread.h>
#include <cstdlib>
#include <optional>
#include <string>
#include <cstdio>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline user32 {

bool try_handle_toolbar(Marshaler& m, MessageSendManager& msm,
                        windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam) {
    return msm.dispatch_toolbar_control(m, hwnd, msg, wParam, lParam);
}

void MessageSendManager::print_native_control(windowing::HWND hwnd, u32 hdc) {
    // WM_PRINTCLIENT / WM_PAINT(hdc) on a natively presented control: the
    // AppKit view's current image, copied into the caller's DC at its
    // origin (Learn WM_PRINTCLIENT: "draw itself in the specified device
    // context").
    if (m_gdi_manager == nullptr) return;
    i32 w = 0, h = 0;
    std::vector<u8> rgba;
    if (!m_bridge.control_snapshot_rgba(hwnd, w, h, rgba) || w <= 0 || h <= 0) return;
    (void)m_gdi_manager->with_device_surface(hdc, [&](GdiManager::DeviceSurface& s) {
        for (i32 y = 0; y < h; ++y) {
            for (i32 x = 0; x < w; ++x) {
                const i32 px = static_cast<i32>(s.xform[0] * x + s.xform[2] * y + s.xform[4]);
                const i32 py = static_cast<i32>(s.xform[1] * x + s.xform[3] * y + s.xform[5]);
                if (px < 0 || py < 0 || px >= s.width || py >= s.height) continue;
                if (s.clip && s.clip->valid) {
                    bool inside = false;
                    for (const auto& r : s.clip->parts())
                        if (px >= r[0] && px < r[2] && py >= r[1] && py < r[3]) { inside = true; break; }
                    if (!inside) continue;
                }
                const u8* src = rgba.data() + (static_cast<usize>(y) * w + x) * 4;
                u8* dst = s.rgba + (static_cast<usize>(py) * s.width + px) * 4;
                const u32 a = src[3];
                for (int c = 0; c < 3; ++c) dst[c] = static_cast<u8>((src[c] * a + dst[c] * (255 - a)) / 255);
                dst[3] = s.alpha;
            }
        }
    });
}

bool try_handle_statusbar(Marshaler& m, MessageSendManager& msm,
                          windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam, bool ansi) {
    return msm.dispatch_statusbar_control(m, hwnd, msg, wParam, lParam, ansi);
}

} // namespace vitreo::winapi::user32
