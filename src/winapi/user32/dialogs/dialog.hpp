// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file dialog.hpp
/// @brief Dialog box management: CreateDialogParamW, EndDialog, GetDlgItem
///
/// Implements the Win32 dialog box APIs. Dialogs use the built-in "#32770"
/// window class and are backed by the existing HWND and host-control
/// infrastructure.

#include <vitreo/common.hpp>
#include <optional>
#include <unordered_map>
#include <vector>
#include <utility>
#include "winapi/core/thunk_registry.hpp"
#include "windowing/contracts/control_host.hpp"
#include "windowing/model/hwnd_manager.hpp"
#include "windowing/messages/message_queue.hpp"
#include "windowing/messages/message_types.hpp"
#include "windowing/resources/dialog_template.hpp"
#include "winapi/user32/classes/window_class.hpp"
#include <functional>
#include "winapi/fwd.hpp"

namespace vitreo { class GuestMemory; }
namespace vitreo::winapi::inline user32 {

/// Set by the ANSI entry points (DialogBoxParamA / CreateDialogParamA) while
/// they run: a template NAME (not MAKEINTRESOURCE) is then an ANSI string.
inline thread_local bool t_template_name_ansi = false;

/// Set by every ANSI dialog-creating entry point (CreateDialogParamA,
/// DialogBoxParamA, CreateDialogIndirectParamA, DialogBoxIndirectParamA)
/// while it runs: a #32770 dialog it creates is an ANSI window
/// (dialog_private_class_probe unicode_predef_a: is_unicode=0).
inline thread_local bool t_dialog_api_ansi = false;

class User32ExtManager;
class PaintingManager;
class MessageLoopManager;

/// Callback for dispatching messages to a DLGPROC via the interpreter.
/// Args: hwnd, message, wParam, lParam, dlgproc_addr
/// Returns: INT_PTR (BOOL) from the DLGPROC
using DlgProcCallback = std::function<u64(windowing::HWND, u32, u64, u64, u64)>;
using DialogCreationHook =
    std::function<bool(windowing::HWND, u32)>;

/// Manages dialog creation, child control tracking, and dialog lifecycle.
///
/// Each dialog created via CreateDialogParamW receives a real HWND from the
    /// HwndManager and platform-neutral host-control services.
/// Template children are tracked so GetDlgItem returns real handles, or NULL
/// when the control id is absent (MS Learn contract).
class DialogManager {
public:
    [[nodiscard]] windowing::HwndManager& hwnd_mgr() noexcept { return m_hwnd_mgr; }
    /// WM_INITDIALOG message constant
    static constexpr u32 WM_INITDIALOG = 0x0110;

    /// Default dialog dimensions (matches typical installer)
    static constexpr i32 DEFAULT_DLG_WIDTH  = 500;
    static constexpr i32 DEFAULT_DLG_HEIGHT = 380;
    static constexpr i32 DEFAULT_DLG_X      = 200;
    static constexpr i32 DEFAULT_DLG_Y      = 150;

    DialogManager(windowing::HwndManager& hwnd_mgr,
                  WindowClassManager& class_mgr,
                  windowing::ControlHost& control_host,
                  windowing::MessageQueue& queue,
                  GuestMemory& memory);

    /// Set PE resource directory info (called after PE load)
    void set_resource_info(GuestAddr image_base, u32 rsrc_rva, u32 rsrc_size);

    /// Set the DLGPROC callback (for interpreter integration).
    /// This is called to dispatch messages to the guest dialog procedure.
    void set_dlgproc_callback(DlgProcCallback callback);

    /// Set the USER32 creation-hook dispatcher. It is invoked after the HWND
    /// exists but before child creation and WM_INITDIALOG, matching the
    /// HCBT_CREATEWND ordering used by frameworks such as MFC.
    void set_creation_hook(DialogCreationHook callback) {
        m_creation_hook = std::move(callback);
    }

    /// Set a predicate that the modal pump consults each iteration. If the
    /// predicate returns true, the modal dialog is ended with success. This
    /// is used to terminate modal loops when the guest has queued a chain-
    /// load via ShellExecute/CreateProcess: in our serialized chain-load
    /// model the current guest cannot continue running concurrently with
    /// the chained executable, so any active modal pump must release.
    void set_modal_exit_predicate(std::function<bool()> predicate);

