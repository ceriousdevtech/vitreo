// SPDX-License-Identifier: LGPL-2.1-only

/// @file task_dialog.cpp
/// @brief TaskDialog and TaskDialogIndirect (commctrl.h).
///
/// comctl32.lib imports TaskDialogIndirect by ordinal 345, so an application
/// that links it delay-loads comctl32 and resolves that ordinal. With the
/// export absent the delay-load helper failed. Callers answer a failed
/// delay load with an immediate int3 (STATUS_BREAKPOINT) the first time
/// they try to raise a dialog.

#include "winapi/ui/comctl32/comctl32.hpp"
#include "winapi/user32/resources/resources.hpp"
#include "winapi/core/marshaler.hpp"
#include "windowing/model/window_types.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <vector>

namespace vitreo::winapi::inline comctl32 {

namespace {

// TASKDIALOG_COMMON_BUTTON_FLAGS (commctrl.h)
constexpr u32 TDCBF_OK_BUTTON     = 0x0001;
constexpr u32 TDCBF_YES_BUTTON    = 0x0002;
constexpr u32 TDCBF_NO_BUTTON     = 0x0004;
constexpr u32 TDCBF_CANCEL_BUTTON = 0x0008;
constexpr u32 TDCBF_RETRY_BUTTON  = 0x0010;
constexpr u32 TDCBF_CLOSE_BUTTON  = 0x0020;

// Dialog button ids (winuser.h); TaskDialog reports these for common buttons.
constexpr int IDOK = 1, IDCANCEL = 2, IDRETRY = 4, IDYES = 6, IDNO = 7,
              IDCLOSE = 8;

// TASKDIALOG_FLAGS
constexpr u32 TDF_USE_HICON_MAIN = 0x0002;
constexpr u32 TDF_VERIFICATION_FLAG_CHECKED = 0x0100;
constexpr u32 TDF_ALLOW_DIALOG_CANCELLATION = 0x0008;
constexpr u32 TDF_SHOW_PROGRESS_BAR = 0x0200;
constexpr u32 TDF_SHOW_MARQUEE_PROGRESS_BAR = 0x0400;
constexpr u32 TDF_CALLBACK_TIMER = 0x0800;
constexpr u32 TDF_POSITION_RELATIVE_TO_WINDOW = 0x1000;
constexpr u32 TDF_CAN_BE_MINIMIZED = 0x8000;
constexpr u32 TDF_SIZE_TO_CONTENT = 0x01000000;

// TD_* pseudo-icons are MAKEINTRESOURCE values in the low 16 bits.
constexpr u32 TD_WARNING_ICON = 0xFFFF;         // MAKEINTRESOURCEW(-1)
constexpr u32 TD_ERROR_ICON   = 0xFFFE;         // MAKEINTRESOURCEW(-2)

constexpr u32 S_OK_HR         = 0x00000000;
constexpr u32 E_INVALIDARG_HR = 0x80070057;
constexpr u32 E_NOTIMPL_HR = 0x80004001;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000e;
constexpr u32 E_FAIL_HR = 0x80004005;

/// A guest string that may instead be a MAKEINTRESOURCE ordinal. Task dialog
/// text fields accept either; Vitreo has no message-table lookup, so an
/// ordinal contributes no text rather than being read as a wild pointer.
std::string read_text(Marshaler& m, GuestAddr ptr) {
    if (ptr == 0 || ptr < 0x10000) return {};
    auto text = m.read_wide_string(ptr);
    return text.is_ok() ? text.value() : std::string{};
}

/// Fixed offsets of TASKDIALOGCONFIG, which commctrl.h declares inside
/// pshpack1.h -- every field is byte-packed, so nothing is aligned and the
/// layout differs from what a natural-alignment struct would give.
struct ConfigLayout {
    GuestAddr flags, common_buttons, window_title, main_icon, main_instruction,
        content, button_count, buttons, default_button, radio_count,
        radio_buttons, default_radio, verification_text, expanded_text,
        footer_icon, footer, callback, callback_data, width, size;
};

ConfigLayout layout_for(bool is_64bit) {
    const GuestAddr p = is_64bit ? 8 : 4;   // pointer size
    ConfigLayout l{};
    GuestAddr o = 4;                        // cbSize
    o += p;                                 // hwndParent
    o += p;                                 // hInstance
    l.flags = o;                    o += 4;
    l.common_buttons = o;           o += 4;
    l.window_title = o;             o += p;
    l.main_icon = o;                o += p;
    l.main_instruction = o;         o += p;
    l.content = o;                  o += p;
    l.button_count = o;             o += 4;
    l.buttons = o;                  o += p;
    l.default_button = o;           o += 4;
    l.radio_count = o;              o += 4;
    l.radio_buttons = o;            o += p;
    l.default_radio = o;            o += 4;
    l.verification_text = o;        o += p;
    l.expanded_text = o;             o += 3 * p;
    l.footer_icon = o;               o += p;
    l.footer = o;                    o += p;
    l.callback = o;                  o += p;
    l.callback_data = o;             o += p;
    l.width = o;                     o += 4;
    l.size = o;
    return l;
}

u64 read_pointer(Marshaler& m, GuestAddr at) {
    auto value = m.read_ptr(at);
    return value.is_ok() ? value.value() : 0;
}

u32 read_dword(Marshaler& m, GuestAddr at) {
    auto value = m.read_u32(at);
    return value.is_ok() ? value.value() : 0;
}

/// Append the common buttons the caller asked for, in the order commctrl
/// documents them.
void append_common_buttons(u32 common,
                           std::vector<windowing::TaskDialogButton>& out) {
    if ((common & TDCBF_OK_BUTTON) != 0)     out.push_back({IDOK, "OK"});
    if ((common & TDCBF_YES_BUTTON) != 0)    out.push_back({IDYES, "Yes"});
    if ((common & TDCBF_NO_BUTTON) != 0)     out.push_back({IDNO, "No"});
    if ((common & TDCBF_RETRY_BUTTON) != 0)  out.push_back({IDRETRY, "Retry"});
    if ((common & TDCBF_CANCEL_BUTTON) != 0) out.push_back({IDCANCEL, "Cancel"});
    if ((common & TDCBF_CLOSE_BUTTON) != 0)  out.push_back({IDCLOSE, "Close"});
}

// SDK commctrl.h notifications and dialog messages. The oracle checks the
// packing of TASKDIALOGCONFIG and the callback/message ABI on both guests.
constexpr u32 TDN_CREATED = 0, TDN_BUTTON_CLICKED = 2, TDN_TIMER = 4,
              TDN_DESTROYED = 5, TDN_DIALOG_CONSTRUCTED = 7, TDN_HELP = 9;
constexpr u32 TDM_CLICK_BUTTON = 0x400 + 102, TDM_SET_MARQUEE_PROGRESS_BAR = 0x400 + 103,
              TDM_SET_PROGRESS_BAR_STATE = 0x400 + 104, TDM_SET_PROGRESS_BAR_RANGE = 0x400 + 105,
              TDM_SET_PROGRESS_BAR_POS = 0x400 + 106, TDM_SET_PROGRESS_BAR_MARQUEE = 0x400 + 107,
              TDM_SET_ELEMENT_TEXT = 0x400 + 108, TDM_ENABLE_BUTTON = 0x400 + 111,
              TDM_UPDATE_ELEMENT_TEXT = 0x400 + 114;
constexpr u32 WM_INITDIALOG = 0x0110, WM_COMMAND = 0x0111, WM_TIMER = 0x0113,
              WM_CLOSE = 0x0010, WM_DESTROY = 0x0002, WM_HELP = 0x0053;
constexpr u16 kInstruction = 0x6100, kContent = 0x6101, kFooter = 0x6102,
              kProgress = 0x6103, kMainIcon = 0x6104, kFirstButton = 0x6200;
constexpr u32 kTimer = 0x740d;

using DialogClock = std::chrono::steady_clock;

struct TaskDialogFrame {
    const ComCtl32Manager::GuestCall& call;
    ThunkRegistry& thunks;
    bool x64;
    u32 flags;
    GuestAddr callback;
    u64 callback_data;
    const std::vector<windowing::TaskDialogButton>& buttons;
    TaskDialogFrame* outer = nullptr;
    u32 hwnd = 0;
    bool ending = false;
    bool destroyed = false;
    DialogClock::time_point epoch{};
    u64 main_icon = 0;

