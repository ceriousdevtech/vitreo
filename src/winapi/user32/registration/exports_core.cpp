// SPDX-License-Identifier: LGPL-2.1-only

/// @file exports_core.cpp
/// @brief user32 extended export table, slice "core".
///
/// Menus, window enumeration, system metrics and resource loading.
///
/// One contiguous run of the former create_user32_ext_thunks body, moved
/// verbatim; user32_ext_registration.cpp calls the slices in registration
/// order.

#include "winapi/user32/registration/registration_parts.hpp"

#include "ipc/hwnd_registry.hpp"
#include "winapi/user32/user32_ext.hpp"
#include "winapi/user32/windows/nc_metrics.hpp"
#include "winapi/user32/windows/set_cursor_pos.hpp"
#include "winapi/user32/messages/mouse_in_pointer.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/user32/user32_internal.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/user32/windows/kbd_layout.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "windowing/model/hwnd_manager.hpp"
#include "winapi/user32/windows/window.hpp"
#include "winapi/user32/classes/window_class.hpp"
#include "winapi/user32/resources/resources.hpp"
#include "windowing/resources/resource_walker.hpp"
#include "core/pe/parser/pe_structures.hpp"
#include "vitreo/result.hpp"
#include "winapi/core/export_table.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include <set>

#include <mutex>

#include <unordered_map>

namespace vitreo::winapi::inline user32 {

namespace {

void user32_GetWindowThreadProcessId(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE); m.set_return(0); return; }
    mgr.impl_GetWindowThreadProcessId(m);
}

void user32_IsWindow(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) { m.set_return(0); return; }
    mgr.impl_IsWindow(m);
}

// LoadBitmapA -- reads ANSI string names (integer IDs still work same as W)
void user32_LoadBitmapA(Marshaler& m, User32ExtManager& mgr) {
    u64 hInst = m.arg(0);
    GuestAddr name = m.arg_ptr(1);
    u32 handle = 0;
    GuestAddr module_base = static_cast<GuestAddr>(hInst);
    if (module_base == 0) {
        module_base = mgr.rsrc_image_base();
    }

    if (module_base != 0 && name != 0) {
        if (name < 0x10000) {
            // Integer resource ID -- delegate to the W version
            mgr.impl_LoadBitmapW(m);
            return;
        }
        // String resource name -- read as ANSI
        auto str_res = m.read_ansi_string(name);
        std::string str_name = str_res.is_ok() ? str_res.value() : "";

        if (!str_name.empty()) {
            std::u16string u16name;
            for (char c : str_name) {
                u16name.push_back(static_cast<char16_t>(static_cast<unsigned char>(c)));
            }
            if (auto info = try_get_resource_dir_from_module(mgr.memory(), module_base)) {
                auto res = windowing::find_resource_by_string_name(
                    mgr.memory(), info->image_base, info->rsrc_rva, info->rsrc_size,
                    windowing::RT::BITMAP, u16name.data(), static_cast<u16>(u16name.size()));
                if (res.data && res.size > 0) {
                    auto bmp_file = dib_to_bmp_file(res.data, res.size);
                    if (!bmp_file.empty()) {
                        handle = mgr.bitmap_host().register_bitmap_bmp(bmp_file);
                    }
                }
            }
        }
        VITREO_TRACE("[user32_ext] LoadBitmapA(hInst=0x%llx, name=\"%s\") -> 0x%x\n",
                     static_cast<unsigned long long>(hInst), str_name.c_str(), handle);
    }
    m.set_return(handle);
}

// impl_LoadImageW has a defaulted second parameter, so it is not a row shape
// by itself.
void user32_LoadImageW(Marshaler& m, User32ExtManager& mgr) { mgr.impl_LoadImageW(m); }