    /// Let the modal DialogBox pump synthesize WM_TIMER the same way
    /// GetMessage does. Without this, SetTimer from WM_INITDIALOG never
    /// fires while the modal loop is running.
    void set_user32_ext_manager(User32ExtManager* mgr) { m_user32_ext_mgr = mgr; }
    /// The modal pump retrieves like GetMessage: after posted and input
    /// messages, WM_PAINT for a window of the thread with an update region,
    /// then WM_TIMER (Learn GetMessage remarks). A dialog that invalidates
    /// itself and paints in WM_PAINT stays unpainted without this.
    void set_painting_manager(PaintingManager* mgr) { m_paint_mgr = mgr; }
    /// Presents GDI drawing after paint and mouse messages, as
    /// DispatchMessage does.
    void set_gdi_manager(GdiManager* mgr) { m_gdi_mgr = mgr; }
    /// SendMessage, for the WM_SETFONT a DS_SETFONT dialog sends each control
    /// as it creates it (Learn "About Dialog Boxes": "the system sends a
    /// WM_SETFONT message to the dialog box procedure and to each control").
    void set_send_message(std::function<u64(windowing::HWND, u32, u64, u64)> send) {
        m_send_message = std::move(send);
    }
    /// Calls a guest function (an export's thunk address, its arguments,
    /// 64-bit). SetWindowText uses it to send WM_SETTEXT through the
    /// SendMessageW/A export (Learn SetWindowText: "If the target window is
    /// owned by the current process, SetWindowText causes a WM_SETTEXT
    /// message to be sent to the specified window or control").
    using GuestCall = std::function<u64(GuestAddr, const u64*, usize, bool)>;
    void set_guest_call(GuestCall call, ThunkRegistry* thunks) {
        m_guest_call = std::move(call);
        m_thunks = thunks;
    }
    /// The window-text message Set/GetWindowText(Length)W/A send to a window
    /// of this process (Learn: WM_SETTEXT / WM_GETTEXT / WM_GETTEXTLENGTH)
    /// through SendMessageW/A. std::nullopt when @p hwnd is not this
    /// process's window or no guest call is wired; otherwise the LRESULT.
    std::optional<u64> send_text_message(windowing::HWND hwnd, u32 msg, u64 wparam, u64 lparam, bool ansi,
                                         bool is_64bit);

    /// No copy / move (contains references)
    DialogManager(const DialogManager&) = delete;
    DialogManager& operator=(const DialogManager&) = delete;

    /// Create a modeless dialog box.
    /// @param hinstance    Module handle (HMODULE/HINSTANCE) used for resource lookup
    /// @param template_id  Resource ID or name (dialog template -- skipped)
    /// @param parent       Parent window HWND
    /// @param dlgproc      Guest address of dialog procedure
    /// @param init_param   LPARAM passed to WM_INITDIALOG
    /// @param post_init    Unused; WM_INITDIALOG is always sent synchronously
    ///                     before the first display (Learn CreateDialogParamW).
    /// @param modal        DialogBoxParamW: show after WM_INITDIALOG even
    ///                     when the template omits WS_VISIBLE.
    /// @return HWND of the created dialog, or NULL_HWND on failure
    windowing::HWND create_dialog(u64 hinstance, u64 template_id,
                                  windowing::HWND parent,
                                  u64 dlgproc, u64 init_param,
                                  bool post_init = false,
                                  bool require_template = false,
                                  bool modal = false);

    /// Run a modal dialog box (DialogBoxParamW).
    /// Creates the dialog, runs a modal message loop dispatching to dlgproc,
    /// and returns when EndDialog is called.
    /// @return The result value passed to EndDialog, or -1 on failure
    /// @param marshaler The DialogBox caller's: the modal loop runs the native
    ///        controls' pending work (list view rows) as GetMessage does.
    i64 dialog_box(u64 hinstance, u64 template_id,
                   windowing::HWND parent,
                   u64 dlgproc, u64 init_param,
                   bool require_template = false,
                   Marshaler* marshaler = nullptr);

    /// End a modal dialog.
    /// @param dlg     Dialog HWND
    /// @param result  Value to return from DialogBox
    /// @return TRUE on success
    bool end_dialog(windowing::HWND dlg, i64 result);

    /// Get a child control by ID (MS Learn: NULL if the control does not exist).
    /// @param dlg        Dialog HWND
    /// @param control_id Control identifier
    /// @return Child HWND, or NULL_HWND if the dialog/control is invalid
    windowing::HWND get_dlg_item(windowing::HWND dlg, u32 control_id);

