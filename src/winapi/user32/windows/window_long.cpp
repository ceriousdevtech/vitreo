// SPDX-License-Identifier: LGPL-2.1-only

/// @file window_long.cpp
/// @brief Window longs: GetWindowLong(Ptr)W, SetWindowLong(Ptr)W and style changes.
///
/// Reads and writes of the GWL_* / GWLP_* fields and the window extra bytes,
/// including the WM_STYLECHANGING / WM_STYLECHANGED exchange a style write
/// goes through.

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
#include "winapi/user32/windows/window_publication.hpp"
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
// Window longs: GetWindowLong(Ptr)A/W and SetWindowLong(Ptr)A/W.
//
// Contract: Microsoft Learn GetWindowLongPtrW / SetWindowLongPtrW and the
// winuser.h index constants. What Learn leaves open is measured in
// tools/oracle_probe/s1win_api_probe.c ("-- window longs") and
// s1win_style_probe.c: invalid indices fail with ERROR_INVALID_INDEX, a
// positive index is valid while index + size <= cbWndExtra (unaligned is
// fine), the 32-bit functions on x64 reject GWL_WNDPROC/GWL_HINSTANCE/
// GWL_HWNDPARENT, and success never touches the last error.
// ---------------------------------------------------------------------------

namespace {

constexpr i32 kGwlWndProc    = -4;
constexpr i32 kGwlHInstance  = -6;
constexpr i32 kGwlHwndParent = -8;
constexpr i32 kGwlId         = -12;
constexpr i32 kGwlStyle      = -16;
constexpr i32 kGwlExStyle    = -20;
constexpr i32 kGwlUserData   = -21;

constexpr u32 kWsExDlgModalFrame = 0x00000001u;
constexpr u32 kWsExTopmost       = 0x00000008u;
constexpr u32 kWsExWindowEdge    = 0x00000100u;
constexpr u32 kWsExStaticEdge    = 0x00020000u;
constexpr u32 kWsExNoRedirectionBitmap = 0x00200000u;
/// Extended-style bits SetWindowLong(GWL_EXSTYLE) drops without an error
/// (measured bit by bit, s1win_style_probe "-- exstyle bits": the bits
/// CreateWindowEx rejects, plus 0x800).
constexpr u32 kWsExDroppedOnSet  = 0xF5808000u | 0x00000800u;

constexpr u32 kWmStyleChanging = 0x007C;
constexpr u32 kWmStyleChanged  = 0x007D;

bool top_level_window(const windowing::WindowData& win) {
    return win.parent == windowing::HWND_DESKTOP ||
           win.parent == windowing::NULL_HWND ||
           win.parent == windowing::HWND_MESSAGE || win.is_message_only;
}

/// WS_EX_WINDOWEDGE is derived from the frame, never stored as asked
/// (measured, s1win_style_probe "-- setwindowlong style transitions" and
/// "-- setwindowlong exstyle").
u32 derive_window_edge(u32 style, u32 ex_style) {
    const bool edge = (ex_style & kWsExDlgModalFrame) != 0 ||
        ((style & (windowing::WS::DLGFRAME | windowing::WS::THICKFRAME)) != 0 &&
         (ex_style & kWsExStaticEdge) == 0);
    return edge ? (ex_style | kWsExWindowEdge) : (ex_style & ~kWsExWindowEdge);
}

u64 read_extra(const windowing::WindowData& win, i32 off, u32 size) {
    u64 v = 0;
    for (u32 i = 0; i < size; ++i) {
        v |= static_cast<u64>(win.extra_bytes[static_cast<usize>(off) + i]) << (8 * i);
    }
    return v;
}

u64 write_extra(windowing::WindowData& win, i32 off, u64 value, u32 size) {
    u64 prev = 0;
    for (u32 i = 0; i < size; ++i) {
        const usize at = static_cast<usize>(off) + i;
        prev |= static_cast<u64>(win.extra_bytes[at]) << (8 * i);
        win.extra_bytes[at] = static_cast<u8>((value >> (8 * i)) & 0xFFu);
    }
    return prev;
}

bool extra_in_range(const windowing::WindowData& win, i32 index, u32 size) {
    return index >= 0 &&
           static_cast<u64>(index) + size <= static_cast<u64>(win.extra_bytes.size());
}

} // namespace