    u64 invoke(GuestAddr target, std::initializer_list<u64> args) const {
        return target ? call(target, args.begin(), args.size(), x64) : 0;
    }

    u64 api(const char* dll, const char* name, std::initializer_list<u64> args) const {
        return invoke(thunks.get_thunk_address(dll, name).value_or(0), args);
    }

    u64 user(const char* name, std::initializer_list<u64> args) const {
        return api("user32.dll", name, args);
    }

    u32 notify(u32 msg, u64 wparam = 0, u64 lparam = 0) const {
        return static_cast<u32>(invoke(callback, {hwnd, msg, wparam, lparam, callback_data}));
    }

    void close(u32 id) {
        if (ending || destroyed) return;
        // The callback can synchronously send another message to this HWND.
        if (notify(TDN_BUTTON_CLICKED, id) != 1 && !ending && !destroyed) {
            ending = true;
            (void)user("EndDialog", {hwnd, id});
        }
    }

    void destroy() {
        if (hwnd == 0 || destroyed) return;
        destroyed = true;
        (void)notify(TDN_DESTROYED);
    }

    u64 item(u16 id) const { return user("GetDlgItem", {hwnd, id}); }
};

// The USER32 modal loop dispatches this procedure on the creating thread.
// Each invocation lives on that thread's stack, including nested dialogs.
thread_local TaskDialogFrame* active_task_dialog = nullptr;

struct TaskDialogFrameScope {
    explicit TaskDialogFrameScope(TaskDialogFrame& frame) {
        frame.outer = active_task_dialog;
        active_task_dialog = &frame;
    }
    ~TaskDialogFrameScope() { active_task_dialog = active_task_dialog->outer; }
};

std::u16string read_task_text(Marshaler& m, GuestAddr ptr) {
    std::u16string result;
    if (ptr < 0x10000) return result;
    for (usize i = 0; i < 4096; ++i) {
        const auto unit = m.read_u16(ptr + i * 2);
        if (unit.is_err() || unit.value() == 0) break;
        result.push_back(static_cast<char16_t>(unit.value()));
    }
    return result;
}

// A standard USER32 DLGTEMPLATE gives the callback a real dialog HWND and
// uses the existing owner disabling, focus, timers and modal message pump.
struct TaskTemplate {
    std::vector<u16> words;
    void dword(u32 value) {
        words.push_back(static_cast<u16>(value));
        words.push_back(static_cast<u16>(value >> 16));
    }
    void text(std::u16string_view value) {
        words.insert(words.end(), value.begin(), value.end());
        words.push_back(0);
    }
    void item(u32 style, u16 x, u16 y, u16 w, u16 h, u16 id,
              std::u16string_view class_name, std::u16string_view label) {
        if (words.size() % 2) words.push_back(0);
        dword(0x50000000 | style); // WS_CHILD | WS_VISIBLE
        dword(0);                 // extended style
        words.insert(words.end(), {x, y, w, h, id});
        text(class_name);
        text(label);
        words.push_back(0);       // no creation data
    }
};

u32 hooked_task_dialog(Marshaler& m, GuestAddr config, const ConfigLayout& l,
                       GuestAddr out_button, GuestAddr out_verification,
                       TaskDialogFrame& frame, int default_index) {
    constexpr u32 supported = TDF_USE_HICON_MAIN | TDF_ALLOW_DIALOG_CANCELLATION | TDF_SHOW_PROGRESS_BAR |
        TDF_SHOW_MARQUEE_PROGRESS_BAR | TDF_CALLBACK_TIMER | TDF_POSITION_RELATIVE_TO_WINDOW |
        TDF_CAN_BE_MINIMIZED | TDF_SIZE_TO_CONTENT;
    const u64 main_icon = read_pointer(m, config + l.main_icon);
    const bool use_hicon = (frame.flags & TDF_USE_HICON_MAIN) != 0;
    if ((frame.flags & ~supported) != 0 || read_dword(m, config + l.radio_count) != 0 ||
        read_pointer(m, config + l.expanded_text) != 0 ||
        read_pointer(m, config + l.verification_text) != 0 ||
        (!use_hicon && main_icon != 0) || read_pointer(m, config + l.footer_icon) != 0) {
        static const bool diagnosed = [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED comctl32!TaskDialogIndirect: hooked dialog flags or controls\n");
            return true;
        }();
        (void)diagnosed;
        if (out_button) (void)m.write_u32(out_button, 0);
        return E_NOTIMPL_HR;
    }
    frame.main_icon = use_hicon ? main_icon : 0;
    const GuestAddr parent = read_pointer(m, config + 4);
    const auto text = [&](GuestAddr offset) { return read_task_text(m, read_pointer(m, config + offset)); };
    const u16 width = static_cast<u16>(std::clamp(read_dword(m, config + l.width), 220u, 1200u));
    const bool progress = (frame.flags & (TDF_SHOW_PROGRESS_BAR | TDF_SHOW_MARQUEE_PROGRESS_BAR)) != 0;
    const auto footer = text(l.footer);
    const u16 rows = static_cast<u16>((frame.buttons.size() + 2) / 3);
    const u16 buttons_y = progress ? 91 : 75;
    const u16 footer_y = static_cast<u16>(buttons_y + rows * 19);
    TaskTemplate tpl;
    u32 style = 0x80c800c0; // WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_SETFONT
    if (frame.flags & TDF_CAN_BE_MINIMIZED) style |= 0x00020000;
    if (!parent || !(frame.flags & TDF_POSITION_RELATIVE_TO_WINDOW)) style |= 0x0800; // DS_CENTER
    tpl.dword(style);
    tpl.dword(0);
    tpl.words.insert(tpl.words.end(), {
        static_cast<u16>(3 + frame.buttons.size() + (progress ? 1 : 0) + (frame.main_icon ? 1 : 0)), 0, 0, width,
        static_cast<u16>(footer_y + (footer.empty() ? 4 : 20)), 0, 0});
    tpl.text(text(l.window_title));
    tpl.words.push_back(9);
    tpl.text(u"Segoe UI");
    const u16 text_width = static_cast<u16>(width - 20);
    const u16 text_x = frame.main_icon ? 38 : 10;
    if (frame.main_icon) tpl.item(3, 10, 10, 22, 22, kMainIcon, u"Static", {}); // SS_ICON
    tpl.item(0, text_x, 10, width - text_x - 10, 20, kInstruction, u"Static", text(l.main_instruction));
    tpl.item(0, text_x, 32, width - text_x - 10, 40, kContent, u"Static", text(l.content));
    if (progress) {
        const u32 pstyle = (frame.flags & TDF_SHOW_MARQUEE_PROGRESS_BAR) ? 8u : 0u;
        tpl.item(pstyle, 10, 74, text_width, 9, kProgress, u"msctls_progress32", {});
    }
    const GuestAddr array = read_pointer(m, config + l.buttons);
    const u32 custom = std::min(read_dword(m, config + l.button_count), 64u);
    const GuestAddr stride = frame.x64 ? 12 : 8;
    constexpr std::u16string_view labels[] = {u"", u"OK", u"Cancel", u"", u"Retry", u"", u"Yes", u"No", u"Close"};
    for (usize i = 0; i < frame.buttons.size(); ++i) {
        const int id = frame.buttons[i].id;
        const auto label = array && i < custom ? read_task_text(m, read_pointer(m, array + i * stride + 4))
            : id > 0 && id < 9 ? std::u16string(labels[id]) : std::u16string{};
        tpl.item(0x10000 | (static_cast<int>(i) == default_index ? 1u : 0u),
                 static_cast<u16>(width - 62 - (i % 3) * 53),
                 static_cast<u16>(buttons_y + (i / 3) * 19), 50, 15,
                 static_cast<u16>(kFirstButton + i), u"Button", label);
    }
    tpl.item(0, 10, footer_y, text_width, 15, kFooter, u"Static", footer);
    const GuestAddr mem = frame.api("kernel32.dll", "VirtualAlloc", {0, tpl.words.size() * 2, 0x3000, 4});
    if (!mem) return E_OUTOFMEMORY_HR;
    for (usize i = 0; i < tpl.words.size(); ++i) (void)m.write_u16(mem + i * 2, tpl.words[i]);
    const auto proc = frame.thunks.get_thunk_address("comctl32.dll", "VitreoTaskDialogWindowProc", true).value_or(0);
    TaskDialogFrameScope scope(frame);
    const u32 selected = proc ? static_cast<u32>(frame.user("DialogBoxIndirectParamW", {
        read_pointer(m, config + 4 + (frame.x64 ? 8 : 4)), mem, parent, proc, 0})) : 0xffffffff;
    frame.destroy();
    (void)frame.api("kernel32.dll", "VirtualFree", {mem, 0, 0x8000});
    if (out_button) (void)m.write_u32(out_button, selected == 0xffffffff ? 0 : selected);
    if (selected == 0xffffffff || frame.hwnd == 0) return E_FAIL_HR;
    if (out_verification) (void)m.write_u32(out_verification, 0);
    return S_OK_HR;
}

} // namespace

void ComCtl32Manager::task_dialog_window_proc(Marshaler& m) {
    m.set_return(0);
    const u32 hwnd = m.arg32(0), msg = m.arg32(1);
    const u64 wp = m.arg(2), lp = m.arg(3);
    auto* frame = active_task_dialog;
    if (msg == WM_INITDIALOG) {
        if (!frame || frame->hwnd) return;
        frame->hwnd = hwnd;
        if (frame->main_icon) {
            constexpr u32 STM_SETICON = 0x0170;
            (void)frame->user("SendMessageW", {frame->item(kMainIcon), STM_SETICON, frame->main_icon, 0});
        }
        (void)frame->notify(TDN_DIALOG_CONSTRUCTED);
        (void)frame->notify(TDN_CREATED);
        if ((frame->flags & TDF_CALLBACK_TIMER) && !frame->ending) {
            frame->epoch = DialogClock::now();
            (void)frame->user("SetTimer", {hwnd, kTimer, 200, 0});
        }
        m.set_return(1);
        return;
    }
    for (; frame && frame->hwnd != hwnd; frame = frame->outer) {}
    if (!frame) return;
    const auto button = std::find_if(frame->buttons.begin(), frame->buttons.end(),
        [wp](const auto& item) { return static_cast<u32>(item.id) == static_cast<u32>(wp); });
    switch (msg) {
        case WM_DESTROY:
            frame->destroy();
            break;
        case WM_CLOSE:
            if ((frame->flags & TDF_ALLOW_DIALOG_CANCELLATION) ||
                std::ranges::any_of(frame->buttons, [](const auto& b) { return b.id == IDCANCEL; })) {
                frame->close(IDCANCEL);
            }
            m.set_return(1);
            break;
        case WM_COMMAND: {
            if ((wp >> 16) != 0) break;
            if (wp >= kFirstButton && wp < kFirstButton + frame->buttons.size()) {
                frame->close(static_cast<u32>(frame->buttons[wp - kFirstButton].id));
            } else if (button != frame->buttons.end() ||
                       (wp == IDCANCEL && (frame->flags & TDF_ALLOW_DIALOG_CANCELLATION))) {
                frame->close(static_cast<u32>(wp));
            }
            m.set_return(1);
            break;
        }
        case WM_HELP:
            (void)frame->notify(TDN_HELP);
            m.set_return(1);
            break;
        case WM_TIMER:
            if (wp == kTimer && (frame->flags & TDF_CALLBACK_TIMER) && !frame->ending) {
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    DialogClock::now() - frame->epoch).count();
                if (frame->notify(TDN_TIMER, static_cast<u32>(elapsed)) == 1) {
                    frame->epoch = DialogClock::now();
                }
                m.set_return(1);
            }
            break;
        case TDM_CLICK_BUTTON:
            if (button != frame->buttons.end() ||
                (wp == IDCANCEL && (frame->flags & TDF_ALLOW_DIALOG_CANCELLATION))) {
                frame->close(static_cast<u32>(wp));
            }
            m.set_return(1);
            break;
        case TDM_ENABLE_BUTTON:
            if (button != frame->buttons.end()) {
                const auto index = static_cast<u16>(button - frame->buttons.begin());
                (void)frame->user("EnableWindow", {frame->item(kFirstButton + index), lp != 0});
            }
            m.set_return(1);
            break;
        case TDM_SET_ELEMENT_TEXT:
        case TDM_UPDATE_ELEMENT_TEXT: {
            constexpr u16 elements[] = {kContent, 0, kFooter, kInstruction};
            if (wp < 4 && elements[wp] != 0) {
                (void)frame->user("SetWindowTextW", {frame->item(elements[wp]), lp});
            }
            m.set_return(1);
            break;
        }
        case TDM_SET_MARQUEE_PROGRESS_BAR: {
            const u64 progress = frame->item(kProgress);
            if (progress) {
                const u64 style = frame->user("GetWindowLongW", {progress, static_cast<u32>(-16)});
                (void)frame->user("SetWindowLongW", {progress, static_cast<u32>(-16),
                                               wp ? style | 8u : style & ~8u});
            }
            m.set_return(1);
            break;
        }
        case TDM_SET_PROGRESS_BAR_STATE:
        case TDM_SET_PROGRESS_BAR_RANGE:
        case TDM_SET_PROGRESS_BAR_POS:
        case TDM_SET_PROGRESS_BAR_MARQUEE: {
            constexpr u32 messages[] = {0x410, 0x401, 0x402, 0x40a}; // SDK PBM_SET*
            const u64 progress = frame->item(kProgress);
            if (progress) {
                // DefDlgProc returns DWLP_MSGRESULT for messages consumed by DLGPROC.
                const u64 result = frame->user("SendMessageW", {
                    progress, messages[msg - TDM_SET_PROGRESS_BAR_STATE], wp, lp});
                (void)frame->user(frame->x64 ? "SetWindowLongPtrW" : "SetWindowLongW",
                                  {hwnd, 0, result});
            }
            m.set_return(1);
            break;
        }
        default:
            if (msg >= 0x400 + 101 && msg <= 0x400 + 116) {
                static const bool diagnosed = [] {
                    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED comctl32!TaskDialogIndirect: task dialog message\n");
                    return true;
                }();
                (void)diagnosed;
            }
            break;
    }
}