    /// Set the text of a dialog control.
    /// @param dlg        Dialog HWND
    /// @param control_id Control identifier
    /// @param text       New text to set
    /// @return true on success
    bool set_dlg_item_text(windowing::HWND dlg, u32 control_id, const std::wstring& text);

    /// Set the text of a window/control.
    /// @param hwnd Window/control handle
    /// @param text New text to set
    /// @return true on success
    bool set_window_text(windowing::HWND hwnd, const std::wstring& text);

    /// Get the text of a dialog control.
    /// @param dlg        Dialog HWND
    /// @param control_id Control identifier
    /// @param max_count  Max characters to retrieve
    /// @return The control text as wstring (empty if not found)
    std::wstring get_dlg_item_text(windowing::HWND dlg, u32 control_id, u32 max_count);

    /// Get the text of a window/control.
    /// @param hwnd Window/control handle
    /// @return The text as wstring (empty if not found)
    std::wstring get_window_text(windowing::HWND hwnd);

    /// True for a window of this process or a published peer window.
    [[nodiscard]] bool is_window(windowing::HWND hwnd) const;

    // ---- Dialog box keyboard interface (dialog_keyboard.cpp) ----------------
    // Learn "Dialog Box Keyboard Interface", IsDialogMessage, GetNextDlgTabItem,
    // GetNextDlgGroupItem, WM_NEXTDLGCTL; undocumented ordering measured by
    // tools/oracle_probe/dialog_keyboard_probe.c.

    /// TranslateMessage / DispatchMessage for IsDialogMessage's own
    /// translating and dispatching.
    void set_message_loop_manager(MessageLoopManager* mgr) { m_msgloop_mgr = mgr; }
    /// Process bitness (the guest MSG layout WM_GETDLGCODE's lParam points at).
    void set_guest_64bit(bool is_64bit) { m_guest_64bit = is_64bit; }

    /// GetNextDlgTabItem: 0 with ERROR_INVALID_WINDOW_HANDLE for a bad dialog.
    [[nodiscard]] windowing::HWND next_tab_item(windowing::HWND dlg, windowing::HWND ctl,
                                                bool previous);
    /// GetNextDlgGroupItem: 0 with ERROR_INVALID_WINDOW_HANDLE for a bad dialog.
    [[nodiscard]] windowing::HWND next_group_item(windowing::HWND dlg, windowing::HWND ctl,
                                                  bool previous);
    /// IsDialogMessage. @p guest_msg is the guest MSG the message was read
    /// from (WM_GETDLGCODE's lParam); @p ansi selects IsDialogMessageA.
    bool is_dialog_message(windowing::HWND dlg, const windowing::MSG& msg,
                           GuestAddr guest_msg, bool ansi, bool call_filter = true);
    /// The modal loop's IsDialogMessage for a keyboard message of @p dlg or
    /// one of its controls (the loop already ran WH_MSGFILTER); false when
    /// the message is not one.
    bool modal_keyboard_message(windowing::HWND dlg, const windowing::MSG& msg);
    /// The dialog manager's focus change: EM_SETSEL(0, MAXLONG) for a
    /// DLGC_HASSETSEL control, SetFocus, then the default push button follows.
    void dlg_set_focus(windowing::HWND dlg, windowing::HWND ctl);
    /// DefDlgProc WM_NEXTDLGCTL.
    u64 next_dlg_ctl(windowing::HWND dlg, u64 wParam, u64 lParam);
    /// DefDlgProc WM_SETFOCUS with no saved control: the first tab stop
    /// (GetNextDlgTabItem(dlg, NULL, FALSE)); a dialog without controls
    /// keeps the focus itself.
    void focus_first_control(windowing::HWND dlg);
    /// DefDlgProc WM_SETFOCUS after the saved control was restored: a
    /// dialog that still holds the focus itself gives it to its first control.
    void focus_dialog_on_setfocus(windowing::HWND dlg);
    /// The control WM_INITDIALOG names in wParam (measured: the first tab
    /// item of a top-level dialog, NULL for a WS_CHILD dialog).
    [[nodiscard]] windowing::HWND initial_focus_control(windowing::HWND dlg);

private:
    windowing::HwndManager& m_hwnd_mgr;
    WindowClassManager&      m_class_mgr;
    windowing::ControlHost&  m_control_host;
    windowing::MessageQueue& m_queue;
    GuestMemory&             m_memory;

