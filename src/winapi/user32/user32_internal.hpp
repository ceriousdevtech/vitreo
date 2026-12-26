#pragma once
/// @file user32_internal.hpp
/// @brief Shared surface between user32_ext.cpp and user32_ext_registration.cpp.
///
/// Private to user32's extended surface. Everything here was file-local to
/// user32_ext.cpp before its export table was split out; this header exists so
/// the two halves can still see each other, not to publish them.
///
/// Seven helpers appear out of the roughly sixty that were file-local, because
/// only seven are reached from inside a registration lambda. Those lambdas carry
/// real work rather than forwarding to a manager method -- resource loading,
/// coordinate mapping, and key translation done inline at the registration site.

#include "capsule/vfs/vfs.hpp"
#include "windowing/model/hwnd_manager.hpp"

#include <vitreo/common.hpp>
#include <vitreo/result.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo {
class GuestMemory;
}

namespace vitreo::winapi::inline user32 {

/// The DDEML client exports (desktop/dde.cpp). @p global_local supplies the
/// guest memory behind DDE data objects; it is read at call time because the
/// user32 manager is wired after its exports are registered.
void add_dde_exports(DllExports& exports, GlobalLocalManager* const& global_local);

/// Expand a client rectangle in guest memory to the window rectangle implied by
/// `style`. Backs AdjustWindowRect / AdjustWindowRectEx.
[[nodiscard]] bool adjust_window_rect(GuestMemory& memory, GuestAddr rp, u32 style,
                                      bool has_menu, u32 ex_style);

/// Windows registered with AddClipboardFormatListener (WM_CLIPBOARDUPDATE).
[[nodiscard]] std::vector<u32> clipboard_listener_snapshot();

/// MapVirtualKey: translate between virtual-key codes, scan codes, and chars.
[[nodiscard]] u32 map_virtual_key(u32 uCode, u32 uMapType) noexcept;

/// ToUnicodeEx's translation (US layout, kbd_layout.hpp) into @p out (up to
/// @p capacity units); returns ToUnicodeEx's value. Shared with
/// TranslateMessage, which Windows implements on top of it.
[[nodiscard]] i32 to_unicode_us(u32 vk, u32 scan_code, const u8* key_state,
                                u16* out, i32 capacity, u32 flags) noexcept;

/// Widen a W string from Marshaler::read_wide_string (UTF-8) to window text,
/// one code point per wchar_t. *A input goes through ansi_text::text_from_acp.
[[nodiscard]] std::wstring utf8_to_wstring(const std::string& s);
/// Inverse of `utf8_to_wstring`. DEFINED IN dialogs/dialog_helpers.cpp, which
/// already had the only real implementation; declared here so callers outside
/// the dialog code do not each re-derive one. There were four copies of this
/// function in user32 before this declaration existed.
///
/// Stays in root vitreo::winapi: shell32 (shell_paths_internal.hpp) declares
/// and calls this same function.
} // namespace vitreo::winapi::user32
namespace vitreo::winapi {
[[nodiscard]] std::string wstring_to_utf8(const std::wstring& s);
} // namespace vitreo::winapi
namespace vitreo::winapi::inline user32 {

/// Read an entire capsule file into memory.
[[nodiscard]] Result<std::vector<u8>, capsule::VfsError> read_all_bytes(
    capsule::Vfs& vfs,
    std::string_view win_path);

/// Where a mapped module's .rsrc directory lives.
struct ResourceDirInfo {
    GuestAddr image_base = 0;
    u32 rsrc_rva = 0;
    u32 rsrc_size = 0;
};

/// Locate the resource directory of a module already mapped into guest memory.
[[nodiscard]] std::optional<ResourceDirInfo> try_get_resource_dir_from_module(
    const GuestMemory& memory,
    GuestAddr module_base);

/// Wrap an RT_BITMAP DIB in a BITMAPFILEHEADER so it forms a complete BMP file.
/// RT_BITMAP resources omit the file header; NSImage requires it.
[[nodiscard]] std::vector<u8> dib_to_bmp_file(const u8* dib, u32 dib_size);

/// Screen position of a window's client-area top-left.
[[nodiscard]] windowing::Point client_origin_to_desktop(
    windowing::HwndManager& mgr,
    windowing::HWND hwnd);

/// VITREO_ENABLE_DIAG_LOGS gating. Defined in user32_ext.cpp.
[[nodiscard]] bool diag_logs_enabled() noexcept;

/// Fallback identity for the Cocoa-backed native-control wndproc, used only
/// until the real thunk address is known. It is not callable -- a guest that
/// subclasses a control calls the value it gets back, so prefer
/// native_control_wndproc_address(), which returns a real thunk once user32
/// has been registered.
constexpr u64 kNativeControlWndProc = 0x7000FF10ull;

/// Record the callable thunk that implements the native-control wndproc.
void set_native_control_wndproc_address(u64 address) noexcept;

/// The address handed to guests for GWL_WNDPROC on a native control. A real,
/// callable thunk once registered; kNativeControlWndProc before that.
[[nodiscard]] u64 native_control_wndproc_address() noexcept;

/// A window class a host-implemented DLL registers whose windows are native
/// controls, with that DLL's exported procedure as the class procedure
/// (Msftedit.dll's RICHEDIT50W -> RichEditWndProc). CreateWindowEx keeps the
/// native-control path for it, and GWLP_WNDPROC reports @p proc.
void set_module_native_class(std::wstring_view class_name, u64 proc);
/// Remove the record set_module_native_class() made (the DLL unloaded).
void clear_module_native_class(std::wstring_view class_name);
/// True when @p proc is a procedure set_module_native_class() recorded.
[[nodiscard]] bool is_module_native_class_proc(u64 proc) noexcept;
/// The control classes whose class procedure user32 owns entirely -- it
/// paints them in GDI and takes their input as WM_* messages (control_tab,
/// control_treeview, control_richedit, ...): every message must reach the
/// class procedure, as DispatchMessage does on Windows.
[[nodiscard]] bool is_self_drawn_control_class(std::wstring_view class_name) noexcept;
/// The (lowercase) class set_module_native_class() recorded for @p proc;
/// empty when none.
[[nodiscard]] std::wstring module_native_class_name(u64 proc);

/// The predefined dialog window procedure (user32!DefDlgProcW / DefDlgProcA
/// thunks). Learn "Dialog Box Programming Considerations": a dialog's window
/// procedure is the system's dialog procedure, which calls the DLGPROC in
/// DWLP_DLGPROC; a subclasser that saves GWLP_WNDPROC and chains to it with
/// CallWindowProc must therefore reach DWLP_DLGPROC's current value, not the
/// DLGPROC the dialog was created with.
void set_predefined_dialog_wndproc_address(bool ansi, u64 address) noexcept;
/// The address the guest sees for DefDlgProcW/A (GetProcAddress and import
/// binding hand out the synthetic user32 image's export, not the thunk).
/// Asked once, on first use, after the process's modules are set up.
void set_predefined_dialog_wndproc_resolver(u64 (*resolve)(bool ansi)) noexcept;
/// The guest-visible DefDlgProc address; the registered thunk when no
/// resolver answers; 0 until registered (isolated unit tests).
[[nodiscard]] u64 predefined_dialog_wndproc_address(bool ansi) noexcept;
/// True when @p proc is either registered predefined dialog procedure.
[[nodiscard]] bool is_predefined_dialog_wndproc(u64 proc) noexcept;
/// GWLP_WNDPROC as a guest sees it: a dialog still on the predefined dialog
/// procedure (internally wndproc == dlgproc) reports DefDlgProc.
[[nodiscard]] u64 reported_wndproc(const windowing::WindowData& win) noexcept;

[[nodiscard]] bool is_native_host_control(const windowing::WindowData& win) noexcept;
[[nodiscard]] u64 effective_wndproc(const windowing::WindowData& win) noexcept;
[[nodiscard]] bool is_native_control_wndproc(u64 proc) noexcept;

/// Parse an unsigned env override, or return fallback.
[[nodiscard]] u64 user32_env_u64_or(const char* name, u64 fallback);

/// IsChar* predicates (char_apis.cpp): which GetStringTypeW CT_CTYPE1 bits
/// make the character qualify. Alphanumeric is either C1_ALPHA or C1_DIGIT.
inline constexpr u16 kIsCharAlpha = 0x0100;                 // C1_ALPHA
inline constexpr u16 kIsCharAlphaNumeric = 0x0100 | 0x0004; // C1_ALPHA|C1_DIGIT
inline constexpr u16 kIsCharUpper = 0x0001;                 // C1_UPPER
inline constexpr u16 kIsCharLower = 0x0002;                 // C1_LOWER
/// 1 when the low WCHAR of @p arg has any of @p c1_mask, else 0.
[[nodiscard]] u32 user32_char_class_w(u64 arg, u16 c1_mask) noexcept;
/// The A form: the low byte converted through CP_ACP first.
[[nodiscard]] u32 user32_char_class_a(u64 arg, u16 c1_mask) noexcept;

} // namespace vitreo::winapi::user32