u32 ComCtl32Manager::task_dialog_indirect(Marshaler& m, GuestAddr config,
                                          GuestAddr out_button,
                                          GuestAddr out_radio,
                                          GuestAddr out_verification) {
    if (config == 0 || m_resource_mgr == nullptr) {
        return E_INVALIDARG_HR;
    }
    const bool is_64bit = m.cpu_is_64bit();
    const ConfigLayout l = layout_for(is_64bit);
    if (read_dword(m, config) != l.size) {
        if (out_button) (void)m.write_u32(out_button, 0);
        return E_INVALIDARG_HR;
    }

    const u32 flags = read_dword(m, config + l.flags);
    const u32 common = read_dword(m, config + l.common_buttons);
    const std::string title =
        read_text(m, static_cast<GuestAddr>(read_pointer(m, config + l.window_title)));
    const std::string instruction = read_text(
        m, static_cast<GuestAddr>(read_pointer(m, config + l.main_instruction)));
    const std::string content =
        read_text(m, static_cast<GuestAddr>(read_pointer(m, config + l.content)));
    const std::string verification = read_text(
        m, static_cast<GuestAddr>(read_pointer(m, config + l.verification_text)));

    const u32 main_icon =
        static_cast<u32>(read_pointer(m, config + l.main_icon) & 0xFFFFu);
    const bool warning =
        main_icon == TD_WARNING_ICON || main_icon == TD_ERROR_ICON;

    // Custom buttons come first: TASKDIALOG_BUTTON is { int nButtonID; PCWSTR
    // pszButtonText; }, also byte-packed, so the pointer sits at +4 and the
    // stride is 4 + sizeof(pointer).
    std::vector<windowing::TaskDialogButton> buttons;
    const u32 button_count = read_dword(m, config + l.button_count);
    const GuestAddr button_array =
        static_cast<GuestAddr>(read_pointer(m, config + l.buttons));
    const GuestAddr stride = is_64bit ? 12 : 8;
    if (button_array != 0) {
        for (u32 i = 0; i < button_count && i < 64; ++i) {
            const GuestAddr entry = button_array + i * stride;
            const u32 id = read_dword(m, entry);
            const std::string label = read_text(
                m, static_cast<GuestAddr>(read_pointer(m, entry + 4)));
            buttons.push_back({static_cast<int>(id),
                               label.empty() ? std::string{"Button"} : label});
        }
    }
    append_common_buttons(common, buttons);
    if (buttons.empty()) {
        // Learn: with no buttons specified the dialog shows OK.
        buttons.push_back({IDOK, "OK"});
    }

    // nDefaultButton is a button ID, not an index.
    const int default_id = static_cast<int>(read_dword(m, config + l.default_button));
    int default_index = 0;
    for (usize i = 0; i < buttons.size(); ++i) {
        if (buttons[i].id == default_id) {
            default_index = static_cast<int>(i);
            break;
        }
    }

    bool checked = (flags & TDF_VERIFICATION_FLAG_CHECKED) != 0;

    // Always log: a modal dialog with VITREO_TRACE off looks like a hang.
    std::fprintf(stderr,
                 "[taskdialog] [%s] '%s' / '%s' buttons=%zu common=0x%x\n",
                 title.c_str(), instruction.c_str(), content.c_str(),
                 buttons.size(), common);

    const GuestAddr callback = read_pointer(m, config + l.callback);
    if (callback || (flags & (TDF_SHOW_PROGRESS_BAR | TDF_SHOW_MARQUEE_PROGRESS_BAR | TDF_CALLBACK_TIMER))) {
        std::fprintf(stderr, "[taskdialog] guest dialog flags=0x%x callback=%d\n",
                     flags, callback != 0);
        if (!m_thunks || !m_guest_call) {
            if (out_button) (void)m.write_u32(out_button, 0);
            return E_FAIL_HR;
        }
        TaskDialogFrame frame{m_guest_call, *m_thunks, is_64bit, flags, callback,
                              read_pointer(m, config + l.callback_data), buttons};
        return hooked_task_dialog(m, config, l, out_button, out_verification, frame, default_index);
    }

    const int pressed = m_resource_mgr->task_dialog(
        title, instruction, content, buttons, default_index, verification,
        checked, warning);

    if (out_button != 0) (void)m.write_u32(out_button, static_cast<u32>(pressed));
    if (out_radio != 0) {
        // No radio-button UI yet: report the caller's default, which is what a
        // dialog with the radio group untouched would return.
        (void)m.write_u32(out_radio, read_dword(m, config + l.default_radio));
    }
    if (out_verification != 0) {
        (void)m.write_u32(out_verification, checked ? 1u : 0u);
    }
    return S_OK_HR;
}

