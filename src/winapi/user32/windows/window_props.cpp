// SPDX-License-Identifier: LGPL-2.1-only

/// @file window_props.cpp
/// @brief Window properties: SetProp, GetProp and RemoveProp (A and W).
///
/// The per-window property list keyed by atom or string name, and its
/// removal when the window is destroyed.

#include "winapi/user32/user32_ext.hpp"
#include "winapi/user32/user32_internal.hpp"
#include "winapi/common/display_device_identity.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/user32/messages/message_loop.hpp"
#include "winapi/user32/messages/message_time.hpp"
#include "winapi/user32/messages/message_send.hpp"
#include "winapi/kernel32/system/time.hpp"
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
#include "winapi/kernel32/system/global_atoms.hpp"
#include "winapi/user32/ansi_text.hpp"
#include "core/memory/guest_memory.hpp"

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
// Window properties: SetProp / GetProp / RemoveProp / EnumProps(Ex) (A/W).
//
// Contract: Learn SetPropW / GetPropW / RemovePropW / EnumPropsExW. A
// property is named by a global atom: a string name is the string's atom in
// the global atom table, a MAKEINTATOM name is its own key. Measured
// (prop_atom_probe{32,64}.expected):
//  - SetProp with a string adds the string to the global atom table; the
//    atom stays after RemoveProp and DestroyWindow;
//  - GetProp by the atom finds a property set by its string and the other
//    way round (case-insensitively, through either A or W);
//  - SetProp with an atom value adds no reference: after GlobalDeleteAtom the
//    property is still found by the value but no longer by the string;
//  - any atom value works as a name, also one that names no string;
//  - "#nnnnn" names the integer atom nnnnn;
//  - EnumPropsEx enumerates in insertion order: a string atom's property
//    with its string, an integer atom's with the atom in place of the
//    string, and skips string-range atoms (0xC000+) that name no string; it
//    returns the last callback result, -1 for no property or an invalid
//    window (ERROR_INVALID_WINDOW_HANDLE).
// Measured earlier (s1win_api_probe "-- props"): an invalid window is
// ERROR_INVALID_WINDOW_HANDLE for SetProp / GetProp / RemoveProp, a NULL
// name ERROR_INVALID_PARAMETER for SetProp, and a string no atom exists for
// fails with ERROR_FILE_NOT_FOUND.
// ---------------------------------------------------------------------------

namespace {
std::string prop_name_utf8(Marshaler& m, GuestAddr name, bool ansi, bool& ok) {
    auto s = ansi ? m.read_ansi_string(name, 1024) : m.read_wide_string(name, 1024);
    ok = s.is_ok();
    if (!ok) return {};
    if (!ansi) return s.value();
    return wstring_to_utf8(ansi_text::text_from_acp(s.value()));
}
} // namespace

void User32ExtManager::prop_call(Marshaler& m, PropOp op, bool ansi) {
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const GuestAddr name = m.arg_ptr(1);
    if (!m_hwnd_mgr.is_valid(hwnd)) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    if (name == 0) {
        if (op == PropOp::Set) set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    u16 atom = 0;
    if (name < 0x10000) {
        atom = static_cast<u16>(name);
    } else {
        bool ok = false;
        const std::string text = prop_name_utf8(m, name, ansi, ok);
        if (!ok || text.empty()) {
            if (op == PropOp::Set) set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0u);
            return;
        }
        const auto found = op == PropOp::Set ? global_atom_add(text) : global_atom_find(text);
        if (!found) {
            set_last_error(op == PropOp::Set ? error_codes::ERROR_NOT_ENOUGH_MEMORY
                                             : error_codes::ERROR_FILE_NOT_FOUND);
            m.set_return(0u);
            return;
        }
        atom = *found;
    }
    std::lock_guard property_lock(m_props_mutex);
    auto& list = m_props[hwnd];
    auto it = std::find_if(list.begin(), list.end(), [&](const auto& e) { return e.first == atom; });
    if (op == PropOp::Set) {
        if (it == list.end()) list.emplace_back(atom, m.arg(2));
        else it->second = m.arg(2);
        m.set_return(1u);
        return;
    }
    if (it == list.end()) {
        if (list.empty()) m_props.erase(hwnd);
        m.set_return(0u);
        return;
    }
    const u64 data = it->second;
    if (op == PropOp::Remove) {
        list.erase(it);
        if (list.empty()) m_props.erase(hwnd);
    }
    m.set_return(data);
}

