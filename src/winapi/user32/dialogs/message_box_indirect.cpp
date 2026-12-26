// SPDX-License-Identifier: LGPL-2.1-only

/// @file message_box_indirect.cpp
/// @brief MessageBoxIndirectW.
///
/// A message box whose owner, text, caption and style come from a
/// MSGBOXPARAMSW block instead of from arguments.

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

void User32ExtManager::impl_MessageBoxIndirectW(Marshaler& m) {
    // int MessageBoxIndirectW(const MSGBOXPARAMSW*). The same box as
    // MessageBoxW with the owner, text, caption and style taken from the
    // structure (s2msg_msgbox_probe indirect_*: identical validation and
    // results; cbSize is not checked). MSGBOXPARAMSW:
    //   x86: cbSize@0 hwndOwner@4 hInstance@8 lpszText@12 lpszCaption@16
    //        dwStyle@20
    //   x64: cbSize@0 hwndOwner@8 hInstance@16 lpszText@24 lpszCaption@32
    //        dwStyle@40
    // lpszText / lpszCaption may be string-resource identifiers in
    // hInstance (Learn MSGBOXPARAMSW). MB_USERICON's lpszIcon only picks the
    // picture, and lpfnMsgBoxCallback only runs for MB_HELP's Help button,
    // which the host alert does not offer.
    const GuestAddr params = m.arg_ptr(0);
    const bool is64 = m.cpu_is_64bit();
    const auto ptr_at = [&](u32 x86_off, u32 x64_off) -> u64 {
        return is64 ? m.read_u64(params + x64_off).value_or(0)
                    : m.read_u32(params + x86_off).value_or(0);
    };
    if (params == 0) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0u);
        return;
    }
    const auto owner = static_cast<windowing::HWND>(ptr_at(4, 8));
    const u64 instance = ptr_at(8, 16);
    const u64 text_ptr = ptr_at(12, 24);
    const u64 caption_ptr = ptr_at(16, 32);
    const u32 style = m.read_u32(params + (is64 ? 40 : 20)).value_or(0);

    const auto read_text = [&](u64 value, const std::string& fallback) -> std::string {
        if (value == 0) return fallback;
        if (value <= 0xFFFF) {
            // A string resource of hInstance. Staged below the guest stack
            // pointer and copied out before anything can run guest code.
            if (m_resource_mgr == nullptr || !m.has_cpu()) return fallback;
            const GuestAddr scratch =
                (static_cast<GuestAddr>(m.cpu()->gpr.rsp) - 0x1000u) & ~GuestAddr{0xF};
            const i32 len = m_resource_mgr->load_string(
                static_cast<GuestAddr>(instance), static_cast<u32>(value), scratch, 1024);
            if (len <= 0) return fallback;
            auto res = m.read_wide_string(scratch);
            return res.is_ok() ? res.value() : fallback;
        }
        auto res = m.read_wide_string(static_cast<GuestAddr>(value));
        return res.is_ok() ? res.value() : fallback;
    };
    // Learn MessageBox: NULL lpText is empty, NULL lpCaption is "Error".
    const std::string text = read_text(text_ptr, "");
    const std::string caption = read_text(caption_ptr, "Error");
    std::fprintf(stderr, "[msgbox] MessageBoxIndirectW: [%s] '%s' style=0x%x owner=0x%x\n",
                 caption.c_str(), text.c_str(), style, static_cast<unsigned>(owner));
    if (m_resource_mgr == nullptr) {
        // No box can be shown; answering a button nobody pressed would
        // confirm whatever the application asked (an uninstaller's "Yes").
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!MessageBoxIndirectW: "
                             "no message box host is attached\n");
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        m.set_return(0u);
        return;
    }
    const i32 result = m_resource_mgr->message_box(owner, caption, text, style);
    m.set_return(static_cast<u64>(static_cast<u32>(result)));
}

} // namespace vitreo::winapi::user32
