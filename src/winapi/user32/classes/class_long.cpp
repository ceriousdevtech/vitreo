// SPDX-License-Identifier: LGPL-2.1-only

/// @file class_long.cpp
/// @brief Class longs: GetClassLong(Ptr)W, SetClassLong(Ptr)W and the index rules.
///
/// Reads and writes of the WNDCLASS fields and the class extra bytes by
/// GCL_* / GCLP_* / GCW_ATOM index. The ANSI getter is in class_charset.cpp.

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

// ---------------------------------------------------------------------------
// Class longs: GetClassLong(Ptr)A/W, SetClassLong(Ptr)A/W, Get/SetClassWord.
//
// Contract: Learn GetClassLongPtrW / SetClassLongPtrW / GetClassWord and the
// winuser.h GCL_* / GCLP_* / GCW_ATOM indices; measured in s1win_api_probe
// ("-- classes") and s1win_class_probe: invalid indices and extra-memory
// offsets past cbClsExtra fail with ERROR_INVALID_INDEX; on x64 the 32-bit
// functions reject the pointer-valued indices; GCW_ATOM cannot be set
// (SetClassLong: ERROR_INVALID_PARAMETER, SetClassWord: ERROR_INVALID_INDEX).
// ---------------------------------------------------------------------------

namespace {

constexpr i32 kGclMenuName      = -8;
constexpr i32 kGclHbrBackground = -10;
constexpr i32 kGclHCursor       = -12;
constexpr i32 kGclHIcon         = -14;
constexpr i32 kGclHModule       = -16;
constexpr i32 kGclCbWndExtra    = -18;
constexpr i32 kGclCbClsExtra    = -20;
constexpr i32 kGclWndProc       = -24;
constexpr i32 kGclStyle         = -26;
constexpr i32 kGcwAtom          = -32;
constexpr i32 kGclHIconSm       = -34;

bool pointer_class_index(i32 index) {
    return index == kGclMenuName || index == kGclHbrBackground ||
           index == kGclHCursor || index == kGclHIcon || index == kGclHModule ||
           index == kGclWndProc || index == kGclHIconSm;
}

} // namespace

WindowClassData* User32ExtManager::window_class(const windowing::WindowData& win) {
    if (WindowClassData* cls = m_class_mgr.find_by_id_mut(win.class_id)) return cls;
    if (win.class_atom >= 0xC000) return m_class_mgr.find_by_atom_mut(win.class_atom);
    if (win.is_dialog) {
        return const_cast<WindowClassData*>(m_class_mgr.find_by_name(L"#32770"));
    }
    if (!win.class_name.empty()) {
        return const_cast<WindowClassData*>(m_class_mgr.find_by_name(win.class_name));
    }
    return nullptr;
}

void User32ExtManager::class_long_get(Marshaler& m, u32 width) {
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const i32 index = static_cast<i32>(m.arg(1));
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (!win) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    const WindowClassData* cls = window_class(*win);
    u64 value = 0;
    bool valid = cls != nullptr;
    if (valid && index >= 0) {
        valid = static_cast<u64>(index) + width <= cls->extra.size();
        if (valid) {
            for (u32 i = 0; i < width; ++i) {
                value |= static_cast<u64>(cls->extra[static_cast<usize>(index) + i]) << (8 * i);
            }
        }
    } else if (valid) {
        if (width == 2) {
            valid = index == kGcwAtom;
        } else if (width == 4 && m_is_64bit && pointer_class_index(index)) {
            valid = false;
        }
        if (valid) {
            switch (index) {
            case kGclMenuName:      value = cls->menu_name_ptr; break;
            case kGclHbrBackground: value = cls->hbr_background; break;
            case kGclHCursor:       value = m_class_mgr.class_cursor(*cls); break;
            case kGclHIcon:         value = cls->hicon; break;
            case kGclHModule:
                value = cls->system ? m_class_mgr.system_module() : cls->hinstance;
                break;
            case kGclCbWndExtra:    value = static_cast<u32>(cls->wnd_extra); break;
            case kGclCbClsExtra:    value = static_cast<u32>(cls->cls_extra); break;
            case kGclWndProc:
                value = resolve_system_class_wndproc(cls->wndproc);
                break;
            case kGclStyle:         value = cls->style; break;
            case kGcwAtom:          value = cls->atom; break;
            case kGclHIconSm:       value = cls->hicon_sm; break;
            default:                valid = false; break;
            }
        }
    }
    if (!valid) {
        set_last_error(user32_errors::ERROR_INVALID_INDEX);
        m.set_return(0u);
        return;
    }
    if (width == 2) value &= 0xFFFFull;
    if (width == 4) value &= 0xFFFFFFFFull;
    m.set_return(value);
}