bool User32ExtManager::window_long_index_valid(i32 index, bool ptr_api) const {
    if (index == kGwlStyle || index == kGwlExStyle || index == kGwlUserData ||
        index == kGwlId) {
        return true;
    }
    if (index == kGwlWndProc || index == kGwlHInstance || index == kGwlHwndParent) {
        // winuser.h defines GWL_WNDPROC/GWL_HINSTANCE/GWL_HWNDPARENT only for
        // !_WIN64; the 32-bit functions reject them on x64 (measured,
        // gwl_wndproc_minus4_nonzero et al.).
        return ptr_api || !m_is_64bit;
    }
    return false;
}

u64 User32ExtManager::window_menu(windowing::HWND hwnd) const {
    auto it = m_window_menus.find(hwnd);
    return it == m_window_menus.end() ? 0 : it->second;
}

void User32ExtManager::window_long_get(Marshaler& m, bool ptr_api, bool ansi) {
    (void)ansi;  // A/W wndproc handle translation is not modelled (see report)
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const i32 index = static_cast<i32>(m.arg(1));
    const u32 size = (ptr_api && m_is_64bit) ? 8u : 4u;
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (!win) {
        // Another process's window answers from the state its owner
        // published (cross_process_find_window_probe "Style", "GWLP_*"):
        // style, extended style, instance, ID, parent and user data read
        // like a local window's; the window procedure is refused with
        // ERROR_ACCESS_DENIED; a window with no extra bytes has no valid
        // non-negative index.
        const auto remote = ipc::hwnd_registry_lookup(static_cast<u32>(hwnd));
        const auto attrs = remote ? ipc::hwnd_registry_attributes(static_cast<u32>(hwnd))
                                  : std::nullopt;
        if (!remote || !attrs) {
            set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
            m.set_return(0u);
            return;
        }
        if (index >= 0) {
            static std::atomic<bool> reported{false};
            if (!reported.exchange(true)) {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!GetWindowLong: extra "
                                     "window bytes of another process's window\n");
            }
            set_last_error(user32_errors::ERROR_INVALID_INDEX);
            m.set_return(0u);
            return;
        }
        if (!window_long_index_valid(index, ptr_api)) {
            set_last_error(user32_errors::ERROR_INVALID_INDEX);
            m.set_return(0u);
            return;
        }
        u64 remote_value = 0;
        const bool child = (attrs->style & windowing::WS::CHILD) != 0;
        switch (index) {
        case kGwlStyle:
            // WS_VISIBLE follows the visibility the owner publishes with
            // every ShowWindow (probe "Style visible").
            remote_value = (attrs->style & ~windowing::WS::VISIBLE) |
                           (remote->visible ? windowing::WS::VISIBLE : 0u);
            break;
        case kGwlExStyle:   remote_value = attrs->ex_style; break;
        case kGwlUserData:  remote_value = attrs->user_data; break;
        case kGwlHInstance: remote_value = attrs->hinstance; break;
        case kGwlId:        remote_value = child ? attrs->ctrl_id : 0u; break;
        case kGwlHwndParent:
            remote_value = child ? remote->parent_hwnd : 0u;
            break;
        case kGwlWndProc:
            set_last_error(error_codes::ERROR_ACCESS_DENIED);
            m.set_return(0u);
            return;
        default: break;
        }
        if (size == 4) remote_value &= 0xFFFFFFFFull;
        m.set_return(remote_value);
        return;
    }
    u64 value = 0;
    if (index >= 0) {
        const u32 ptr = m_is_64bit ? 8u : 4u;
        if (win->is_dialog && index == 0) {
            value = win->msg_result;                    // DWLP_MSGRESULT
        } else if (win->is_dialog && static_cast<u32>(index) == ptr) {
            value = win->dlgproc;                       // DWLP_DLGPROC
        } else if (extra_in_range(*win, index, size)) {
            value = read_extra(*win, index, size);
        } else {
            set_last_error(user32_errors::ERROR_INVALID_INDEX);
            m.set_return(0u);
            return;
        }
    } else if (!window_long_index_valid(index, ptr_api)) {
        set_last_error(user32_errors::ERROR_INVALID_INDEX);
        m.set_return(0u);
        return;
    } else {
        switch (index) {
        case kGwlStyle:    value = win->style; break;
        case kGwlExStyle:  value = win->ex_style; break;
        case kGwlUserData: value = win->user_data; break;
        case kGwlWndProc:
            value = reported_wndproc(*win);
            // x64: the #32770 class procedure serves both character sets and
            // reads back as the DefDlgProc of the calling function's
            // (dialog_private_class_probe64 unicode_predef_w: GetWindowLongPtrA
            // on a Unicode dialog is DefDlgProcA). An application dialog
            // class keeps its registered procedure (unicode_wclass_*: not A).
            if (m_is_64bit && win->is_dialog && win->wndproc == win->dlgproc &&
                win->class_name == L"#32770") {
                if (const u64 proc = predefined_dialog_wndproc_address(ansi)) value = proc;
            }
            // x86: Windows reports neither DefDlgProcA nor DefDlgProcW for a
            // dialog whose procedure is the predefined one (measured,
            // dialog_private_class_probe32 wndproc_is_defdlgproc*=0); the
            // value it returns is not modelled, so the export stands in.
            if (!m_is_64bit && win->is_dialog && win->wndproc == win->dlgproc) {
                static bool logged = false;
                if (!logged) {
                    logged = true;
                    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!GetWindowLong(GWLP_WNDPROC): x86 value "
                                         "of the predefined dialog procedure (DefDlgProc export reported)\n");
                }
            }
            break;
        case kGwlHInstance: value = win->hinstance; break;
        case kGwlHwndParent:
            // A child reports its parent, a top-level window its owner
            // (Learn: GetWindowLongPtrW, GWLP_HWNDPARENT; measured
            // gwlp_hwndparent_is_owner / gwlp_hwndparent_child_is_parent).
            value = (win->style & windowing::WS::CHILD) != 0 && !top_level_window(*win)
                ? static_cast<u64>(win->parent)
                : (win->is_message_only ? static_cast<u64>(win->parent)
                                        : static_cast<u64>(win->owner));
            break;
        case kGwlId:
            // A top-level window's GWL_ID is its menu handle (measured,
            // gwlp_id_toplevel_with_menu).
            value = top_level_window(*win) ? window_menu(hwnd)
                                           : static_cast<u64>(win->ctrl_id);
            break;
        default: break;
        }
    }
    if (size == 4) value &= 0xFFFFFFFFull;
    VITREO_TRACE("[user32_ext] GetWindowLong%s%c(hwnd=0x%x, %d) -> 0x%llx\n",
                 ptr_api ? "Ptr" : "", ansi ? 'A' : 'W', hwnd, index,
                 static_cast<unsigned long long>(value));
    m.set_return(value);
}