    /// DLGPROC callback for interpreter integration
    DlgProcCallback m_dlgproc_callback;
    DialogCreationHook m_creation_hook;

    /// Predicate consulted by the modal pump to decide whether an external
    /// signal (e.g. queued chain-load) should terminate the loop.
    std::function<bool()> m_modal_exit_predicate;

    /// Optional: synthesize WM_TIMER when the modal queue is empty.
    User32ExtManager* m_user32_ext_mgr = nullptr;
    PaintingManager* m_paint_mgr = nullptr;
    GdiManager* m_gdi_mgr = nullptr;
    std::function<u64(windowing::HWND, u32, u64, u64)> m_send_message;
    GuestCall m_guest_call;
    ThunkRegistry* m_thunks = nullptr;

    /// PE resource directory info
    GuestAddr m_image_base = 0;
    u32       m_rsrc_rva   = 0;
    u32       m_rsrc_size  = 0;

    /// Dialogs EndDialog has ended, with the result their DialogBox returns
    /// (a later EndDialog replaces it). Each modal loop watches only its own
    /// dialog: EndDialog on an outer dialog from inside a nested DialogBox
    /// leaves the nested loop running (enddialog_nested_probe).
    std::unordered_map<windowing::HWND, i64> m_ended_dialogs;
    /// The owner each running DialogBox disabled, re-enabled by EndDialog.
    struct DisabledOwner { windowing::HWND owner; u64 wndproc; };
    std::unordered_map<windowing::HWND, DisabledOwner> m_disabled_owners;
    [[nodiscard]] bool dialog_ended(windowing::HWND dlg) const {
        return m_ended_dialogs.count(dlg) != 0;
    }
    void enable_disabled_owner(windowing::HWND dlg);

    /// Current modal dialog HWND (set by dialog_box, used as fallback for unknown HWNDs)
    windowing::HWND m_current_modal_hwnd = windowing::NULL_HWND;
    /// Dialog base units (MapDialogRect) of each dialog, from its template
    /// font.
    std::unordered_map<windowing::HWND, std::pair<i32, i32>> m_dialog_base_units;

public:
    /// MapDialogRect's base units for @p dlg; false if it is not a dialog.
    [[nodiscard]] bool dialog_base_units(windowing::HWND dlg, i32& base_x, i32& base_y) const {
        auto it = m_dialog_base_units.find(dlg);
        if (it == m_dialog_base_units.end()) return false;
        base_x = it->second.first;
        base_y = it->second.second;
        return true;
    }

private:

    /// Alias mapping: unknown guest HWND → our real HWND
    /// Populated when guest uses an unrecognized HWND that we can map to a known dialog.
    std::unordered_map<windowing::HWND, windowing::HWND> m_hwnd_aliases;

    /// Tracks the current inner page dialog per panel HWND so we can
    /// hide/destroy the previous page when a new one is created.

    /// Ensure the dialog class "#32770" is registered.
    void ensure_dialog_class();
    bool m_dialog_class_registered = false;

    /// Create child control HWNDs from a parsed dialog template.
    /// @p rsrc_* select the module whose RT_BITMAP / RT_GROUP_ICON are used
    /// for SS_BITMAP / SS_ICON title ordinals (dialog hInstance, not always
    /// the process image).
    /// The font a dialog creates from its template header and the base
    /// units (MapDialogRect) that font gives (dialog_font_probe).
    struct TemplateFont {
        u64 hfont = 0;    ///< 0 without DS_SETFONT / DS_SHELLFONT
        i32 base_x = 8;   ///< GetDialogBaseUnits without a template font
        i32 base_y = 16;
    };
    [[nodiscard]] TemplateFont create_template_font(const windowing::DialogTemplate& tmpl);

    void create_controls_from_template(
        windowing::HWND dlg_hwnd,
        const windowing::DialogTemplate& tmpl,
        const TemplateFont& font,
        GuestAddr rsrc_image_base,
        u32 rsrc_rva,
        u32 rsrc_size);