void User32ExtManager::class_long_set(Marshaler& m, u32 width) {
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const i32 index = static_cast<i32>(m.arg(1));
    u64 value = m.arg(2);
    if (width == 2) value &= 0xFFFFull;
    if (width == 4) value &= 0xFFFFFFFFull;
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (!win) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    WindowClassData* cls = window_class(*win);
    if (!cls) {
        set_last_error(user32_errors::ERROR_INVALID_INDEX);
        m.set_return(0u);
        return;
    }
    u64 previous = 0;
    if (index >= 0) {
        if (static_cast<u64>(index) + width > cls->extra.size()) {
            set_last_error(user32_errors::ERROR_INVALID_INDEX);
            m.set_return(0u);
            return;
        }
        for (u32 i = 0; i < width; ++i) {
            const usize at = static_cast<usize>(index) + i;
            previous |= static_cast<u64>(cls->extra[at]) << (8 * i);
            cls->extra[at] = static_cast<u8>((value >> (8 * i)) & 0xFFu);
        }
        m.set_return(previous);
        return;
    }
    if (width == 2 || (width == 4 && m_is_64bit && pointer_class_index(index))) {
        set_last_error(user32_errors::ERROR_INVALID_INDEX);
        m.set_return(0u);
        return;
    }
    switch (index) {
    case kGclMenuName:      previous = cls->menu_name_ptr; cls->menu_name_ptr = value; break;
    case kGclHbrBackground: previous = cls->hbr_background; cls->hbr_background = value; break;
    case kGclHCursor:
        previous = m_class_mgr.class_cursor(*cls);
        cls->hcursor = value;
        cls->arrow_cursor = false;
        break;
    case kGclHIcon:         previous = cls->hicon; cls->hicon = value; break;
    case kGclHModule:
        previous = cls->system ? m_class_mgr.system_module() : cls->hinstance;
        cls->hinstance = value;
        break;
    // Learn SetClassLongPtrW: GCL_CBWNDEXTRA / GCL_CBCLSEXTRA set the size
    // "but do not change the number of extra bytes already allocated".
    case kGclCbWndExtra:
        previous = static_cast<u32>(cls->wnd_extra);
        cls->wnd_extra = static_cast<i32>(value);
        break;
    case kGclCbClsExtra:
        previous = static_cast<u32>(cls->cls_extra);
        cls->cls_extra = static_cast<i32>(value);
        break;
    case kGclWndProc:
        // Existing windows keep their procedure; new ones get this one
        // (measured, existing_window_keeps_proc / new_window_uses_new_proc).
        previous = resolve_system_class_wndproc(cls->wndproc);
        cls->wndproc = value;
        break;
    case kGclStyle:         previous = cls->style; cls->style = static_cast<u32>(value); break;
    case kGclHIconSm:       previous = cls->hicon_sm; cls->hicon_sm = value; break;
    case kGcwAtom:
        // Measured (setclasslong_atom): ERROR_INVALID_PARAMETER.
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    default:
        set_last_error(user32_errors::ERROR_INVALID_INDEX);
        m.set_return(0u);
        return;
    }
    if (width == 4) previous &= 0xFFFFFFFFull;
    m.set_return(previous);
}

void User32ExtManager::impl_SetClassLongW(Marshaler& m) { class_long_set(m, 4); }

void User32ExtManager::impl_GetClassLongW(Marshaler& m) { class_long_get(m, 4); }

void User32ExtManager::impl_GetClassLongPtrW(Marshaler& m) {
    class_long_get(m, m_is_64bit ? 8u : 4u);
}

void User32ExtManager::impl_SetClassLongPtrW(Marshaler& m) {
    class_long_set(m, m_is_64bit ? 8u : 4u);
}

} // namespace vitreo::winapi::user32