bool User32ExtManager::change_window_style(windowing::HWND hwnd, bool ex,
                                           u32 requested, u32& previous) {
    windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (!win) return false;
    previous = ex ? win->ex_style : win->style;
    u32 proposed = requested;
    if (ex) {
        // WS_EX_NOREDIRECTIONBITMAP can only be given at creation (measured:
        // ERROR_INVALID_PARAMETER, nothing changes, return 0).
        if ((requested & kWsExNoRedirectionBitmap) != 0 &&
            (previous & kWsExNoRedirectionBitmap) == 0) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            return false;
        }
        proposed &= ~kWsExDroppedOnSet;
        // WS_EX_TOPMOST follows the Z order; only SetWindowPos changes it.
        proposed = (proposed & ~kWsExTopmost) | (previous & kWsExTopmost);
        proposed = derive_window_edge(win->style, proposed);
    } else if (top_level_window(*win)) {
        // Every top-level window keeps WS_CLIPSIBLINGS (measured).
        proposed |= windowing::WS::CLIPSIBLINGS;
    }

    // WM_STYLECHANGING / WM_STYLECHANGED carry a STYLESTRUCT the procedure
    // may edit (Learn: WM_STYLECHANGING, "styleNew ... can be changed").
    const u64 which = static_cast<u64>(static_cast<i64>(ex ? kGwlExStyle : kGwlStyle));
    auto frame = m_thread_scratch.reserve(8);
    const GuestAddr ss = frame.address();
    const bool send = ss != 0 && m_msgsend_mgr != nullptr && win->wndproc != 0;
    if (send) {
        // WM_STYLECHANGING shows the caller's value as given; USER's own
        // adjustments (WS_CLIPSIBLINGS, WS_EX_TOPMOST, WS_EX_WINDOWEDGE) are
        // applied afterwards and appear in WM_STYLECHANGED (measured,
        // s1win_msgseq_probe setwindowlong_style_hidden: CHANGING 80800000,
        // CHANGED 84800000; setwindowlong_exstyle_topmost_bit: 88 then 80).
        (void)m_memory.write_u32(ss + 0, previous);
        (void)m_memory.write_u32(ss + 4, requested);
        (void)m_msgsend_mgr->send_message(hwnd, kWmStyleChanging, which, ss);
        const u32 edited = m_memory.read_u32(ss + 4).value_or(requested);
        win = m_hwnd_mgr.find(hwnd);
        if (!win) return true;
        if (edited != requested) {
            proposed = edited;
            if (ex) proposed &= ~kWsExDroppedOnSet;
        }
    }
    u32 final_value=proposed;bool visibility_changed=false;
    const auto geometry=m_hwnd_mgr.update_geometry(hwnd,[&](auto& data) {
        if(ex) {
            final_value=(final_value&~kWsExTopmost)|(data.ex_style&kWsExTopmost);
            final_value=derive_window_edge(data.style,final_value);data.ex_style=final_value;
        } else {
            if(top_level_window(data))final_value|=windowing::WS::CLIPSIBLINGS;
            data.style=final_value;
            const bool now_visible=(final_value&windowing::WS::VISIBLE)!=0;
            visibility_changed=data.visible!=now_visible;data.visible=now_visible;
            if(visibility_changed)data.host_visibility_pending=!data.host_visibility_pending;
            data.enabled=(final_value&windowing::WS::DISABLED)==0;
            data.minimized=(final_value&windowing::WS::MINIMIZE)!=0;
            data.maximized=(final_value&windowing::WS::MAXIMIZE)!=0;
            data.ex_style=derive_window_edge(final_value,data.ex_style);
        }
    });
    if(!geometry)return true;
    publish_window_attributes(m_hwnd_mgr, hwnd);
    if(visibility_changed){
        ipc::hwnd_registry_set_visible(static_cast<u32>(hwnd),geometry->visible);
    }
    if(!ex)m_hwnd_mgr.child_style_changed(hwnd,previous);
    ipc::hwnd_registry_scene_changed();
    // Learn (SetLayeredWindowAttributes): clearing WS_EX_LAYERED ends the
    // window's layering; setting it again starts from nothing.
    constexpr u32 kWsExLayered = 0x00080000u;
    if (ex && (previous & kWsExLayered) != 0 && (final_value & kWsExLayered) == 0) {
        layered_style_cleared(hwnd);
    }
    if (send) {
        (void)m_memory.write_u32(ss + 0, previous);
        (void)m_memory.write_u32(ss + 4, final_value);
        (void)m_msgsend_mgr->send_message(hwnd, kWmStyleChanged, which, ss);
    }
    return true;
}