u32 ComCtl32Manager::task_dialog(Marshaler& m, GuestAddr title,
                                 GuestAddr instruction, GuestAddr content,
                                 u32 common_buttons, GuestAddr icon,
                                 GuestAddr out_button) {
    if (m_resource_mgr == nullptr) return E_INVALIDARG_HR;

    std::vector<windowing::TaskDialogButton> buttons;
    append_common_buttons(common_buttons, buttons);
    if (buttons.empty()) buttons.push_back({IDOK, "OK"});

    const u32 icon_id = static_cast<u32>(icon) & 0xFFFFu;
    const bool warning = icon_id == TD_WARNING_ICON || icon_id == TD_ERROR_ICON;

    const std::string title_text = read_text(m, title);
    const std::string instruction_text = read_text(m, instruction);
    const std::string content_text = read_text(m, content);
    std::fprintf(stderr, "[taskdialog] TaskDialog [%s] '%s' / '%s'\n",
                 title_text.c_str(), instruction_text.c_str(),
                 content_text.c_str());

    bool checked = false;
    const int pressed = m_resource_mgr->task_dialog(
        title_text, instruction_text, content_text, buttons, 0, {}, checked,
        warning);
    if (out_button != 0) (void)m.write_u32(out_button, static_cast<u32>(pressed));
    return S_OK_HR;
}

} // namespace vitreo::winapi::comctl32