void User32ExtManager::enum_props(Marshaler& m, bool ex, bool ansi) {
    // int EnumPropsExW(HWND, PROPENUMPROCEXW, LPARAM) /
    // int EnumPropsW(HWND, PROPENUMPROCW).
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const GuestAddr proc = m.arg_ptr(1);
    const u64 lparam = ex ? m.arg(2) : 0;
    if (!m_hwnd_mgr.is_valid(hwnd)) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(static_cast<u64>(-1));
        return;
    }
    std::vector<std::pair<u16, u64>> list;
    {
        std::lock_guard property_lock(m_props_mutex);
        if (auto it = m_props.find(hwnd); it != m_props.end()) list = it->second;
    }
    i64 last = -1;
    if (!m_guest_call || proc == 0) {
        m.set_return(static_cast<u64>(last));
        return;
    }
    const bool x64 = m.cpu_is_64bit();
    constexpr u32 kNameBytes = 1024;
    const GuestAddr buf = m.memory().map_first_fit(0x10800000, kNameBytes, MemoryProtection::ReadWrite);
    for (const auto& [atom, data] : list) {
        u64 name_arg = atom;
        if (atom >= 0xC000) {
            const auto name = global_atom_name(atom);
            if (!name || buf == 0) continue;   // no string: not enumerated (measured)
            if (ansi) {
                const std::string bytes = ansi_text::to_ansi(utf8_to_wstring(*name));
                const usize n = std::min<usize>(bytes.size(), kNameBytes - 1);
                for (usize i = 0; i < n; ++i) (void)m.write_u8(buf + i, static_cast<u8>(bytes[i]));
                (void)m.write_u8(buf + n, 0);
            } else {
                const std::u16string w = ansi_text::text_to_utf16(utf8_to_wstring(*name));
                const usize n = std::min<usize>(w.size(), kNameBytes / 2 - 1);
                for (usize i = 0; i < n; ++i) (void)m.write_u16(buf + i * 2, static_cast<u16>(w[i]));
                (void)m.write_u16(buf + n * 2, 0);
            }
            name_arg = buf;
        }
        const u64 args[4] = {static_cast<u64>(hwnd), name_arg, data, lparam};
        const u64 r = m_guest_call(proc, args, ex ? 4 : 3, x64);
        last = static_cast<i32>(static_cast<u32>(r));
        if (static_cast<u32>(r) == 0) break;
    }
    if (buf) (void)m.memory().unmap_region(buf, kNameBytes);
    m.set_return(static_cast<u64>(last));
}

void User32ExtManager::impl_SetPropA(Marshaler& m) { prop_call(m, PropOp::Set, true); }
void User32ExtManager::impl_SetPropW(Marshaler& m) { prop_call(m, PropOp::Set, false); }
void User32ExtManager::impl_GetPropA(Marshaler& m) { prop_call(m, PropOp::Get, true); }
void User32ExtManager::impl_GetPropW(Marshaler& m) { prop_call(m, PropOp::Get, false); }
void User32ExtManager::impl_RemovePropA(Marshaler& m) { prop_call(m, PropOp::Remove, true); }
void User32ExtManager::impl_RemovePropW(Marshaler& m) { prop_call(m, PropOp::Remove, false); }
void User32ExtManager::impl_EnumPropsA(Marshaler& m) { enum_props(m, false, true); }
void User32ExtManager::impl_EnumPropsW(Marshaler& m) { enum_props(m, false, false); }
void User32ExtManager::impl_EnumPropsExA(Marshaler& m) { enum_props(m, true, true); }
void User32ExtManager::impl_EnumPropsExW(Marshaler& m) { enum_props(m, true, false); }

void User32ExtManager::drop_window_props(windowing::HWND hwnd) {
    std::lock_guard property_lock(m_props_mutex);
    m_props.erase(hwnd);
}

} // namespace vitreo::winapi::user32