void User32ExtManager::window_long_set(Marshaler& m, bool ptr_api, bool ansi) {
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const i32 index = static_cast<i32>(m.arg(1));
    const u32 size = (ptr_api && m_is_64bit) ? 8u : 4u;
    u64 value = m.arg(2);
    if (size == 4) value &= 0xFFFFFFFFull;
    windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (!win) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    u64 previous = 0;
    if (index >= 0) {
        const u32 ptr = m_is_64bit ? 8u : 4u;
        if (win->is_dialog && index == 0) {
            previous = win->msg_result;                 // DWLP_MSGRESULT
            win->msg_result = value;
        } else if (win->is_dialog && static_cast<u32>(index) == ptr) {
            previous = win->dlgproc;                    // DWLP_DLGPROC
            // A window procedure still equal to the dialog procedure stands
            // for the predefined dialog procedure: it calls the new one.
            if (win->wndproc == win->dlgproc) win->wndproc = value;
            win->dlgproc = value;
        } else if (extra_in_range(*win, index, size)) {
            previous = write_extra(*win, index, value, size);
        } else {
            set_last_error(user32_errors::ERROR_INVALID_INDEX);
            m.set_return(0u);
            return;
        }
    } else if (!window_long_index_valid(index, ptr_api)) {
        set_last_error(user32_errors::ERROR_INVALID_INDEX);
        m.set_return(0u);
        return;
    } else {
        switch (index) {
        case kGwlStyle:
        case kGwlExStyle: {
            u32 prev32 = 0;
            if (!change_window_style(hwnd, index == kGwlExStyle,
                                     static_cast<u32>(value), prev32)) {
                m.set_return(0u);
                return;
            }
            previous = prev32;
            break;
        }
        case kGwlUserData:
            previous = win->user_data;
            win->user_data = value;
            // A peer process reads GWLP_USERDATA from the published copy.
            if (previous != value) publish_window_attributes(m_hwnd_mgr, hwnd);
            break;
        case kGwlWndProc: {
            previous = reported_wndproc(*win);
            // Restoring a dialog's saved DefDlgProc puts it back on the
            // predefined dialog procedure, which follows DWLP_DLGPROC.
            if (win->is_dialog && is_predefined_dialog_wndproc(value)) value = win->dlgproc;
            const bool begins_guest_painting = win->wndproc == 0 && value != 0;
            // Track the original (pre-subclass) wndproc so CallWindowProc can
            // chain to the real base proc when the window is subclassed
            // twice without a restore. Native controls start at wndproc==0;
            // remember the sentinel so CallWindowProc(old, LB_ADDSTRING, …)
            // still fills the Cocoa list.
            {
                std::lock_guard<std::mutex> procs(m_wndproc_mutex);
                if (m_original_wndproc.find(hwnd) == m_original_wndproc.end() &&
                    value != previous) {
                    m_original_wndproc[hwnd] = previous;
                }
            }
            win->wndproc = value;
            // The window's charset follows the function that installed the
            // procedure (measured: iswindowunicode_after_a_subclass = 0,
            // iswindowunicode_after_w_subclass = 1).
            win->unicode = !ansi;
            if (begins_guest_painting && win->visible && m_paint_mgr) {
                m_paint_mgr->invalidate_rect(static_cast<u64>(hwnd), nullptr, true);
            }
            break;
        }
        case kGwlHInstance:
            previous = win->hinstance;
            win->hinstance = value;
            break;
        case kGwlHwndParent: {
            const auto target = static_cast<windowing::HWND>(value);
            if ((win->style & windowing::WS::CHILD) != 0 && !top_level_window(*win)) {
                // A child is re-parented and the old parent returned (measured,
                // hwndparent_child_set_returns_parent / child_getparent_is_o2).
                windowing::HWND old_parent = windowing::NULL_HWND;
                previous = win->parent;
                if (!apply_set_parent(hwnd, target == windowing::NULL_HWND
                                                ? windowing::HWND_DESKTOP
                                                : target,
                                      old_parent)) {
                    set_last_error(error_codes::ERROR_INVALID_PARAMETER);
                    m.set_return(0u);
                    return;
                }
                break;
            }
            // A top-level window's owner. Measured (s1win_style_probe):
            // itself or a non-window is ERROR_INVALID_PARAMETER; NULL clears
            // the owner and reports ERROR_INVALID_WINDOW_HANDLE; any window
            // (even a child) becomes the owner as given.
            if (target == hwnd ||
                (target != windowing::NULL_HWND && !m_hwnd_mgr.is_valid(target) &&
                 !ipc::hwnd_registry_is_window(static_cast<u32>(target)))) {
                set_last_error(error_codes::ERROR_INVALID_PARAMETER);
                m.set_return(0u);
                return;
            }
            previous = win->owner;
            win->owner = target;
            if (target == windowing::NULL_HWND) {
                set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
            }
            break;
        }
        case kGwlId:
            if (top_level_window(*win)) {
                // A top-level window's identifier is its menu: the value must
                // be a menu or NULL (measured, swl_id_popup:
                // ERROR_INVALID_MENU_HANDLE; id_toplevel_valid_menu attaches it).
                if (value != 0 && !is_menu_handle(static_cast<u32>(value))) {
                    set_last_error(error_codes::ERROR_INVALID_MENU_HANDLE);
                    m.set_return(0u);
                    return;
                }
                previous = window_menu(hwnd);
                (void)set_window_menu(hwnd, static_cast<u32>(value));
            } else {
                previous = win->ctrl_id;
                win->ctrl_id = static_cast<u32>(value);
            }
            break;
        default: break;
        }
    }
    if (size == 4) previous &= 0xFFFFFFFFull;
    VITREO_TRACE("[user32_ext] SetWindowLong%s%c(hwnd=0x%x, %d, 0x%llx) -> prev 0x%llx\n",
                 ptr_api ? "Ptr" : "", ansi ? 'A' : 'W', hwnd, index,
                 static_cast<unsigned long long>(value),
                 static_cast<unsigned long long>(previous));
    m.set_return(previous);
}

void User32ExtManager::impl_GetWindowLongW(Marshaler& m) { window_long_get(m, false, false); }
void User32ExtManager::impl_GetWindowLongPtrW(Marshaler& m) { window_long_get(m, true, false); }
void User32ExtManager::impl_SetWindowLongW(Marshaler& m) { window_long_set(m, false, false); }
void User32ExtManager::impl_SetWindowLongPtrW(Marshaler& m) { window_long_set(m, true, false); }

} // namespace vitreo::winapi::user32