    /// create_dialog steps (create_dialog.cpp).
    struct DialogResourceDir {
        GuestAddr image_base;
        u32 rva;
        u32 size;
    };
    void resolve_dialog_parent(windowing::HWND& parent);
    DialogResourceDir resolve_dialog_resource_dir(u64 hinstance);
    /// False when create_dialog must fail (last error already set).
    bool load_dialog_template(u64 template_id, bool require_template,
                              const DialogResourceDir& dir,
                              windowing::DialogTemplate& tmpl,
                              bool& have_template);
    void init_dialog_window_data(windowing::WindowData& data,
                                 const windowing::DialogTemplate& tmpl,
                                 const TemplateFont& font,
                                 bool have_template, windowing::HWND parent,
                                 u64 hinstance, u64 dlgproc,
                                 bool& style_is_child, bool& template_visible);
    void place_dialog_window(windowing::WindowData& data,
                             const windowing::DialogTemplate& tmpl,
                             bool have_template, bool style_is_child,
                             windowing::HWND parent);
    /// The template's window class (the DIALOG CLASS statement), else
    /// #32770. Null, with the last error set, when the dialog cannot be
    /// created with it.
    const WindowClassData* resolve_dialog_class(const windowing::DialogTemplate& tmpl,
                                                bool have_template, u64 hinstance);
    void apply_dialog_class(windowing::WindowData& data, const WindowClassData& cls);
    void show_created_dialog(windowing::HWND hwnd, bool modal, bool template_visible);
    /// UpdateWindow on a dialog just shown and then on its controls.
    void update_dialog_now(windowing::HWND hwnd);

    /// dialog_box steps (dialog_box_modal_dialog_dialogboxparamw.cpp).
    enum class ModalStep { Proceed, Continue, Break };
    bool disable_modal_owner(windowing::HWND dlg_hwnd, windowing::HWND parent);
    ModalStep modal_fetch_message(windowing::HWND dlg_hwnd, u32 modal_thread_id,
                                  windowing::MSG& msg);
    ModalStep modal_filter_message(windowing::HWND dlg_hwnd, u32 modal_thread_id,
                                   windowing::MSG& msg);
    ModalStep modal_resolve_dispatch(const windowing::MSG& msg,
                                     windowing::HWND& dispatch_hwnd, u64& proc);
    void modal_invoke_dlgproc(windowing::HWND dlg_hwnd, const windowing::MSG& msg,
                              windowing::HWND dispatch_hwnd, u64 proc);
    void modal_present_after_dispatch(const windowing::MSG& msg);
    void destroy_modal_dialog_tree(windowing::HWND hwnd);

    MessageLoopManager* m_msgloop_mgr = nullptr;
    bool m_guest_64bit = true;
    /// Keyboard-interface helpers (dialog_keyboard.cpp).
    struct NavItem { windowing::HWND hwnd; };
    void flatten_controls(windowing::HWND parent, std::vector<windowing::HWND>& out) const;
    [[nodiscard]] bool is_descendant(windowing::HWND dlg, windowing::HWND hwnd) const;
    [[nodiscard]] u32 dlg_code(windowing::HWND ctl, u64 vk, GuestAddr guest_msg);
    [[nodiscard]] windowing::HWND direct_dlg_item(windowing::HWND dlg, u32 id) const;
    void update_default_button(windowing::HWND dlg, windowing::HWND new_focus);
    void dispatch_from_dialog(const windowing::MSG& msg, bool ansi);
    bool handle_mnemonic(windowing::HWND dlg, windowing::HWND from, u32 ch);
    void click_auto_radio(windowing::HWND dlg, windowing::HWND radio);
    void clear_ui_cue(windowing::HWND dlg, u32 flag);
    u64 send(windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam) {
        return m_send_message ? m_send_message(hwnd, msg, wParam, lParam) : 0;
    }

    /// Map of (dialog_hwnd, control_id) → child_hwnd for synthetic controls
    struct DlgItemKey {
        windowing::HWND dlg;
        u32 control_id;
        bool operator==(const DlgItemKey& o) const {
            return dlg == o.dlg && control_id == o.control_id;
        }
    };
    struct DlgItemHash {
        usize operator()(const DlgItemKey& k) const {
            return std::hash<u64>{}((static_cast<u64>(k.dlg) << 32) | k.control_id);
        }
    };
    std::unordered_map<DlgItemKey, windowing::HWND, DlgItemHash> m_dlg_items;
};

// =============================================================================
// Export Table Factory
// =============================================================================

/// Build DllExports for dialog APIs (CreateDialogParamW, EndDialog, GetDlgItem).
[[nodiscard]] DllExports create_dialog_thunks(DialogManager& mgr);
/// IsDialogMessage / IsDialogMessageA / IsDialogMessageW (dialog_keyboard.cpp).
void append_dialog_keyboard_exports(DllExports& exports, DialogManager& mgr);

} // namespace vitreo::winapi::user32