// LoadImageA -- ANSI variant for IMAGE_BITMAP support
void user32_LoadImageA(Marshaler& m, User32ExtManager& mgr) {
    u64 hInst = m.arg(0);
    GuestAddr name = m.arg_ptr(1);
    u32 type = static_cast<u32>(m.arg(2));
    u32 cx = static_cast<u32>(m.arg(3));
    u32 cy = static_cast<u32>(m.arg(4));
    u32 fuLoad = static_cast<u32>(m.arg(5));

    if (name != 0 && name < 0x10000) {
        // MAKEINTRESOURCE path is encoding-neutral, every type.
        mgr.impl_LoadImageW(m);
        return;
    }
    if (name == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    // An icon or cursor name (a resource name or, with
    // LR_LOADFROMFILE, a file) is the W call's after the ANSI
    // string is converted with CP_ACP (Learn: "Conventions for
    // Function Prototypes", the A entry converts and calls W).
    if (type != 0) {
        auto bytes = m.read_ansi_string(name, 4096);
        const std::string ansi = bytes.is_ok() ? bytes.value() : std::string{};
        std::u16string wide;
        if (!ansi.empty()) {
            const auto* src = reinterpret_cast<const u8*>(ansi.data());
            const auto need = codepage::multi_byte_to_wide(codepage::kCpAcp, 0, src,
                                                           ansi.size(), nullptr, 0);
            if (need.ok() && need.count > 0) {
                std::vector<u16> units(need.count);
                const auto got = codepage::multi_byte_to_wide(
                    codepage::kCpAcp, 0, src, ansi.size(), units.data(), units.size());
                if (got.ok()) wide.assign(units.begin(), units.begin() + got.count);
            }
        }
        mgr.impl_LoadImageW(m, &wide);
        return;
    }

    constexpr u32 LR_LOADFROMFILE = 0x0010;
    auto s = m.read_ansi_string(name);
    std::string win_path = s.is_ok() ? s.value() : "";

    if ((fuLoad & LR_LOADFROMFILE) != 0 && !win_path.empty()) {
        u32 handle = 0;
        auto bytes = read_all_bytes(mgr.vfs(), win_path);
        if (bytes.is_ok() && !bytes.value().empty()) {
            handle = mgr.bitmap_host().register_bitmap_bmp(bytes.value());
            if (handle == 0) set_last_error(error_codes::ERROR_INVALID_DATA);
        } else {
            set_last_error(2u);  // "LoadImageA(missing bmp)=NULL err=2"
        }
        VITREO_TRACE("[user32_ext] LoadImageA(file=\"%s\" type=BITMAP cx=%u cy=%u fu=0x%x) -> 0x%x\n",
                     win_path.c_str(), cx, cy, fuLoad, handle);
        m.set_return(handle);
        return;
    }

    // Named bitmap resource in module
    GuestAddr module_base = static_cast<GuestAddr>(hInst);
    if (module_base == 0) {
        module_base = mgr.rsrc_image_base();
    }

    u32 handle = 0;
    if (!win_path.empty() && module_base != 0) {
        std::u16string u16name;
        u16name.reserve(win_path.size());
        for (char c : win_path) {
            u16name.push_back(static_cast<char16_t>(static_cast<unsigned char>(c)));
        }

        if (auto info = try_get_resource_dir_from_module(mgr.memory(), module_base)) {
            auto res = windowing::find_resource_by_string_name(
                mgr.memory(), info->image_base, info->rsrc_rva, info->rsrc_size,
                windowing::RT::BITMAP,
                u16name.data(), static_cast<u16>(u16name.size()));
            if (res.data && res.size > 0) {
                auto bmp_file = dib_to_bmp_file(res.data, res.size);
                if (!bmp_file.empty()) {
                    handle = mgr.bitmap_host().register_bitmap_bmp(bmp_file);
                }
            }
        }
    }

    VITREO_TRACE("[user32_ext] LoadImageA(name=\"%s\" hInst=0x%llx type=BITMAP cx=%u cy=%u fu=0x%x) -> 0x%x\n",
                 win_path.c_str(),
                 static_cast<unsigned long long>(hInst),
                 cx, cy, fuLoad, handle);
    m.set_return(handle);
}

constexpr ExportRow<User32ExtManager> kUser32ExtCoreExports[] = {
    row<User32ExtManager, &User32ExtManager::impl_AppendMenuA>("AppendMenuA", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_AppendMenuW>("AppendMenuW", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_CallWindowProcW>("CallWindowProcW", 0, 20),
    row<User32ExtManager, &User32ExtManager::impl_CharNextA>("CharNextA", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_CharNextW>("CharNextW", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_CharNextExA>("CharNextExA", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_CharPrevA>("CharPrevA", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_CharPrevW>("CharPrevW", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_CheckDlgButton>("CheckDlgButton", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_IsDlgButtonChecked>("IsDlgButtonChecked", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_SendDlgItemMessageW>("SendDlgItemMessageW", 0, 20),
    row<User32ExtManager, &User32ExtManager::impl_SendDlgItemMessageA>("SendDlgItemMessageA", 0, 20),
    row<User32ExtManager, &User32ExtManager::impl_ChangeClipboardChain>("ChangeClipboardChain", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_CloseClipboard>("CloseClipboard", 0, 0),
    row<User32ExtManager, &User32ExtManager::impl_CreatePopupMenu>("CreatePopupMenu", 0, 0),
    row<User32ExtManager, &User32ExtManager::impl_EmptyClipboard>("EmptyClipboard", 0, 0),
    row<User32ExtManager, &User32ExtManager::impl_EnableMenuItem>("EnableMenuItem", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_FindWindowExA>("FindWindowExA", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_FindWindowExW>("FindWindowExW", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_EnumWindows>("EnumWindows", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_EnumThreadWindows>("EnumThreadWindows", 0, 12),
    row<User32ExtManager, user32_GetWindowThreadProcessId>("GetWindowThreadProcessId", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_GetDC>("GetDC", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_GetDCEx>("GetDCEx", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_WindowFromDC>("WindowFromDC", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_SetSysColors>("SetSysColors", 0, 12),
    // DWORD GetMessagePos(void) -- no parameters. Do not apply a
    // null-first-argument guard: arg(0) reads RCX, and a zero there is
    // not a missing pointer. The return is the screen point of the last
    // retrieved message, MAKELONG(x, y).
    row<User32ExtManager, &User32ExtManager::impl_GetMessagePos>("GetMessagePos", 0, 0),
    row<User32ExtManager, &User32ExtManager::impl_GetPropA>("GetPropA", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_GetPropW>("GetPropW", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_GetDialogBaseUnits>("GetDialogBaseUnits", 0, 0),
    row<User32ExtManager, &User32ExtManager::impl_GetSysColor>("GetSysColor", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_GetSystemMenu>("GetSystemMenu", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_GetSystemMetrics>("GetSystemMetrics", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_GetWindowLongW>("GetWindowLongW", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_GetWindowLongPtrW>("GetWindowLongPtrW", 0, 8),
    row<User32ExtManager, user32_IsWindow>("IsWindow", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_IsWindowEnabled>("IsWindowEnabled", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_LoadBitmapW>("LoadBitmapW", 0, 8),
    row<User32ExtManager, user32_LoadBitmapA>("LoadBitmapA", 0, 8),
    row<User32ExtManager, user32_LoadImageW>("LoadImageW", 0, 24),
    row<User32ExtManager, user32_LoadImageA>("LoadImageA", 0, 24),
};

}  // namespace

void add_user32_ext_exports_core(DllExports& exports, User32ExtManager& mgr) {
    append_rows(exports, kUser32ExtCoreExports, mgr);
}

} // namespace vitreo::winapi::user32
