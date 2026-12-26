// SPDX-License-Identifier: LGPL-2.1-only

/// @file control_richedit.cpp
/// @brief The Rich Edit class procedure (RICHEDIT50W, RichEdit20W/A, RICHEDIT).
///
/// user32 owns the control (control_richedit.hpp, richedit_model.hpp): the
/// class procedure lays the document out and paints it in GDI into
/// BeginPaint's DC (or WM_PRINTCLIENT's), and takes its own mouse and
/// keyboard input as WM_* messages through the window's procedure, so a
/// superclass (Inno Setup's TRichEditViewer, a VCL TRichEdit) or a subclass
/// sees every message before the rich edit procedure does.
///
/// Contract: Learn "Rich Edit" (every EM_* message, the EN_* notifications,
/// the structures, "About Rich Edit Controls" incl. the shortcut keys and the
/// unsupported edit messages). Constants and structure layouts:
/// sdk_richedit.hpp (generated from the Windows SDK; the C++ layouts the DLL
/// fills). Measured on Windows 11 (tools/oracle_probe/richedit_model_probe.c,
/// tests/oracle_data/richedit_model_probe{32,64}.expected):
///  - defaults: event mask 0, options from the ES_* style (0x840 for
///    ES_READONLY | ES_AUTOVSCROLL), text mode 0x2A, limit 32767 (0 means
///    65536), zoom 0/0, auto URL detection off, WM_GETDLGCODE 0x8F, the
///    formatting rectangle inset 1 pixel left and right (EM_GETMARGINS
///    0x00010001), WM_GETFONT NULL, EM_SETBKGNDCOLOR returns the previous
///    colour (COLOR_WINDOW while the system colour is in use);
///  - storage and lengths (richedit_model.hpp); WM_GETTEXT and
///    WM_GETTEXTLENGTH use CRLF; GTL_USECRLF without GTL_NUMCHARS counts
///    bytes of the code page; EM_GETLINE copies the paragraph mark;
///  - EM_STREAMIN returns the characters read for SF_TEXT and inserted for
///    SF_RTF; non-RTF data with SF_RTF fails with dwError -16 and empties the
///    control; EN_SELCHANGE then EN_CHANGE follow a stream;
///  - EM_STREAMOUT returns bytes; SF_RTF output ends with a NUL;
///  - WM_LBUTTONDOWN on a link: EN_SETFOCUS, EN_LINK (msg, wParam, lParam,
///    the link's range), EN_SELCHANGE; a double click selects the link;
///  - EM_SCROLL returns MAKELRESULT(lines, TRUE); the vertical scroll range
///    is the content height in pixels, the page the formatting height; a
///    WM_VSCROLL line step lands on the next line's top; EN_VSCROLL is sent
///    for every scroll when ENM_SCROLL is set;
///  - EM_SETOPTIONS / EM_SETREADONLY change the ES_* style bits; an invalid
///    ECOOP leaves them; EM_SETTEXTMODE on a non-empty control fails with
///    E_UNEXPECTED; EM_SETZOOM rejects ratios outside 1/64..64; EM_SETEDITSTYLE
///    does not keep SES_EMULATESYSEDIT; EM_GETMODIFY returns -1 when set;
///  - CreateWindowEx leaves the last error the class procedure set when it
///    refuses WM_NCCREATE (nccreate_refusal_probe).
///
/// Chosen while unmeasured (PENDING MEASUREMENT on winoracle-gpu, an
/// interactive session): line heights and widths come from Vitreo's fonts;
/// the caret is drawn by the control (1 pixel, not blinking) and hidden in a
/// read-only control; tab alignments other than left are laid out as left;
/// the wheel scrolls SPI_GETWHEELSCROLLLINES (3) lines; the scroll position
/// stops when the last line's bottom reaches the formatting bottom.
/// Loud failures: OLE (EM_GETOLEINTERFACE, EM_SETOLECALLBACK, embedded
/// objects, drag-and-drop), printing (EM_FORMATRANGE, EM_DISPLAYBAND), IME
/// and TSF, hyphenation, word-break procedures, auto-correct, tables, math,
/// the RTF clipboard format, Rich Edit 1.0's CRLF storage.

#include "winapi/user32/user32_internal.hpp"
#include "winapi/user32/messages/control_richedit.hpp"
#include "winapi/user32/messages/message_send_internal.hpp"
#include "winapi/user32/messages/sdk_richedit.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/user32/painting/sys_colors.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/pe/os_version.hpp"
#include "windowing/model/diag_flags.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

namespace vitreo::winapi::inline user32 {

bool try_handle_edit_setsel(Marshaler& m, MessageSendManager& msm, windowing::HWND hwnd, u32 msg, u64 wParam,
                            u64 lParam) {
    constexpr u32 EM_SETSEL_MSG = 0x00B1;
    if (msg != EM_SETSEL_MSG) return false;
    // Win32: wParam = start, lParam = end; end == -1 means "to end of text".
    const i32 start = static_cast<i32>(static_cast<u32>(wParam));
    const i32 end = static_cast<i32>(lParam);
    if (!msm.bridge().set_edit_selection(hwnd, start, end)) return false;
    VITREO_TRACE("[send] EM_SETSEL hwnd=0x%x start=%d end=%d\n", hwnd, start, end);
    m.set_return(1u);
    return true;
}

namespace re = sdk_richedit;
using richedit::CharFormat;
using richedit::Document;
using richedit::Fragment;
using richedit::ParaFormat;

namespace {

constexpr u32 WM_CREATE_ = 0x0001, WM_DESTROY_ = 0x0002, WM_SIZE_ = 0x0005, WM_SETFOCUS_ = 0x0007,
              WM_KILLFOCUS_ = 0x0008, WM_ENABLE_ = 0x000A, WM_SETREDRAW_ = 0x000B, WM_SETTEXT_ = 0x000C,
              WM_GETTEXT_ = 0x000D, WM_GETTEXTLENGTH_ = 0x000E, WM_PAINT_ = 0x000F, WM_ERASEBKGND_ = 0x0014,
              WM_SETCURSOR_ = 0x0020, WM_SETFONT_ = 0x0030, WM_GETFONT_ = 0x0031, WM_NOTIFY_ = 0x004E,
              WM_CONTEXTMENU_ = 0x007B, WM_STYLECHANGED_ = 0x007D, WM_NCDESTROY_ = 0x0082,
              WM_GETDLGCODE_ = 0x0087, WM_KEYDOWN_ = 0x0100, WM_KEYUP_ = 0x0101, WM_CHAR_ = 0x0102,
              WM_SYSKEYDOWN_ = 0x0104, WM_SYSCHAR_ = 0x0106, WM_UNICHAR_ = 0x0109, WM_COMMAND_ = 0x0111,
              WM_HSCROLL_ = 0x0114, WM_VSCROLL_ = 0x0115, WM_MOUSEMOVE_ = 0x0200, WM_LBUTTONDOWN_ = 0x0201,
              WM_LBUTTONUP_ = 0x0202, WM_LBUTTONDBLCLK_ = 0x0203, WM_RBUTTONDOWN_ = 0x0204,
              WM_RBUTTONUP_ = 0x0205, WM_RBUTTONDBLCLK_ = 0x0206, WM_MOUSEWHEEL_ = 0x020A,
              WM_MOUSEHWHEEL_ = 0x020E, WM_DROPFILES_ = 0x0233, WM_CAPTURECHANGED_ = 0x0215,
              WM_IME_CHAR_ = 0x0286, WM_CUT_ = 0x0300, WM_COPY_ = 0x0301, WM_PASTE_ = 0x0302,
              WM_CLEAR_ = 0x0303, WM_UNDO_ = 0x0304, WM_PRINTCLIENT_ = 0x0318, WM_USER_ = 0x0400;
constexpr u32 VK_BACK = 0x08, VK_SHIFT = 0x10, VK_CONTROL = 0x11,
              VK_MENU = 0x12, VK_ESCAPE = 0x1B, VK_PRIOR = 0x21, VK_NEXT = 0x22, VK_END = 0x23, VK_HOME = 0x24,
              VK_LEFT = 0x25, VK_UP = 0x26, VK_RIGHT = 0x27, VK_DOWN = 0x28, VK_INSERT = 0x2D,
              VK_DELETE = 0x2E, VK_CLEAR = 0x0C, VK_NUMPAD5 = 0x65;
constexpr u32 WS_VSCROLL_ = 0x00200000, WS_HSCROLL_ = 0x00100000, WS_VISIBLE_ = 0x10000000,
              WS_DISABLED_ = 0x08000000;
constexpr u32 ES_MULTILINE_ = 0x4, ES_CENTER_ = 0x1, ES_RIGHT_ = 0x2, ES_PASSWORD_ = 0x20,
              ES_AUTOHSCROLL_ = 0x80, ES_NOHIDESEL_ = 0x100, ES_READONLY_ = 0x800,
              ES_DISABLENOSCROLL_ = 0x2000;   ///< Richedit.h; WinUser.h's ES_NUMBER has the same bit
constexpr u32 SB_LINEUP = 0, SB_LINEDOWN = 1, SB_PAGEUP = 2, SB_PAGEDOWN = 3, SB_THUMBPOSITION = 4,
              SB_THUMBTRACK = 5, SB_TOP = 6, SB_BOTTOM = 7, SB_HORZ = 0, SB_VERT = 1, SB_BOTH = 3;
constexpr u32 COLOR_WINDOW = 5, COLOR_WINDOWTEXT = 8, COLOR_HIGHLIGHT = 13, COLOR_HIGHLIGHTTEXT = 14,
              COLOR_GRAYTEXT = 17;
constexpr u32 IDC_ARROW = 32512, IDC_IBEAM = 32513, IDC_HAND = 32649;
constexpr u32 HTCLIENT = 1;
constexpr u32 ETO_CLIPPED = 0x4;
constexpr u32 TRANSPARENT_BK = 1;
constexpr u32 MK_SHIFT = 0x4, MK_CONTROL = 0x8;
constexpr u32 kLinkColor = 0x00FF0000u;   ///< RGB(0,0,255): the colour Windows writes for links (\cf2)
constexpr i32 kWheelLines = 3;            ///< SPI_GETWHEELSCROLLLINES default
constexpr i32 kSelectionBar = 8;          ///< ES_SELECTIONBAR left margin (pending measurement)
constexpr u32 E_INVALIDARG_ = 0x80070057u, E_UNEXPECTED_ = 0x8000FFFFu, E_NOTIMPL_ = 0x80004001u;

void unimplemented(const char* what) {
    static std::mutex mutex;
    static std::vector<std::string> seen;
    std::lock_guard lock(mutex);
    if (std::find(seen.begin(), seen.end(), what) != seen.end()) return;
    seen.emplace_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED msftedit!%s\n", what);
}

/// Per-thread guest scratch for notification structures and stream buffers.
struct Scratch {
    GuestAddr base = 0;
    u32 used = 0;
    const void* memory = nullptr;
};
thread_local Scratch t_scratch;
constexpr u32 kScratchSize = 0x10000;
struct ScratchFrame {
    u32 saved;
    ScratchFrame() : saved(t_scratch.used) {}
    ~ScratchFrame() { t_scratch.used = saved; }
};
GuestAddr scratch_alloc(Marshaler& m, u32 bytes) {
    if (t_scratch.base == 0 || t_scratch.memory != &m.memory() || !m.memory().is_mapped(t_scratch.base, kScratchSize)) {
        t_scratch.base = m.memory().map_first_fit(0x10700000, kScratchSize, MemoryProtection::ReadWrite);
        t_scratch.memory = &m.memory();
        t_scratch.used = 0;
        if (t_scratch.base == 0) return 0;
    }
    bytes = (bytes + 15) & ~15u;
    if (t_scratch.used + bytes > kScratchSize) return 0;
    const GuestAddr p = t_scratch.base + t_scratch.used;
    t_scratch.used += bytes;
    for (u32 i = 0; i < bytes; i += 4) (void)m.write_u32(p + i, 0);
    return p;
}

u64 read_ptr(Marshaler& m, GuestAddr at) {
    return m.cpu_is_64bit() ? m.read_u64(at).value_or(0) : m.read_u32(at).value_or(0);
}
void write_ptr(Marshaler& m, GuestAddr at, u64 v) {
    if (m.cpu_is_64bit()) (void)m.write_u64(at, v);
    else (void)m.write_u32(at, static_cast<u32>(v));
}
i32 read_i32(Marshaler& m, GuestAddr at) { return static_cast<i32>(m.read_u32(at).value_or(0)); }

std::u16string from_bytes(const u8* p, usize n, u32 cp) {
    if (n == 0) return {};
    std::vector<u16> buf(n * 2 + 4, 0);
    const auto r = codepage::multi_byte_to_wide(cp, 0, p, n, buf.data(), buf.size());
    return std::u16string(reinterpret_cast<const char16_t*>(buf.data()), r.count);
}
std::string to_bytes(std::u16string_view s, u32 cp, const u8* default_char = nullptr, bool* used_default = nullptr) {
    if (s.empty()) return {};
    std::vector<u8> buf(s.size() * 4 + 4, 0);
    const auto r = codepage::wide_to_multi_byte(cp, 0, reinterpret_cast<const u16*>(s.data()), s.size(), buf.data(),
                                                buf.size(), default_char, used_default != nullptr);
    if (used_default) *used_default = r.used_default;
    return std::string(reinterpret_cast<const char*>(buf.data()), r.count);
}

/// A NUL-terminated guest string (UTF-16 or the ANSI code page), at most
/// @p max units.
std::u16string read_guest_string(Marshaler& m, GuestAddr p, bool ansi, usize max = 0x1000000) {
    std::u16string out;
    if (p == 0) return out;
    if (ansi) {
        std::vector<u8> bytes;
        for (usize i = 0; i < max; ++i) {
            auto b = m.read_u8(p + i);
            if (b.is_err() || b.value() == 0) break;
            bytes.push_back(b.value());
        }
        return from_bytes(bytes.data(), bytes.size(), codepage::kCpAcp);
    }
    for (usize i = 0; i < max; ++i) {
        auto c = m.read_u16(p + i * 2);
        if (c.is_err() || c.value() == 0) break;
        out.push_back(static_cast<char16_t>(c.value()));
    }
    return out;
}

/// Copy @p s to a buffer of @p cap units (characters or bytes) with a NUL;
/// returns the units copied without the NUL.
u32 write_guest_string(Marshaler& m, GuestAddr buf, i64 cap, std::u16string_view s, bool ansi, bool nul = true) {
    if (buf == 0 || cap <= 0) return 0;
    const usize room = static_cast<usize>(nul ? cap - 1 : cap);
    if (ansi) {
        std::string bytes = to_bytes(s, codepage::kCpAcp);
        if (bytes.size() > room) bytes.resize(room);
        for (usize i = 0; i < bytes.size(); ++i) (void)m.write_u8(buf + i, static_cast<u8>(bytes[i]));
        if (nul) (void)m.write_u8(buf + bytes.size(), 0);
        return static_cast<u32>(bytes.size());
    }
    const usize n = std::min(s.size(), room);
    for (usize i = 0; i < n; ++i) (void)m.write_u16(buf + i * 2, static_cast<u16>(s[i]));
    if (nul) (void)m.write_u16(buf + n * 2, 0);
    return static_cast<u32>(n);
}

windowing::Point lparam_point(u64 lParam) {
    return {static_cast<i16>(lParam & 0xFFFF), static_cast<i16>((lParam >> 16) & 0xFFFF)};
}

/// The CHARFORMAT2 tail offsets, the same for the A and W layouts' fields.
struct Cf2Tail {
    u32 wWeight, sSpacing, crBackColor, lcid, dwCookie, sStyle, wKerning, bUnderlineType, bAnimation, bRevAuthor,
        bUnderlineColor;
};
template <class L>
Cf2Tail cf2_tail(const L& l) {
    return {l.wWeight, l.sSpacing, l.crBackColor, l.lcid, l.dwCookie, l.sStyle, l.wKerning, l.bUnderlineType,
            l.bAnimation, l.bRevAuthor, l.bUnderlineColor};
}

u64 x64_mask(Marshaler& m) { return m.cpu_is_64bit() ? ~0ull : 0xFFFFFFFFull; }

bool is_richedit_class(std::wstring_view name) {
    std::wstring lower(name);
    for (auto& c : lower) c = static_cast<wchar_t>(std::towlower(c));
    return lower == L"richedit50w" || lower == L"richedit20w" || lower == L"richedit20a" || lower == L"richedit";
}

/// The code page a CHARFORMAT / text stream's bytes use (SF_USECODEPAGE).
u32 stream_code_page(u32 flags) {
    if (flags & re::SF_USECODEPAGE) return flags >> 16;
    return codepage::kCpAcp;
}

} // namespace

// =============================================================================
// One class-procedure call
// =============================================================================

struct MessageSendManager::RichEditCall {
    MessageSendManager& s;
    Marshaler& m;
    windowing::HWND hwnd;
    RichEditState& st;
    bool x64;
    bool ansi_msg;

    RichEditCall(MessageSendManager& self, Marshaler& marshaler, windowing::HWND h, RichEditState& state, bool ansi)
        : s(self), m(marshaler), hwnd(h), st(state), x64(marshaler.cpu_is_64bit()), ansi_msg(ansi) {}

    windowing::WindowData* win() { return s.window_data(hwnd); }
    u32 style() { auto* w = win(); return w ? w->style : 0; }
    i32 cw() { auto* w = win(); return w ? w->client_rect.right - w->client_rect.left : 0; }
    i32 ch() { auto* w = win(); return w ? w->client_rect.bottom - w->client_rect.top : 0; }
    bool multiline() { return (style() & ES_MULTILINE_) != 0; }
    /// A line or paragraph break character (LF only in 1.0 storage).
    bool is_break(char16_t c) const { return c == u'\r' || c == 0x000B || (c == u'\n' && st.doc.version1()); }
    /// The end of a line's text before its break (CR, LF, CRLF or VT).
    i32 content_end(const RichEditLine& L) {
        i32 e = std::min(L.end, len());
        if (e > L.start && st.doc.at(e - 1) == u'\n' && st.doc.version1()) {
            --e;
            if (e > L.start && st.doc.at(e - 1) == u'\r') --e;
            return e;
        }
        if (e > L.start && (st.doc.at(e - 1) == u'\r' || st.doc.at(e - 1) == 0x000B)) --e;
        return e;
    }
    /// WM_GETTEXT's form: CRLF for CR and VT; 1.0 storage is returned as kept.
    bool text_crlf() const { return !st.doc.version1(); }
    bool readonly() { return (style() & ES_READONLY_) != 0; }
    Document& doc() { return st.doc; }
    i32 len() { return st.doc.length(); }

    // ---- Units ---------------------------------------------------------------
    i32 px(i32 twips) {
        if (st.zoom_num > 0 && st.zoom_den > 0)
            return static_cast<i32>((static_cast<i64>(twips) * 96 * st.zoom_num) / (1440LL * st.zoom_den));
        return richedit::twips_to_px(twips);
    }
    windowing::Rect fmt_rect() {
        if (st.rect_set) return st.rect;
        const i32 left = st.margin_left + ((style() & re::ES_SELECTIONBAR) ? kSelectionBar : 0);
        return {left, 0, std::max(left, cw() - st.margin_right), ch()};
    }

    // ---- Notifications ----------------------------------------------------------
    windowing::HWND notify_target() { return s.control_notify_target(hwnd); }
    u32 ctrl_id() { auto* w = win(); return w ? w->ctrl_id : 0; }
    void command(u32 code) {
        if (!win()) return;
        (void)s.send_message(notify_target(), WM_COMMAND_, (static_cast<u64>(code) << 16) | (ctrl_id() & 0xFFFF),
                             static_cast<u64>(hwnd));
    }
    u64 notify(GuestAddr nm, u32 code) {
        if (!win() || nm == 0) return 0;
        write_ptr(m, nm, hwnd);
        write_ptr(m, nm + (x64 ? 8 : 4), ctrl_id());
        (void)m.write_u32(nm + (x64 ? 16 : 8), code);
        return s.send_message(notify_target(), WM_NOTIFY_, ctrl_id(), nm);
    }
    i32 sel_min() const { return std::min(st.anchor, st.active); }
    i32 sel_max() const { return std::max(st.anchor, st.active); }
    u32 selection_type() {
        const i32 n = sel_max() - sel_min();
        if (n == 0) return re::SEL_EMPTY;
        return n == 1 ? re::SEL_TEXT : (re::SEL_TEXT | re::SEL_MULTICHAR);
    }
    void notify_selchange() {
        if (!(st.event_mask & re::ENM_SELCHANGE)) return;
        if (st.last_sel_min == sel_min() && st.last_sel_max == sel_max()) return;
        st.last_sel_min = sel_min();
        st.last_sel_max = sel_max();
        ScratchFrame frame;
        const auto L = re::SELCHANGE::at(x64);
        const GuestAddr nm = scratch_alloc(m, L.size);
        if (!nm) return;
        (void)m.write_u32(nm + L.chrg, static_cast<u32>(sel_min()));
        (void)m.write_u32(nm + L.chrg + 4, static_cast<u32>(sel_max()));
        (void)m.write_u16(nm + L.seltyp, static_cast<u16>(selection_type()));
        (void)notify(nm, re::EN_SELCHANGE);
    }
    /// EN_LINK for @p msg over link text at @p cp; nonzero: the parent
    /// handled the message.
    u64 notify_link(u32 msg, u64 wp, u64 lp, i32 cp) {
        if (!(st.event_mask & re::ENM_LINK)) return 0;
        if (!st.focused && !(st.edit_style & re::SES_NOFOCUSLINKNOTIFY) && msg != WM_LBUTTONDOWN_ &&
            msg != WM_RBUTTONDOWN_ && msg != WM_LBUTTONDBLCLK_ && msg != WM_RBUTTONDBLCLK_)
            return 0;
        const auto range = richedit::link_range(st.doc, cp);
        if (!range) return 0;
        ScratchFrame frame;
        const auto L = re::ENLINK::at(x64);
        const GuestAddr nm = scratch_alloc(m, L.size);
        if (!nm) return 0;
        (void)m.write_u32(nm + L.msg, msg);
        write_ptr(m, nm + L.wParam, wp);
        write_ptr(m, nm + L.lParam, lp);
        (void)m.write_u32(nm + L.chrg, static_cast<u32>(range->first));
        (void)m.write_u32(nm + L.chrg + 4, static_cast<u32>(range->second));
        return notify(nm, re::EN_LINK);
    }
    /// EN_MSGFILTER (ENM_KEYEVENTS / ENM_MOUSEEVENTS / ENM_SCROLLEVENTS):
    /// false when the parent filtered the message out; the parent may change
    /// it in place.
    bool msgfilter(u32& msg, u64& wp, u64& lp) {
        u32 need = 0;
        if ((msg >= WM_KEYDOWN_ && msg <= 0x0109) || msg == WM_IME_CHAR_) need = re::ENM_KEYEVENTS;
        else if (msg == WM_MOUSEWHEEL_ || msg == WM_MOUSEHWHEEL_) need = re::ENM_SCROLLEVENTS;
        else if (msg >= WM_MOUSEMOVE_ && msg <= 0x020D) need = re::ENM_MOUSEEVENTS;
        if (!need || !(st.event_mask & need)) return true;
        ScratchFrame frame;
        const auto L = re::MSGFILTER::at(x64);
        const GuestAddr nm = scratch_alloc(m, L.size);
        if (!nm) return true;
        (void)m.write_u32(nm + L.msg, msg);
        write_ptr(m, nm + L.wParam, wp);
        write_ptr(m, nm + L.lParam, lp);
        if (notify(nm, re::EN_MSGFILTER) != 0) return false;
        msg = m.read_u32(nm + L.msg).value_or(msg);
        wp = read_ptr(m, nm + L.wParam);
        lp = read_ptr(m, nm + L.lParam);
        return true;
    }
    /// EN_PROTECTED before changing [a, b) that holds CFE_PROTECTED text:
    /// false when the parent refuses.
    bool protected_ok(i32 a, i32 b, u32 msg, u64 wp, u64 lp) {
        if (!(st.event_mask & re::ENM_PROTECTED)) return true;
        bool any = false;
        for (i32 i = std::max(0, a); i < std::min(b, len()); ++i)
            if (st.doc.char_format(i).effects & re::CFE_PROTECTED) { any = true; break; }
        if (!any && a == b && a > 0 && a < len()) {
            any = (st.doc.char_format(a - 1).effects & re::CFE_PROTECTED) &&
                  (st.doc.char_format(a).effects & re::CFE_PROTECTED);
        }
        if (!any) return true;
        ScratchFrame frame;
        const auto L = re::ENPROTECTED::at(x64);
        const GuestAddr nm = scratch_alloc(m, L.size);
        if (!nm) return true;
        (void)m.write_u32(nm + L.msg, msg);
        write_ptr(m, nm + L.wParam, wp);
        write_ptr(m, nm + L.lParam, lp);
        (void)m.write_u32(nm + L.chrg, static_cast<u32>(a));
        (void)m.write_u32(nm + L.chrg + 4, static_cast<u32>(b));
        return notify(nm, re::EN_PROTECTED) == 0;
    }
    void request_resize(bool force) {
        if (!(st.event_mask & re::ENM_REQUESTRESIZE)) return;
        ensure_layout();
        if (!force && st.content_height == st.last_requested_height) return;
        st.last_requested_height = st.content_height;
        ScratchFrame frame;
        const auto L = re::REQRESIZE::at(x64);
        const GuestAddr nm = scratch_alloc(m, L.size);
        if (!nm) return;
        const auto r = fmt_rect();
        (void)m.write_u32(nm + L.rc, static_cast<u32>(r.left));
        (void)m.write_u32(nm + L.rc + 4, static_cast<u32>(r.top));
        (void)m.write_u32(nm + L.rc + 8, static_cast<u32>(r.right));
        (void)m.write_u32(nm + L.rc + 12, static_cast<u32>(r.top + st.content_height));
        (void)notify(nm, re::EN_REQUESTRESIZE);
    }

    // ---- Fonts -----------------------------------------------------------------
    RichEditFont& font_for(const CharFormat& cf) {
        CharFormat key;
        key.face = cf.face;
        key.height = cf.height;
        key.weight = cf.weight;
        key.charset = cf.charset;
        key.pitch = cf.pitch;
        key.effects = cf.effects & (re::CFE_ITALIC | re::CFE_UNDERLINE | re::CFE_STRIKEOUT | re::CFE_LINK |
                                    re::CFE_SUBSCRIPT | re::CFE_SUPERSCRIPT);
        for (auto& f : st.fonts)
            if (f.key == key && f.zoom_num == st.zoom_num && f.zoom_den == st.zoom_den) return f;
        RichEditFont f;
        f.key = key;
        f.zoom_num = st.zoom_num;
        f.zoom_den = st.zoom_den;
        if (s.m_gdi_manager) {
            GdiManager::FontInfo info;
            i32 h = px(cf.height);
            if (cf.effects & (re::CFE_SUBSCRIPT | re::CFE_SUPERSCRIPT)) h = h * 2 / 3;
            info.height = -std::max(1, h);
            info.weight = cf.weight;
            info.lf_weight = cf.weight;
            info.italic = (cf.effects & re::CFE_ITALIC) != 0;
            info.underline = (cf.effects & (re::CFE_UNDERLINE | re::CFE_LINK)) ? 1 : 0;
            info.strike_out = (cf.effects & re::CFE_STRIKEOUT) ? 1 : 0;
            info.char_set = cf.charset;
            info.pitch_and_family = cf.pitch;
            info.face_name = cf.face;
            f.handle = s.m_gdi_manager->create_font(info);
            auto& gdi = *s.m_gdi_manager;
            const u32 dc = gdi.create_compatible_dc(0);
            if (dc) {
                const u32 old = f.handle ? gdi.select_object(dc, f.handle) : 0;
                u8 tm[60] = {};
                if (gdi.text_metrics_bytes(dc, true, tm)) {
                    std::memcpy(&f.height, tm, 4);
                    std::memcpy(&f.ascent, tm + 4, 4);
                    std::memcpy(&f.descent, tm + 8, 4);
                    std::memcpy(&f.ave_width, tm + 20, 4);
                }
                if (old) (void)gdi.select_object(dc, old);
                (void)gdi.delete_dc(dc);
            }
        }
        if (f.height <= 0) {
            f.height = std::max(1, px(cf.height) * 4 / 3);
            f.ascent = f.height * 4 / 5;
            f.descent = f.height - f.ascent;
            f.ave_width = std::max(1, f.height / 2);
        }
        st.fonts.push_back(f);
        return st.fonts.back();
    }
    void drop_fonts() {
        if (s.m_gdi_manager)
            for (auto& f : st.fonts)
                if (f.handle) (void)s.m_gdi_manager->delete_object(f.handle);
        st.fonts.clear();
    }
    /// The widths of @p text in the font of @p cf (cumulative).
    void measure(const CharFormat& cf, std::u16string_view text, std::vector<i32>& cum) {
        cum.assign(text.size(), 0);
        if (text.empty()) return;
        RichEditFont& f = font_for(cf);
        if (!s.m_gdi_manager) {
            for (usize i = 0; i < text.size(); ++i) cum[i] = static_cast<i32>(i + 1) * f.ave_width;
            return;
        }
        auto& gdi = *s.m_gdi_manager;
        const u32 dc = gdi.create_compatible_dc(0);
        if (!dc) return;
        const u32 old = f.handle ? gdi.select_object(dc, f.handle) : 0;
        i32 w = 0, h = 0;
        std::vector<i32> c;
        (void)gdi.text_extent(dc, text, w, h, &c);
        for (usize i = 0; i < text.size(); ++i)
            cum[i] = i < c.size() ? c[i] : (i ? cum[i - 1] : 0) + f.ave_width;
        if (old) (void)gdi.select_object(dc, old);
        (void)gdi.delete_dc(dc);
    }

    // ---- Layout -------------------------------------------------------------------
    void invalidate_layout() { st.layout_valid = false; }
    void ensure_layout() {
        const auto r = fmt_rect();
        if (!st.layout_valid || st.layout_width != r.width()) layout();
    }
    i32 tab_advance(const ParaFormat& pf, i32 x) {
        for (i32 t : pf.tabs) {
            const i32 p = px(t & 0x00FFFFFF);
            if (p > x) return p - x;
        }
        const i32 step = std::max(1, px(re::lDefaultTab));
        const i32 next = (x / step + 1) * step;
        return next - x;
    }
    std::u16string number_text(const ParaFormat& pf, i32 index) {
        if (pf.numbering == re::PFN_BULLET) return u"•";
        if (!pf.numbering) return {};
        const i32 n = std::max<i32>(1, pf.numbering_start) + index;
        std::u16string t;
        auto roman = [](i32 v, bool upper) {
            static const std::pair<i32, const char*> kR[] = {{1000, "m"}, {900, "cm"}, {500, "d"}, {400, "cd"},
                                                             {100, "c"},  {90, "xc"},  {50, "l"},  {40, "xl"},
                                                             {10, "x"},   {9, "ix"},   {5, "v"},   {4, "iv"},
                                                             {1, "i"}};
            std::u16string out;
            for (const auto& [val, sym] : kR)
                while (v >= val) {
                    for (const char* p = sym; *p; ++p) out.push_back(static_cast<char16_t>(upper ? std::toupper(*p) : *p));
                    v -= val;
                }
            return out;
        };
        switch (pf.numbering) {
        case re::PFN_ARABIC: for (char c : std::to_string(n)) t.push_back(static_cast<char16_t>(c)); break;
        case re::PFN_LCLETTER: t.push_back(static_cast<char16_t>(u'a' + (n - 1) % 26)); break;
        case re::PFN_UCLETTER: t.push_back(static_cast<char16_t>(u'A' + (n - 1) % 26)); break;
        case re::PFN_LCROMAN: t = roman(n, false); break;
        case re::PFN_UCROMAN: t = roman(n, true); break;
        default: break;
        }
        switch (pf.numbering_style & 0x0F00) {
        case re::PFNS_PAREN: t += u")"; break;
        case re::PFNS_PARENS: t = u"(" + t + u")"; break;
        case re::PFNS_PERIOD: t += u"."; break;
        default: break;
        }
        return t;
    }
    void layout() {
        const auto r = fmt_rect();
        const i32 W = r.width();
        st.layout_width = W;
        st.lines.clear();
        const u32 sty = style();
        const bool wrap = (sty & ES_MULTILINE_) && !(sty & ES_AUTOHSCROLL_) && st.target_width != 1;
        const i32 wrap_w = st.target_width > 1 ? px(st.target_width) : W;
        const Document& d = st.doc;
        const std::u16string& text = d.text();
        const i32 n = d.length();
        i32 y = 0;
        i32 widest = 0;
        i32 cp = 0;
        i32 number_index = 0;
        u16 last_numbering = 0;
        std::vector<i32> widths;
        std::vector<i32> cum;
        while (cp <= n) {
            const i32 pend = d.paragraph_end(cp);
            const ParaFormat& pf = d.para_format(cp);
            const i32 left0 = std::max(0, px(pf.start_indent));
            const i32 left1 = std::max(0, px(pf.start_indent + pf.offset));
            const i32 limit = std::max(left0 + 1, wrap_w - std::max(0, px(pf.right_indent)));
            i32 first_x = left0;
            if (pf.numbering) {
                number_index = pf.numbering == last_numbering ? number_index + 1 : 0;
                const std::u16string num = number_text(pf, number_index);
                measure(d.char_format(cp), num, cum);
                const i32 nw = cum.empty() ? 0 : cum.back();
                const i32 gap = pf.numbering_tab ? px(pf.numbering_tab) : std::max(4, px(120));
                first_x = std::max(left0 + nw + gap, left1);
            } else {
                number_index = 0;
            }
            last_numbering = pf.numbering;
            // Character widths of the paragraph (tabs resolve during layout).
            widths.assign(static_cast<usize>(pend - cp + 1), 0);
            i32 i = cp;
            while (i <= pend) {
                const u32 fi = d.char_format_index(i);
                i32 j = i;
                while (j <= pend && d.char_format_index(j) == fi && text[static_cast<usize>(j)] != u'\t' &&
                       !is_break(text[static_cast<usize>(j)]))
                    ++j;
                if (j == i) { ++i; continue; }
                const CharFormat& cf = d.format_by_index(fi);
                if (cf.effects & re::CFE_HIDDEN) { i = j; continue; }
                std::u16string run = text.substr(static_cast<usize>(i), static_cast<usize>(j - i));
                if (cf.effects & re::CFE_ALLCAPS)
                    for (auto& c : run) c = static_cast<char16_t>(std::towupper(c));
                if (st.password) for (auto& c : run) c = static_cast<char16_t>(st.password);
                measure(cf, run, cum);
                i32 prev = 0;
                for (i32 k = 0; k < j - i; ++k) {
                    widths[static_cast<usize>(i - cp + k)] = cum[static_cast<usize>(k)] - prev + px(cf.spacing);
                    prev = cum[static_cast<usize>(k)];
                }
                i = j;
            }
            // Lines.
            i = cp;
            bool first = true;
            while (true) {
                RichEditLine line;
                line.start = i;
                line.first_in_para = first;
                i32 x = first ? first_x : left1;
                line.left = x;
                line.xs.push_back(x);
                i32 last_break = -1;
                bool ended_para = false;
                while (i <= pend) {
                    const char16_t c = text[static_cast<usize>(i)];
                    if (c == u'\r' && i < pend) { line.xs.push_back(x); ++i; continue; }   // CR of a 1.0 CRLF
                    if (c == u'\r' || (c == u'\n' && st.doc.version1())) {
                        line.xs.push_back(x);
                        ++i;
                        ended_para = true;
                        break;
                    }
                    if (c == 0x000B) { line.xs.push_back(x); ++i; break; }
                    const bool hidden = (d.char_format(i).effects & re::CFE_HIDDEN) != 0;
                    const i32 w = hidden ? 0 : (c == u'\t' ? tab_advance(pf, x) : widths[static_cast<usize>(i - cp)]);
                    if (wrap && !hidden && c != u' ' && x + w > limit && i > line.start) {
                        if (last_break > line.start) {
                            line.xs.resize(static_cast<usize>(last_break - line.start + 1));
                            i = last_break;
                        }
                        break;
                    }
                    x += w;
                    line.xs.push_back(x);
                    if (c == u' ' || c == u'\t' || c == u'-' || c == 0x200B || c == 0x00AD) last_break = i + 1;
                    ++i;
                }
                line.end = i;
                line.last_in_para = ended_para || i > pend;
                // The visible right edge (trailing spaces and the break hang).
                i32 vis = line.end;
                while (vis > line.start) {
                    const char16_t c = text[static_cast<usize>(vis - 1)];
                    if (c == u' ' || is_break(c)) --vis;
                    else break;
                }
                line.right = line.xs[static_cast<usize>(vis - line.start)];
                // Alignment.
                const i32 avail = (wrap ? limit : std::max(W, line.right)) - line.right;
                i32 shift = 0;
                if (pf.alignment == re::PFA_CENTER) shift = std::max(0, avail / 2);
                else if (pf.alignment == re::PFA_RIGHT) shift = std::max(0, avail);
                if (shift)
                    for (auto& v : line.xs) v += shift;
                if (pf.alignment == re::PFA_JUSTIFY && wrap && !line.last_in_para && avail > 0) {
                    i32 spaces = 0;
                    for (i32 k = line.start; k < vis; ++k)
                        if (text[static_cast<usize>(k)] == u' ') ++spaces;
                    if (spaces > 0) {
                        i32 extra = 0, seen = 0;
                        for (i32 k = line.start; k < line.end; ++k) {
                            if (k < vis && text[static_cast<usize>(k)] == u' ') {
                                ++seen;
                                extra = static_cast<i32>(static_cast<i64>(avail) * seen / spaces);
                            }
                            line.xs[static_cast<usize>(k - line.start + 1)] += extra;
                        }
                    }
                }
                line.left = line.xs.front();
                line.right += shift;
                // Height: the tallest font on the line.
                i32 asc = 0, desc = 0;
                for (i32 k = line.start; k < std::max(line.end, line.start + 1) && k <= n; ++k) {
                    const CharFormat& cf = d.char_format(k);
                    if ((cf.effects & re::CFE_HIDDEN) && k != line.end - 1) continue;
                    RichEditFont& f = font_for(cf);
                    const i32 off = px(cf.offset);
                    asc = std::max(asc, f.ascent + std::max(0, off));
                    desc = std::max(desc, f.descent + std::max(0, -off));
                }
                if (asc + desc == 0) {
                    RichEditFont& f = font_for(d.char_format(std::min(line.start, n)));
                    asc = f.ascent;
                    desc = f.descent;
                }
                i32 h = asc + desc;
                switch (pf.line_spacing_rule) {
                case 1: h = h * 3 / 2; break;
                case 2: h = h * 2; break;
                case 3: h = std::max(h, px(pf.line_spacing)); break;
                case 4: h = std::max(1, px(pf.line_spacing)); break;
                case 5: h = std::max(1, h * pf.line_spacing / 20); break;
                default: break;
                }
                if (first) y += px(pf.space_before);
                line.y = y;
                line.height = h;
                line.ascent = asc;
                y += h;
                if (line.last_in_para) y += px(pf.space_after);
                widest = std::max(widest, line.right);
                st.lines.push_back(std::move(line));
                first = false;
                if (st.lines.back().last_in_para) break;
            }
            cp = pend + 1;
        }
        st.content_height = y;
        st.content_width = widest + 1;
        st.layout_valid = true;
    }
    i32 line_of(i32 cp) {
        ensure_layout();
        if (st.lines.empty()) return 0;
        cp = std::clamp(cp, 0, len());
        i32 lo = 0, hi = static_cast<i32>(st.lines.size()) - 1;
        while (lo < hi) {
            const i32 mid = (lo + hi + 1) / 2;
            if (st.lines[static_cast<usize>(mid)].start <= cp) lo = mid;
            else hi = mid - 1;
        }
        return lo;
    }
    /// Client position of the boundary before @p cp.
    windowing::Point pos_of(i32 cp) {
        ensure_layout();
        const auto r = fmt_rect();
        if (st.lines.empty()) return {r.left, r.top};
        const auto& L = st.lines[static_cast<usize>(line_of(cp))];
        const i32 k = std::clamp(cp - L.start, 0, static_cast<i32>(L.xs.size()) - 1);
        return {r.left + L.xs[static_cast<usize>(k)] - st.scroll_x, r.top + L.y - st.scroll_y};
    }
    i32 line_hit(i32 doc_y) {
        ensure_layout();
        for (usize i = 0; i < st.lines.size(); ++i)
            if (doc_y < st.lines[i].y + st.lines[i].height) return static_cast<i32>(i);
        return static_cast<i32>(st.lines.size()) - 1;
    }
    i32 cp_in_line(i32 line_index, i32 doc_x) {
        const auto& L = st.lines[static_cast<usize>(std::max(0, line_index))];
        const i32 last = content_end(L);
        i32 best = L.start;
        i32 best_d = 0x7FFFFFFF;
        for (i32 k = L.start; k <= last; ++k) {
            const i32 d = std::abs(L.xs[static_cast<usize>(k - L.start)] - doc_x);
            if (d < best_d) { best_d = d; best = k; }
        }
        return best;
    }
    i32 cp_from_client(i32 x, i32 y) {
        ensure_layout();
        if (st.lines.empty()) return 0;
        const auto r = fmt_rect();
        const i32 li = line_hit(y - r.top + st.scroll_y);
        return cp_in_line(li, x - r.left + st.scroll_x);
    }
    /// The character under a client point, or -1 (link hit testing).
    i32 char_under(i32 x, i32 y) {
        ensure_layout();
        if (st.lines.empty()) return -1;
        const auto r = fmt_rect();
        const i32 dy = y - r.top + st.scroll_y, dx = x - r.left + st.scroll_x;
        if (dy < 0 || dy >= st.content_height) return -1;
        const auto& L = st.lines[static_cast<usize>(line_hit(dy))];
        for (i32 k = L.start; k < L.end && k < len(); ++k) {
            const i32 a = L.xs[static_cast<usize>(k - L.start)], b = L.xs[static_cast<usize>(k - L.start + 1)];
            if (dx >= a && dx < b) return k;
        }
        return -1;
    }

    // ---- Scrolling --------------------------------------------------------------
    i32 max_scroll_y() {
        ensure_layout();
        return std::max(0, st.content_height - fmt_rect().height());
    }
    i32 max_scroll_x() {
        ensure_layout();
        return std::max(0, st.content_width - fmt_rect().width());
    }
    bool set_scroll(i32 x, i32 y, bool notify_scroll = true) {
        x = std::clamp(x, 0, max_scroll_x());
        y = std::clamp(y, 0, max_scroll_y());
        if (x == st.scroll_x && y == st.scroll_y) return false;
        const bool v = y != st.scroll_y, h = x != st.scroll_x;
        st.scroll_x = x;
        st.scroll_y = y;
        update_scrollbars();
        invalidate();
        if (notify_scroll && (st.event_mask & re::ENM_SCROLL)) {
            if (v) command(re::EN_VSCROLL);
            if (h) command(re::EN_HSCROLL);
        }
        return true;
    }
    void scroll_caret_into_view() {
        ensure_layout();
        if (st.lines.empty()) return;
        const auto r = fmt_rect();
        const auto& L = st.lines[static_cast<usize>(line_of(st.active))];
        i32 y = st.scroll_y;
        if (L.y < y) y = L.y;
        else if (L.y + L.height > y + r.height()) y = L.y + L.height - r.height();
        i32 x = st.scroll_x;
        const i32 cx = L.xs[static_cast<usize>(std::clamp(st.active - L.start, 0, static_cast<i32>(L.xs.size()) - 1))];
        if (cx < x) x = std::max(0, cx - r.width() / 3);
        else if (cx >= x + r.width()) x = cx - r.width() + r.width() / 3;
        (void)set_scroll(x, y);
    }
    /// The first visible line.
    i32 first_visible() {
        ensure_layout();
        return line_hit(st.scroll_y);
    }
    /// Scroll by @p lines lines (negative: up), landing on line tops; the
    /// lines actually moved.
    i32 scroll_lines(i32 lines) {
        ensure_layout();
        if (st.lines.empty() || lines == 0) return 0;
        i32 cur = first_visible();
        const auto& L = st.lines[static_cast<usize>(cur)];
        if (lines < 0 && L.y < st.scroll_y) ++cur;  // a partly hidden top line counts as above
        const i32 target = std::clamp(cur + lines, 0, static_cast<i32>(st.lines.size()) - 1);
        const i32 before = first_visible();
        (void)set_scroll(st.scroll_x, st.lines[static_cast<usize>(target)].y);
        return first_visible() - before;
    }
    i32 page_lines() {
        ensure_layout();
        const i32 h = fmt_rect().height();
        i32 y = 0, count = 0;
        for (i32 i = first_visible(); i < static_cast<i32>(st.lines.size()); ++i) {
            y += st.lines[static_cast<usize>(i)].height;
            if (y > h) break;
            ++count;
        }
        return std::max(1, count);
    }
    u64 vscroll(u32 code, i32 track) {
        switch (code) {
        case SB_LINEUP: return static_cast<u64>(std::abs(scroll_lines(-1)));
        case SB_LINEDOWN: return static_cast<u64>(std::abs(scroll_lines(1)));
        case SB_PAGEUP: return static_cast<u64>(std::abs(scroll_lines(-page_lines())));
        case SB_PAGEDOWN: return static_cast<u64>(std::abs(scroll_lines(page_lines())));
        case SB_TOP: (void)set_scroll(st.scroll_x, 0); return 0;
        case SB_BOTTOM: (void)set_scroll(st.scroll_x, max_scroll_y()); return 0;
        case SB_THUMBPOSITION: case SB_THUMBTRACK: (void)set_scroll(st.scroll_x, track); return 0;
        default: return 0;
        }
    }
    void hscroll(u32 code, i32 track) {
        const i32 line = std::max(1, fmt_rect().width() / 10);
        switch (code) {
        case SB_LINEUP: (void)set_scroll(st.scroll_x - line, st.scroll_y); break;
        case SB_LINEDOWN: (void)set_scroll(st.scroll_x + line, st.scroll_y); break;
        case SB_PAGEUP: (void)set_scroll(st.scroll_x - fmt_rect().width(), st.scroll_y); break;
        case SB_PAGEDOWN: (void)set_scroll(st.scroll_x + fmt_rect().width(), st.scroll_y); break;
        case SB_TOP: (void)set_scroll(0, st.scroll_y); break;
        case SB_BOTTOM: (void)set_scroll(max_scroll_x(), st.scroll_y); break;
        case SB_THUMBPOSITION: case SB_THUMBTRACK: (void)set_scroll(track, st.scroll_y); break;
        default: break;
        }
    }
    void update_scrollbars() {
        for (int pass = 0; pass < 2; ++pass) {
            auto* w = win();
            if (!w) return;
            ensure_layout();
            const u32 sty = w->style;
            const auto r = fmt_rect();
            const bool keep = (sty & ES_DISABLENOSCROLL_) != 0;
            const bool need_v = st.wants_vbar && st.show_vbar && (st.content_height > r.height() || keep);
            const bool need_h = st.wants_hbar && st.show_hbar && (st.content_width > r.width() || keep);
            st.scroll_y = std::clamp(st.scroll_y, 0, max_scroll_y());
            st.scroll_x = std::clamp(st.scroll_x, 0, max_scroll_x());
            windowing::ScrollBarState v, h;
            v.initialized = h.initialized = true;
            v.minimum = 0;
            v.maximum = st.content_height;
            v.page = static_cast<u32>(std::max(0, r.height()));
            v.position = st.scroll_y;
            v.visible = need_v;
            v.enabled = st.content_height > r.height();
            h.minimum = 0;
            h.maximum = st.content_width;
            h.page = static_cast<u32>(std::max(0, r.width()));
            h.position = st.scroll_x;
            h.visible = need_h;
            h.enabled = st.content_width > r.width();
            const u32 want = (sty & ~(WS_VSCROLL_ | WS_HSCROLL_)) | (need_v ? WS_VSCROLL_ : 0u) | (need_h ? WS_HSCROLL_ : 0u);
            (void)s.m_hwnd_mgr.update_geometry(hwnd, [&](windowing::WindowData& d) {
                d.style = want;
                d.scroll_bars[1] = v;
                d.scroll_bars[0] = h;
            });
            (void)s.m_bridge.update_window_scrollbar(hwnd, 1, v, true);
            (void)s.m_bridge.update_window_scrollbar(hwnd, 0, h, true);
            if (want == sty) return;
            if (s.m_window_pos_hook) s.m_window_pos_hook(hwnd, 0, 0, 0, 0, 0x37);
            invalidate_layout();
        }
    }
    void invalidate() {
        if (s.m_paint_mgr) (void)s.m_paint_mgr->invalidate_rect(static_cast<u64>(hwnd), nullptr, true);
    }

    // ---- Selection -----------------------------------------------------------------
    void set_selection(i32 anchor, i32 active, bool scroll = true) {
        const i32 n = len();
        anchor = std::clamp(anchor, 0, n);
        active = std::clamp(active, 0, n);
        if (anchor != st.anchor || active != st.active) st.insertion_cf.reset();
        st.anchor = anchor;
        st.active = active;
        st.caret_x = -1;
        if (scroll && st.focused) scroll_caret_into_view();
        invalidate();
        notify_selchange();
    }
    /// EM_SETSEL / EM_EXSETSEL ranges: start -1 removes the selection (the
    /// caret goes to the end of it), start 0 / end -1 selects all.
    void set_range(i32 a, i32 b) {
        const i32 n = len();
        if (a < 0) {
            const i32 c = sel_max();
            set_selection(c, c);
            return;
        }
        if (b < 0 || b > n) b = n;
        a = std::min(a, n);
        set_selection(std::min(a, b), std::max(a, b));
    }

    // ---- Editing --------------------------------------------------------------------
    /// The format text typed at the selection gets.
    CharFormat insertion_format() {
        if (st.insertion_cf) return *st.insertion_cf;
        const i32 a = sel_min();
        CharFormat cf;
        if (a > 0 && st.doc.at(a - 1) != u'\r') cf = st.doc.char_format(a - 1);
        else cf = st.doc.char_format(std::min(a, len()));
        // Typing after a link does not extend it.
        cf.effects &= ~(re::CFE_LINKPROTECTED | re::CFE_HIDDEN);
        if (st.url.flags) cf.effects &= ~re::CFE_LINK;
        return cf;
    }
    void clear_undo() {
        st.undo.clear();
        st.redo.clear();
        st.typing_group = false;
    }
    /// Replace [a, b) by @p f; records undo when @p uid != 0.
    i32 replace_range(i32 a, i32 b, const Fragment& f, u32 uid, bool whole = false) {
        RichEditUndo u;
        u.at = a;
        u.removed = st.doc.slice(a, b);
        u.inserted = static_cast<i32>(f.text.size());
        u.sel_min = sel_min();
        u.sel_max = sel_max();
        u.uid = uid;
        const i32 end = st.doc.replace(a, b, f, whole);
        if (uid != 0 && st.undo_limit > 0) {
            const bool merge = uid == re::UID_TYPING && st.typing_group && !st.undo.empty() &&
                               st.undo.back().uid == re::UID_TYPING &&
                               st.undo.back().at + st.undo.back().inserted == a && u.removed.text.empty();
            if (merge) st.undo.back().inserted += u.inserted;
            else st.undo.push_back(std::move(u));
            st.typing_group = uid == re::UID_TYPING;
            while (static_cast<i32>(st.undo.size()) > st.undo_limit) st.undo.erase(st.undo.begin());
            st.redo.clear();
        } else if (uid == 0) {
            clear_undo();
        }
        return end;
    }
    void after_change(bool notify_change = true) {
        if (st.url.flags) (void)richedit::detect_links(st.doc, st.url);
        invalidate_layout();
        st.anchor = std::clamp(st.anchor, 0, len());
        st.active = std::clamp(st.active, 0, len());
        if (style() & WS_VISIBLE_) command(re::EN_UPDATE);
        update_scrollbars();
        invalidate();
        request_resize(false);
        if (notify_change && (st.event_mask & re::ENM_CHANGE)) command(re::EN_CHANGE);
    }
    /// Typing, pasting and EM_REPLACESEL: limited by the text limit.
    bool insert_text(std::u16string text, u32 uid, bool limited, u32 msg = 0, u64 wp = 0, u64 lp = 0) {
        const i32 a = sel_min(), b = sel_max();
        if (!protected_ok(a, b, msg, wp, lp)) return false;
        if (!multiline()) {
            const usize cr = text.find_first_of(u"\r\n");
            if (cr != std::u16string::npos) text.resize(cr);
        }
        Fragment f = richedit::plain_fragment(text, insertion_format(), st.doc.para_format(a), text_crlf());
        if (limited) {
            const i64 room = static_cast<i64>(st.limit) - (len() - (b - a));
            if (room < static_cast<i64>(f.text.size())) {
                const usize keep = static_cast<usize>(std::max<i64>(0, room));
                if (keep == 0 && !f.text.empty()) {
                    command(re::EN_MAXTEXT);
                    return false;
                }
                f = richedit::plain_fragment(std::u16string_view(f.text).substr(0, keep), insertion_format(),
                                             st.doc.para_format(a), false);
                command(re::EN_MAXTEXT);
            }
        }
        if (f.text.empty() && a == b) return false;
        const i32 end = replace_range(a, b, f, uid);
        st.anchor = st.active = end;
        st.modified = true;
        notify_selchange();
        after_change();
        scroll_caret_into_view();
        return true;
    }
    bool delete_range(i32 a, i32 b, u32 uid, u32 msg = 0, u64 wp = 0, u64 lp = 0) {
        a = std::clamp(a, 0, len());
        b = std::clamp(b, a, len());
        if (a == b) return false;
        if (!protected_ok(a, b, msg, wp, lp)) return false;
        (void)replace_range(a, b, Fragment{}, uid);
        st.typing_group = false;
        st.anchor = st.active = a;
        st.modified = true;
        notify_selchange();
        after_change();
        scroll_caret_into_view();
        return true;
    }
    bool undo_step(bool redo) {
        auto& from = redo ? st.redo : st.undo;
        auto& to = redo ? st.undo : st.redo;
        if (from.empty()) return false;
        RichEditUndo u = std::move(from.back());
        from.pop_back();
        RichEditUndo inv;
        inv.at = u.at;
        inv.removed = st.doc.slice(u.at, u.at + u.inserted);
        inv.inserted = static_cast<i32>(u.removed.text.size());
        inv.sel_min = sel_min();
        inv.sel_max = sel_max();
        inv.uid = u.uid;
        (void)st.doc.replace(u.at, u.at + u.inserted, u.removed);
        to.push_back(std::move(inv));
        st.typing_group = false;
        st.anchor = u.sel_min;
        st.active = u.sel_max;
        st.modified = true;
        notify_selchange();
        after_change();
        return true;
    }
    void replace_all(const Fragment& f, bool keep_undo) {
        if (keep_undo) (void)replace_range(0, len(), f, re::UID_UNKNOWN, true);
        else {
            (void)st.doc.replace(0, len(), f, true);
            clear_undo();
        }
        st.anchor = st.active = 0;
        st.scroll_x = st.scroll_y = 0;
        st.insertion_cf.reset();
    }

    // ---- Clipboard ----------------------------------------------------------------
    void copy() {
        if (sel_max() == sel_min() || st.password) return;
        const std::u16string text = richedit::text_of(st.doc, sel_min(), sel_max(), text_crlf(), true);
        if (s.m_edit_clipboard_copy) (void)s.m_edit_clipboard_copy(m, hwnd, text);
        unimplemented("WM_COPY: the Rich Text Format clipboard format (plain text is placed)");
    }
    void paste() {
        if (readonly() || !s.m_edit_clipboard_text) return;
        auto text = s.m_edit_clipboard_text(m);
        if (!text) return;
        (void)insert_text(*text, re::UID_PASTE, true);
    }

    // ---- Formats in guest memory --------------------------------------------------------
    /// Read a CHARFORMAT / CHARFORMAT2 (A or W by cbSize); false for an
    /// invalid size.
    bool read_cf(GuestAddr p, CharFormat& out, u32& mask) {
        if (p == 0) return false;
        const u32 cb = m.read_u32(p).value_or(0);
        const auto cfa = re::CHARFORMATA::at(x64);
        const auto cfw = re::CHARFORMATW::at(x64);
        const auto c2a = re::CHARFORMAT2A::at(x64);
        const auto c2w = re::CHARFORMAT2W::at(x64);
        const bool w = cb == cfw.size || cb == c2w.size;
        const bool two = cb == c2a.size || cb == c2w.size;
        if (!(cb == cfa.size || w || two)) return false;
        mask = m.read_u32(p + 4).value_or(0);
        if (!two) mask &= re::CFM_ALL;
        out.effects = m.read_u32(p + 8).value_or(0);
        out.height = read_i32(m, p + 12);
        out.offset = read_i32(m, p + 16);
        out.color = m.read_u32(p + 20).value_or(0);
        out.charset = m.read_u8(p + 24).value_or(0);
        out.pitch = m.read_u8(p + 25).value_or(0);
        if (w) out.face = read_guest_string(m, p + 26, false, 32);
        else out.face = read_guest_string(m, p + 26, true, 32);
        if (two) {
            const Cf2Tail Lw = w ? cf2_tail(c2w) : cf2_tail(c2a);
            out.weight = m.read_u16(p + Lw.wWeight).value_or(400);
            out.spacing = static_cast<i16>(m.read_u16(p + Lw.sSpacing).value_or(0));
            out.back = m.read_u32(p + Lw.crBackColor).value_or(0);
            out.lcid = m.read_u32(p + Lw.lcid).value_or(0);
            out.cookie = m.read_u32(p + Lw.dwCookie).value_or(0);
            out.style = static_cast<i16>(m.read_u16(p + Lw.sStyle).value_or(0));
            out.kerning = m.read_u16(p + Lw.wKerning).value_or(0);
            out.underline_type = m.read_u8(p + Lw.bUnderlineType).value_or(1);
            out.animation = m.read_u8(p + Lw.bAnimation).value_or(0);
            out.rev_author = m.read_u8(p + Lw.bRevAuthor).value_or(0);
            out.underline_color = m.read_u8(p + Lw.bUnderlineColor).value_or(0);
        } else {
            mask &= ~re::CFM_UNDERLINETYPE;
        }
        return true;
    }
    /// Write @p cf with @p mask into a CHARFORMAT(2)(A/W); returns the mask
    /// written (0 for an invalid size).
    u32 write_cf(GuestAddr p, const CharFormat& cf, u32 mask) {
        if (p == 0) return 0;
        const u32 cb = m.read_u32(p).value_or(0);
        const auto cfa = re::CHARFORMATA::at(x64);
        const auto cfw = re::CHARFORMATW::at(x64);
        const auto c2a = re::CHARFORMAT2A::at(x64);
        const auto c2w = re::CHARFORMAT2W::at(x64);
        const bool w = cb == cfw.size || cb == c2w.size;
        const bool two = cb == c2a.size || cb == c2w.size;
        if (!(cb == cfa.size || w || two)) return 0;
        if (!two) mask &= re::CFM_ALL;
        (void)m.write_u32(p + 4, mask);
        (void)m.write_u32(p + 8, cf.effects);
        (void)m.write_u32(p + 12, static_cast<u32>(cf.height));
        (void)m.write_u32(p + 16, static_cast<u32>(cf.offset));
        (void)m.write_u32(p + 20, cf.color);
        (void)m.write_u8(p + 24, cf.charset);
        (void)m.write_u8(p + 25, cf.pitch);
        if (w) (void)write_guest_string(m, p + 26, 32, cf.face, false);
        else (void)write_guest_string(m, p + 26, 32, cf.face, true);
        if (two) {
            const Cf2Tail L = w ? cf2_tail(c2w) : cf2_tail(c2a);
            (void)m.write_u16(p + L.wWeight, cf.weight);
            (void)m.write_u16(p + L.sSpacing, static_cast<u16>(cf.spacing));
            (void)m.write_u32(p + L.crBackColor, cf.back);
            (void)m.write_u32(p + L.lcid, cf.lcid);
            (void)m.write_u32(p + L.dwCookie, cf.cookie);
            (void)m.write_u16(p + L.sStyle, static_cast<u16>(cf.style));
            (void)m.write_u16(p + L.wKerning, cf.kerning);
            (void)m.write_u8(p + L.bUnderlineType, cf.underline_type);
            (void)m.write_u8(p + L.bAnimation, cf.animation);
            (void)m.write_u8(p + L.bRevAuthor, cf.rev_author);
            (void)m.write_u8(p + L.bUnderlineColor, cf.underline_color);
        }
        return mask;
    }
    bool read_pf(GuestAddr p, ParaFormat& out, u32& mask) {
        if (p == 0) return false;
        const u32 cb = m.read_u32(p).value_or(0);
        const auto L1 = re::PARAFORMAT::at(x64);
        const auto L2 = re::PARAFORMAT2::at(x64);
        if (cb != L1.size && cb != L2.size) return false;
        mask = m.read_u32(p + L1.dwMask).value_or(0);
        if (cb == L1.size) mask &= re::PFM_ALL | re::PFM_OFFSETINDENT;
        out.numbering = m.read_u16(p + L1.wNumbering).value_or(0);
        out.effects = m.read_u16(p + L1.wEffects).value_or(0);
        out.start_indent = read_i32(m, p + L1.dxStartIndent);
        out.right_indent = read_i32(m, p + L1.dxRightIndent);
        out.offset = read_i32(m, p + L1.dxOffset);
        out.alignment = m.read_u16(p + L1.wAlignment).value_or(1);
        const i32 tabs = std::clamp<i32>(static_cast<i16>(m.read_u16(p + L1.cTabCount).value_or(0)), 0,
                                         static_cast<i32>(re::MAX_TAB_STOPS));
        out.tabs.clear();
        for (i32 i = 0; i < tabs; ++i) out.tabs.push_back(read_i32(m, p + L1.rgxTabs + static_cast<u32>(i) * 4));
        if (cb == L2.size) {
            out.space_before = read_i32(m, p + L2.dySpaceBefore);
            out.space_after = read_i32(m, p + L2.dySpaceAfter);
            out.line_spacing = read_i32(m, p + L2.dyLineSpacing);
            out.style = static_cast<i16>(m.read_u16(p + L2.sStyle).value_or(0));
            out.line_spacing_rule = m.read_u8(p + L2.bLineSpacingRule).value_or(0);
            out.outline_level = m.read_u8(p + L2.bOutlineLevel).value_or(0);
            out.shading_weight = m.read_u16(p + L2.wShadingWeight).value_or(0);
            out.shading_style = m.read_u16(p + L2.wShadingStyle).value_or(0);
            out.numbering_start = m.read_u16(p + L2.wNumberingStart).value_or(0);
            out.numbering_style = m.read_u16(p + L2.wNumberingStyle).value_or(0);
            out.numbering_tab = m.read_u16(p + L2.wNumberingTab).value_or(0);
            out.border_space = m.read_u16(p + L2.wBorderSpace).value_or(0);
            out.border_width = m.read_u16(p + L2.wBorderWidth).value_or(0);
            out.borders = m.read_u16(p + L2.wBorders).value_or(0);
        }
        return true;
    }
    u32 write_pf(GuestAddr p, const ParaFormat& pf, u32 mask) {
        if (p == 0) return 0;
        const u32 cb = m.read_u32(p).value_or(0);
        const auto L1 = re::PARAFORMAT::at(x64);
        const auto L2 = re::PARAFORMAT2::at(x64);
        if (cb != L1.size && cb != L2.size) return 0;
        if (cb == L1.size) mask &= re::PFM_ALL;
        (void)m.write_u32(p + L1.dwMask, mask);
        (void)m.write_u16(p + L1.wNumbering, pf.numbering);
        (void)m.write_u16(p + L1.wEffects, pf.effects);
        (void)m.write_u32(p + L1.dxStartIndent, static_cast<u32>(pf.start_indent));
        (void)m.write_u32(p + L1.dxRightIndent, static_cast<u32>(pf.right_indent));
        (void)m.write_u32(p + L1.dxOffset, static_cast<u32>(pf.offset));
        (void)m.write_u16(p + L1.wAlignment, pf.alignment);
        (void)m.write_u16(p + L1.cTabCount, static_cast<u16>(pf.tabs.size()));
        for (u32 i = 0; i < re::MAX_TAB_STOPS; ++i)
            (void)m.write_u32(p + L1.rgxTabs + i * 4, i < pf.tabs.size() ? static_cast<u32>(pf.tabs[i]) : 0u);
        if (cb == L2.size) {
            (void)m.write_u32(p + L2.dySpaceBefore, static_cast<u32>(pf.space_before));
            (void)m.write_u32(p + L2.dySpaceAfter, static_cast<u32>(pf.space_after));
            (void)m.write_u32(p + L2.dyLineSpacing, static_cast<u32>(pf.line_spacing));
            (void)m.write_u16(p + L2.sStyle, static_cast<u16>(pf.style));
            (void)m.write_u8(p + L2.bLineSpacingRule, pf.line_spacing_rule);
            (void)m.write_u8(p + L2.bOutlineLevel, pf.outline_level);
            (void)m.write_u16(p + L2.wShadingWeight, pf.shading_weight);
            (void)m.write_u16(p + L2.wShadingStyle, pf.shading_style);
            (void)m.write_u16(p + L2.wNumberingStart, pf.numbering_start);
            (void)m.write_u16(p + L2.wNumberingStyle, pf.numbering_style);
            (void)m.write_u16(p + L2.wNumberingTab, pf.numbering_tab);
            (void)m.write_u16(p + L2.wBorderSpace, pf.border_space);
            (void)m.write_u16(p + L2.wBorderWidth, pf.border_width);
            (void)m.write_u16(p + L2.wBorders, pf.borders);
        }
        return mask;
    }

    // ---- Streams ----------------------------------------------------------------------
    /// EM_STREAMIN's bytes, read through the guest callback.
    std::vector<u8> read_stream(GuestAddr es, u32& error) {
        std::vector<u8> data;
        const auto L = re::EDITSTREAM::at(x64);
        const u64 cookie = read_ptr(m, es + L.dwCookie);
        const GuestAddr callback = static_cast<GuestAddr>(read_ptr(m, es + L.pfnCallback));
        error = 0;
        if (callback == 0 || !s.guest_call()) return data;
        ScratchFrame frame;
        constexpr u32 kChunk = 4096;
        const GuestAddr buf = scratch_alloc(m, kChunk + 16);
        if (!buf) return data;
        const GuestAddr pcb = buf + kChunk;
        for (;;) {
            (void)m.write_u32(pcb, 0);
            const u64 args[4] = {cookie, buf, kChunk, pcb};
            const u32 r = static_cast<u32>(s.guest_call()(callback, args, 4, x64));
            if (r != 0) { error = r; break; }
            const u32 got = std::min(m.read_u32(pcb).value_or(0), kChunk);
            if (got == 0) break;
            const usize at = data.size();
            data.resize(at + got);
            (void)m.memory().read_bytes(buf, data.data() + at, got);
            if (data.size() > 64u * 1024u * 1024u) { error = 8; break; }  // ERROR_NOT_ENOUGH_MEMORY
        }
        (void)m.write_u32(es + L.dwError, error);
        return data;
    }
    /// EM_STREAMOUT: hand @p bytes to the callback; returns the bytes taken.
    u64 write_stream(GuestAddr es, const std::string& bytes) {
        const auto L = re::EDITSTREAM::at(x64);
        const u64 cookie = read_ptr(m, es + L.dwCookie);
        const GuestAddr callback = static_cast<GuestAddr>(read_ptr(m, es + L.pfnCallback));
        u32 error = 0;
        u64 total = 0;
        if (callback != 0 && s.guest_call()) {
            ScratchFrame frame;
            constexpr u32 kChunk = 4096;
            const GuestAddr buf = scratch_alloc(m, kChunk + 16);
            if (buf) {
                const GuestAddr pcb = buf + kChunk;
                usize at = 0;
                while (at < bytes.size()) {
                    const u32 n = static_cast<u32>(std::min<usize>(kChunk, bytes.size() - at));
                    (void)m.memory().write_bytes(buf, reinterpret_cast<const u8*>(bytes.data() + at), n);
                    (void)m.write_u32(pcb, 0);
                    const u64 args[4] = {cookie, buf, n, pcb};
                    const u32 r = static_cast<u32>(s.guest_call()(callback, args, 4, x64));
                    if (r != 0) { error = r; break; }
                    const u32 took = std::min(m.read_u32(pcb).value_or(0), n);
                    total += took;
                    if (took == 0) break;
                    at += took;
                }
            }
        }
        (void)m.write_u32(es + L.dwError, error);
        return total;
    }
    std::u16string text_from_stream(const std::vector<u8>& data, u32 flags) {
        if (flags & re::SF_UNICODE) {
            std::u16string t(data.size() / 2, u'\0');
            for (usize i = 0; i + 1 < data.size(); i += 2) t[i / 2] = static_cast<char16_t>(data[i] | (data[i + 1] << 8));
            return t;
        }
        return from_bytes(data.data(), data.size(), stream_code_page(flags));
    }
    void log_rtf_unsupported(const richedit::RtfReadResult& r) {
        for (const auto& u : r.unsupported) {
            const std::string what = "EM_STREAMIN: " + u;
            unimplemented(what.c_str());
        }
    }
    u64 stream_in(u32 flags, GuestAddr es) {
        if (es == 0) return 0;
        u32 error = 0;
        const std::vector<u8> data = read_stream(es, error);
        const bool selection = (flags & re::SFF_SELECTION) != 0;
        const u32 kind = flags & 0xF;
        const bool rtf = kind == re::SF_RTF || kind == re::SF_RTFNOOBJS;
        if (flags & re::SFF_PLAINRTF) {
            // Language-specific keywords are the ones the reader ignores.
        }
        Fragment f;
        u64 result = 0;
        if (rtf) {
            const std::string_view bytes(reinterpret_cast<const char*>(data.data()), data.size());
            const u32 cp = (flags & re::SF_USECODEPAGE) ? (flags >> 16) : codepage::kCpAcp;
            const CharFormat base = selection ? insertion_format() : st.default_cf;
            const ParaFormat base_pf = selection ? st.doc.para_format(sel_min()) : st.default_pf;
            const auto r = richedit::read_rtf(bytes, base, base_pf, !selection,
                                              cp == codepage::kCpAcp ? codepage::ansi_code_page() : cp, f,
                                              st.doc.version1());
            log_rtf_unsupported(r);
            if (!r.ok) {
                if (error == 0) (void)m.write_u32(es + re::EDITSTREAM::at(x64).dwError, static_cast<u32>(r.error));
                if (!selection) {
                    replace_all(Fragment{}, false);
                    notify_selchange();
                    after_change();
                }
                return 0;
            }
            result = f.text.size();
        } else {
            const std::u16string t = text_from_stream(data, flags);
            result = t.size();
            f = richedit::plain_fragment(t, selection ? insertion_format() : st.default_cf,
                                         selection ? st.doc.para_format(sel_min()) : st.default_pf, text_crlf());
        }
        if (selection) {
            const i32 end = replace_range(sel_min(), sel_max(), f, re::UID_UNKNOWN);
            st.anchor = st.active = end;
        } else {
            // A full stream leaves the selection at 0,0 and the view at the
            // top (richedit_select_scroll_probe "text_focused").
            replace_all(f, false);
            st.last_sel_min = st.last_sel_max = -1;
        }
        notify_selchange();
        after_change();
        // SFF_SELECTION leaves the caret after the insertion, scrolled into
        // view while the control has the focus ("text_selection_focused").
        if (selection && st.focused) scroll_caret_into_view();
        return result;
    }
    u64 stream_out(u32 flags, GuestAddr es) {
        if (es == 0) return 0;
        const bool selection = (flags & re::SFF_SELECTION) != 0;
        const i32 a = selection ? sel_min() : 0;
        const i32 b = selection ? sel_max() : len();
        const u32 kind = flags & 0xF;
        std::string bytes;
        if (kind == re::SF_RTF || kind == re::SF_RTFNOOBJS) {
            richedit::RtfWriteOptions o;
            o.code_page = codepage::ansi_code_page();
            o.os_build = pe::kOsBuildNumber;
            o.utf8 = (flags & re::SF_USECODEPAGE) && (flags >> 16) == codepage::kCpUtf8;
            bytes = richedit::write_rtf(st.doc, a, selection ? b : len() + 1, o);
        } else {
            const std::u16string t = richedit::text_of(st.doc, a, b, text_crlf(), true);
            if (flags & re::SF_UNICODE) {
                bytes.resize(t.size() * 2);
                for (usize i = 0; i < t.size(); ++i) {
                    bytes[i * 2] = static_cast<char>(t[i] & 0xFF);
                    bytes[i * 2 + 1] = static_cast<char>(t[i] >> 8);
                }
            } else {
                bytes = to_bytes(t, stream_code_page(flags));
            }
        }
        return write_stream(es, bytes);
    }

    // ---- Painting ---------------------------------------------------------------------
    void paint(u64 hdc, const windowing::Rect& clip) {
        if (!s.m_gdi_manager || hdc == 0) return;
        ensure_layout();
        auto& gdi = *s.m_gdi_manager;
        const u32 dc = static_cast<u32>(hdc);
        const auto r = fmt_rect();
        const bool enabled = !(style() & WS_DISABLED_);
        const u32 bk = st.bk_system ? sys_colors::get(COLOR_WINDOW) : st.bk_color;
        (void)gdi.fill_rect_gdi(dc, clip.left, clip.top, clip.right, clip.bottom, bk);
        const bool show_sel = !st.hide_selection &&
                              (st.focused || (style() & ES_NOHIDESEL_)) && sel_max() > sel_min();
        const i32 smin = sel_min(), smax = sel_max();
        const i32 old_mode = gdi.set_bk_mode(dc, static_cast<i32>(TRANSPARENT_BK));
        const u32 old_text = gdi.set_text_color(dc, sys_colors::get(COLOR_WINDOWTEXT));
        const Document& d = st.doc;
        const std::u16string& text = d.text();
        ClipRect cr;
        cr.left = r.left;
        cr.top = r.top;
        cr.right = r.right;
        cr.bottom = r.bottom;
        cr.valid = true;
        i32 number_index = 0;
        u16 last_numbering = 0;
        for (const auto& L : st.lines) {
            const ParaFormat& pf = d.para_format(L.start);
            if (L.first_in_para) {
                number_index = (pf.numbering && pf.numbering == last_numbering) ? number_index + 1 : 0;
                last_numbering = pf.numbering;
            }
            const i32 top = r.top + L.y - st.scroll_y;
            if (top >= std::min(clip.bottom, r.bottom) || top + L.height <= std::max(clip.top, r.top)) continue;
            const i32 base = top + L.ascent;
            const i32 ox = r.left - st.scroll_x;
            if (L.first_in_para && pf.numbering) {
                const std::u16string num = number_text(pf, number_index);
                const CharFormat& cf = d.char_format(L.start);
                RichEditFont& f = font_for(cf);
                const u32 old = f.handle ? gdi.select_object(dc, f.handle) : 0;
                (void)gdi.set_text_color(dc, (cf.effects & re::CFE_AUTOCOLOR) ? sys_colors::get(COLOR_WINDOWTEXT) : cf.color);
                (void)gdi.ext_text_out(dc, ox + px(pf.start_indent), base - f.ascent, ETO_CLIPPED, &cr, num, nullptr, false);
                if (old) (void)gdi.select_object(dc, old);
            }
            // Segments of one format and selection state, split at tabs.
            i32 i = L.start;
            const i32 end = std::min(L.end, len());
            while (i < end) {
                const char16_t c = text[static_cast<usize>(i)];
                const u32 fi = d.char_format_index(i);
                const bool sel = show_sel && i >= smin && i < smax;
                i32 j = i + 1;
                if (c != u'\t' && !is_break(c)) {
                    while (j < end && d.char_format_index(j) == fi && (show_sel && j >= smin && j < smax) == sel) {
                        const char16_t cj = text[static_cast<usize>(j)];
                        if (cj == u'\t' || is_break(cj)) break;
                        ++j;
                    }
                }
                const CharFormat& cf = d.format_by_index(fi);
                const i32 x0 = ox + L.xs[static_cast<usize>(i - L.start)];
                const i32 x1 = ox + L.xs[static_cast<usize>(j - L.start)];
                if (cf.effects & re::CFE_HIDDEN) { i = j; continue; }
                if (sel) {
                    (void)gdi.fill_rect_gdi(dc, x0, top, std::max(x1, x0 + (c == u'\r' ? 4 : 0)), top + L.height,
                                            sys_colors::get(COLOR_HIGHLIGHT));
                } else if (!(cf.effects & re::CFE_AUTOBACKCOLOR)) {
                    (void)gdi.fill_rect_gdi(dc, x0, top, x1, top + L.height, cf.back);
                }
                if (c != u'\t' && !is_break(c)) {
                    RichEditFont& f = font_for(cf);
                    const u32 old = f.handle ? gdi.select_object(dc, f.handle) : 0;
                    u32 color = (cf.effects & re::CFE_AUTOCOLOR) ? sys_colors::get(COLOR_WINDOWTEXT) : cf.color;
                    if ((cf.effects & re::CFE_LINK) && (cf.effects & re::CFE_AUTOCOLOR)) color = kLinkColor;
                    if (!enabled || (cf.effects & re::CFE_DISABLED)) color = sys_colors::get(COLOR_GRAYTEXT);
                    if (sel) color = sys_colors::get(COLOR_HIGHLIGHTTEXT);
                    (void)gdi.set_text_color(dc, color);
                    std::u16string run = text.substr(static_cast<usize>(i), static_cast<usize>(j - i));
                    if (cf.effects & re::CFE_ALLCAPS)
                        for (auto& ch : run) ch = static_cast<char16_t>(std::towupper(ch));
                    if (st.password) for (auto& ch : run) ch = static_cast<char16_t>(st.password);
                    i32 off = px(cf.offset);
                    if (cf.effects & re::CFE_SUPERSCRIPT) off += f.ascent / 2;
                    if (cf.effects & re::CFE_SUBSCRIPT) off -= f.descent;
                    std::vector<i32> dx;
                    dx.reserve(run.size());
                    for (i32 k = i; k < j; ++k)
                        dx.push_back(L.xs[static_cast<usize>(k - L.start + 1)] - L.xs[static_cast<usize>(k - L.start)]);
                    (void)gdi.ext_text_out(dc, x0, base - f.ascent - off, ETO_CLIPPED, &cr, run, &dx, false);
                    if (old) (void)gdi.select_object(dc, old);
                }
                i = j;
            }
        }
        // The caret.
        if (st.focused && smin == smax && !readonly()) {
            const auto p = pos_of(st.active);
            const auto& L = st.lines[static_cast<usize>(line_of(st.active))];
            (void)gdi.fill_rect_gdi(dc, p.x, p.y, p.x + 1, p.y + L.height, sys_colors::get(COLOR_WINDOWTEXT));
        }
        (void)gdi.set_text_color(dc, old_text);
        (void)gdi.set_bk_mode(dc, old_mode);
    }

    // ---- Input ---------------------------------------------------------------------------
    bool key(u32 vk) { return s.m_key_state && (s.m_key_state(vk) & 0x8000) != 0; }
    void move_caret(i32 to, bool extend) {
        if (extend) set_selection(st.anchor, to);
        else set_selection(to, to);
    }
    i32 line_vertical(i32 from, i32 delta) {
        ensure_layout();
        const i32 li = line_of(from);
        const auto& L = st.lines[static_cast<usize>(li)];
        const i32 x = st.caret_x >= 0 ? st.caret_x : L.xs[static_cast<usize>(std::clamp(from - L.start, 0, static_cast<i32>(L.xs.size()) - 1))];
        const i32 target = std::clamp(li + delta, 0, static_cast<i32>(st.lines.size()) - 1);
        if (target == li) return delta < 0 ? 0 : len();
        const i32 cp = cp_in_line(target, x);
        st.caret_x = x;
        return cp;
    }
    void key_down(u32 vk, u64 lParam) {
        (void)lParam;
        const bool ctrl = key(VK_CONTROL), shift = key(VK_SHIFT);
        const i32 n = len();
        const i32 caret = st.active;
        const auto keep_x = [&](i32 cp) {
            const i32 saved = st.caret_x;
            move_caret(cp, shift);
            st.caret_x = saved;
        };
        switch (vk) {
        case VK_LEFT:
            if (!shift && sel_max() != sel_min()) { move_caret(sel_min(), false); return; }
            move_caret(ctrl ? richedit::word_break(st.doc, re::WB_MOVEWORDLEFT, caret) : std::max(0, caret - 1), shift);
            return;
        case VK_RIGHT:
            if (!shift && sel_max() != sel_min()) { move_caret(sel_max(), false); return; }
            move_caret(ctrl ? richedit::word_break(st.doc, re::WB_MOVEWORDRIGHT, caret) : std::min(n, caret + 1), shift);
            return;
        case VK_UP:
            if (ctrl) { move_caret(st.doc.paragraph_start(std::max(0, st.doc.paragraph_start(caret) == caret ? caret - 1 : caret)), shift); return; }
            keep_x(line_vertical(caret, -1));
            return;
        case VK_DOWN:
            if (ctrl) { move_caret(std::min(n, st.doc.paragraph_end(caret) + 1), shift); return; }
            keep_x(line_vertical(caret, 1));
            return;
        case VK_HOME:
            if (ctrl) { move_caret(0, shift); return; }
            ensure_layout();
            move_caret(st.lines[static_cast<usize>(line_of(caret))].start, shift);
            return;
        case VK_END: {
            if (ctrl) { move_caret(n, shift); return; }
            ensure_layout();
            const auto& L = st.lines[static_cast<usize>(line_of(caret))];
            move_caret(content_end(L), shift);
            return;
        }
        case VK_PRIOR: case VK_NEXT: {
            const i32 lines = page_lines() * (vk == VK_PRIOR ? -1 : 1);
            (void)scroll_lines(lines);
            keep_x(line_vertical(caret, lines));
            return;
        }
        case VK_DELETE:
            if (readonly()) return;
            if (shift && !ctrl) { copy(); (void)delete_range(sel_min(), sel_max(), re::UID_CUT); return; }
            if (sel_max() != sel_min()) { (void)delete_range(sel_min(), sel_max(), re::UID_DELETE); return; }
            (void)delete_range(caret, ctrl ? richedit::word_break(st.doc, re::WB_MOVEWORDRIGHT, caret) : caret + 1,
                               re::UID_DELETE, WM_KEYDOWN_, vk, lParam);
            return;
        case VK_INSERT:
            if (ctrl && !shift) { copy(); return; }
            if (shift && !ctrl) { paste(); return; }
            if (!ctrl && !shift) st.overwrite = !st.overwrite;
            return;
        case VK_CLEAR: case VK_NUMPAD5:
            if (ctrl) set_selection(0, n);
            return;
        default: break;
        }
        if (ctrl) {
            switch (vk) {
            case 'A': set_selection(0, n); return;
            case 'C': copy(); return;
            case 'X': if (!readonly()) { copy(); (void)delete_range(sel_min(), sel_max(), re::UID_CUT); } return;
            case 'V': paste(); return;
            case 'Z': if (!readonly()) (void)undo_step(false); return;
            case 'Y': if (!readonly()) (void)undo_step(true); return;
            case 'E': case 'J': case 'R': case 'L': {
                if (readonly() || shift) return;
                ParaFormat pf;
                pf.alignment = static_cast<u16>(vk == 'E' ? re::PFA_CENTER : vk == 'J' ? re::PFA_JUSTIFY
                                                 : vk == 'R' ? re::PFA_RIGHT : re::PFA_LEFT);
                st.doc.set_para_format(sel_min(), sel_max(), pf, re::PFM_ALIGNMENT);
                st.modified = true;
                after_change();
                return;
            }
            case '1': case '2': case '5': {
                if (readonly()) return;
                ParaFormat pf;
                pf.line_spacing_rule = static_cast<u8>(vk == '1' ? 0 : vk == '2' ? 2 : 1);
                st.doc.set_para_format(sel_min(), sel_max(), pf, re::PFM_LINESPACING);
                st.modified = true;
                after_change();
                return;
            }
            default:
                unimplemented("shortcut keys: accents, smart quotes, Alt+X, font size and bullet cycling");
                return;
            }
        }
    }
    void char_input(u32 c, u64 wp, u64 lp) {
        if (key(VK_CONTROL) && !key(VK_MENU) && c != u'\t' && c != 0x7F) return;  // shortcuts come as WM_KEYDOWN
        if (readonly()) return;
        if (c == VK_BACK || c == 0x7F) {
            if (sel_max() != sel_min()) { (void)delete_range(sel_min(), sel_max(), re::UID_DELETE, WM_CHAR_, wp, lp); return; }
            const i32 caret = st.active;
            const i32 from = c == 0x7F ? richedit::word_break(st.doc, re::WB_MOVEWORDLEFT, caret) : caret - 1;
            (void)delete_range(std::max(0, from), caret, re::UID_TYPING, WM_CHAR_, wp, lp);
            return;
        }
        if (c == VK_ESCAPE) return;
        if (c == u'\r' || c == u'\n') {
            if (!multiline()) return;
            (void)insert_text(st.doc.version1() ? u"\r\n" : u"\r", re::UID_TYPING, true, WM_CHAR_, wp, lp);
            return;
        }
        if (c == u'\t') {
            if (!multiline()) return;
        } else if (c < 0x20) {
            return;
        }
        std::u16string t;
        if (c >= 0x10000) {
            t.push_back(static_cast<char16_t>(0xD800 + ((c - 0x10000) >> 10)));
            t.push_back(static_cast<char16_t>(0xDC00 + ((c - 0x10000) & 0x3FF)));
        } else {
            t.push_back(static_cast<char16_t>(c));
        }
        if (st.overwrite && sel_min() == sel_max() && st.active < len() && st.doc.at(st.active) != u'\r')
            st.anchor = st.active + 1;
        (void)insert_text(t, re::UID_TYPING, true, WM_CHAR_, wp, lp);
    }
    void button_down(windowing::Point pt, u64 wp, bool dbl) {
        if (s.m_focus_hook && !(s.m_focus_query && s.m_focus_query() == hwnd)) s.m_focus_hook(hwnd);
        const auto r = fmt_rect();
        const bool selbar = (style() & re::ES_SELECTIONBAR) && pt.x < r.left;
        const i32 cp = cp_from_client(pt.x, pt.y);
        if (dbl) {
            std::pair<i32, i32> w;
            if (auto lr = richedit::link_range(st.doc, std::min(cp, std::max(0, len() - 1)))) w = *lr;
            else w = richedit::word_at(st.doc, cp);
            st.select_unit = 1;
            st.select_origin_a = w.first;
            st.select_origin_b = w.second;
            set_selection(w.first, w.second);
        } else if (selbar) {
            ensure_layout();
            const auto& L = st.lines[static_cast<usize>(line_of(cp))];
            st.select_unit = 2;
            st.select_origin_a = L.start;
            st.select_origin_b = std::min(L.end, len());
            set_selection(L.start, std::min(L.end, len()));
        } else if (wp & MK_SHIFT) {
            st.select_unit = 0;
            set_selection(st.anchor, cp);
        } else {
            st.select_unit = 0;
            st.select_origin_a = st.select_origin_b = cp;
            set_selection(cp, cp);
        }
        st.selecting = true;
        if (s.m_capture_hook) s.m_capture_hook(hwnd);
    }
    void drag(windowing::Point pt) {
        if (!st.selecting) return;
        const auto r = fmt_rect();
        if (pt.y < r.top) (void)scroll_lines(-1);
        else if (pt.y >= r.bottom) (void)scroll_lines(1);
        const i32 cp = cp_from_client(pt.x, std::clamp(pt.y, r.top, std::max(r.top, r.bottom - 1)));
        if (st.select_unit == 0) {
            set_selection(st.select_origin_a, cp, true);
            return;
        }
        std::pair<i32, i32> w;
        if (st.select_unit == 1) w = richedit::word_at(st.doc, cp);
        else {
            const auto& L = st.lines[static_cast<usize>(line_of(cp))];
            w = {L.start, std::min(L.end, len())};
        }
        if (w.first < st.select_origin_a) set_selection(st.select_origin_b, w.first);
        else set_selection(st.select_origin_a, std::max(w.second, st.select_origin_b));
    }
    void button_up() {
        if (!st.selecting) return;
        st.selecting = false;
        if (s.m_capture_hook && s.m_hwnd_mgr.get_capture() == hwnd) s.m_capture_hook(windowing::NULL_HWND);
    }
    windowing::Point cursor_client() {
        if (!s.m_cursor_query) return {-1, -1};
        const auto screen = s.m_cursor_query();
        const auto origin = client_origin_to_desktop(s.m_hwnd_mgr, hwnd);
        return {screen.x - origin.x, screen.y - origin.y};
    }

    // ---- Setup -----------------------------------------------------------------------------
    void prepare() {
        if (st.initialized) return;
        st.initialized = true;
        auto* w = win();
        if (!w) return;
        const std::wstring cls = w->control_class_name();
        std::wstring lower(cls);
        for (auto& ch : lower) ch = static_cast<wchar_t>(std::towlower(ch));
        st.unicode = lower != L"richedit20a" && lower != L"richedit";
        st.version1 = lower == L"richedit";
        st.doc.set_version1(st.version1);
        if (lower != L"richedit50w") {
            // Riched20.dll / Riched32.dll classes (richedit_classes_probe):
            // the bold System font, language options 0x82 (0x02 for 1.0),
            // EM_GETMARGINS 0 (the formatting rectangle keeps its inset),
            // no CFM_COOKIE in EM_GETCHARFORMAT's mask.
            st.default_cf.face = u"System";
            st.default_cf.effects |= re::CFE_BOLD;
            st.default_cf.weight = 700;
            st.default_cf.pitch = 0x22;
            st.lang_options = st.version1 ? 0x02u : 0x82u;
            st.report_margins = false;
            st.cf_mask = re::CFM_ALL2 & ~re::CFM_COOKIE;
        }
        if (st.version1) {
            // Rich Edit 1.0: single-level undo (text mode 0x26) and
            // ES_AUTOVSCROLL added to a multiline control's style.
            st.text_mode = re::TM_RICHTEXT | re::TM_SINGLELEVELUNDO | re::TM_MULTICODEPAGE;
            st.undo_limit = 1;
            if (w->style & ES_MULTILINE_) {
                (void)s.m_hwnd_mgr.update_geometry(hwnd, [](windowing::WindowData& d) { d.style |= 0x40u; });
            }
        }
        st.wants_vbar = (w->style & WS_VSCROLL_) != 0;
        st.wants_hbar = (w->style & WS_HSCROLL_) != 0;
        if (w->style & ES_CENTER_) st.default_pf.alignment = static_cast<u16>(re::PFA_CENTER);
        else if (w->style & ES_RIGHT_) st.default_pf.alignment = static_cast<u16>(re::PFA_RIGHT);
        if ((w->style & ES_PASSWORD_) && !(w->style & ES_MULTILINE_)) st.password = u'*';
        if (w->style & re::ES_VERTICAL) unimplemented("ES_VERTICAL vertical text (laid out horizontally)");
        if (w->style & re::ES_SUNKEN) unimplemented("ES_SUNKEN border (not drawn)");
        st.doc.clear(st.default_cf, st.default_pf);
        // The window text is the initial text (measured: a superclass created
        // with "init text" reads it back).
        if (!w->title.empty()) {
            std::u16string t;
            for (wchar_t ch : w->title) {
                const u32 v = static_cast<u32>(ch);
                if (v >= 0x10000) {
                    t.push_back(static_cast<char16_t>(0xD800 + ((v - 0x10000) >> 10)));
                    t.push_back(static_cast<char16_t>(0xDC00 + ((v - 0x10000) & 0x3FF)));
                } else {
                    t.push_back(static_cast<char16_t>(v));
                }
            }
            set_text_value(t);
        }
        invalidate_layout();
        update_scrollbars();
    }
    /// WM_SETTEXT's content: RTF when it starts with {\rtf, else plain text.
    void set_text_value(const std::u16string& t) {
        Fragment f;
        bool rtf = t.size() >= 5 && t.compare(0, 5, u"{\\rtf") == 0;
        if (rtf) {
            std::string bytes;
            for (char16_t c : t) bytes.push_back(c < 0x100 ? static_cast<char>(c) : '?');
            const auto r = richedit::read_rtf(bytes, st.default_cf, st.default_pf, true, codepage::ansi_code_page(), f,
                                              st.doc.version1());
            log_rtf_unsupported(r);
            rtf = r.ok;
        }
        if (!rtf) {
            std::u16string body = t;
            if (!multiline()) {
                const usize cr = body.find_first_of(u"\r\n");
                if (cr != std::u16string::npos) body.resize(cr);
            }
            f = richedit::plain_fragment(body, st.default_cf, st.default_pf, text_crlf());
        }
        replace_all(f, false);
    }
    /// WM_SETFONT and SCF_DEFAULT: a new default format; text in the old
    /// default format follows it.
    void set_default_format(const CharFormat& cf) {
        const CharFormat old = st.default_cf;
        st.default_cf = cf;
        st.doc.map_formats([&](CharFormat& c) {
            if (c == old) c = cf;
        });
        if (st.text_mode & re::TM_PLAINTEXT) {
            st.doc.map_formats([&](CharFormat& c) { c = cf; });
        }
        drop_fonts();
        invalidate_layout();
        update_scrollbars();
        invalidate();
    }
    CharFormat format_from_font(u64 font) {
        CharFormat cf = st.default_cf;
        const auto* info = GdiManager::lookup_font(static_cast<u32>(font));
        if (!info) return cf;
        cf.face = info->face_name;
        // lfHeight < 0 is the character height; > 0 the cell height, whose
        // internal leading is not part of the character (Learn LOGFONT).
        i32 h = info->height;
        if (h < 0) {
            h = -h;
        } else if (h > 0 && s.m_gdi_manager) {
            auto& gdi = *s.m_gdi_manager;
            const u32 dc = gdi.create_compatible_dc(0);
            if (dc) {
                const u32 old = gdi.select_object(dc, static_cast<u32>(font));
                u8 tm[60] = {};
                if (gdi.text_metrics_bytes(dc, true, tm)) {
                    i32 height = 0, internal = 0;
                    std::memcpy(&height, tm, 4);
                    std::memcpy(&internal, tm + 12, 4);
                    if (height > internal) h = height - internal;
                }
                if (old) (void)gdi.select_object(dc, old);
                (void)gdi.delete_dc(dc);
            }
        }
        if (h > 0) cf.height = h * 1440 / 96;
        cf.weight = static_cast<u16>(info->lf_weight ? info->lf_weight : 400);
        cf.effects = (cf.effects & ~(re::CFE_BOLD | re::CFE_ITALIC | re::CFE_UNDERLINE | re::CFE_STRIKEOUT)) |
                     (cf.weight >= 600 ? re::CFE_BOLD : 0u) | (info->italic ? re::CFE_ITALIC : 0u) |
                     (info->underline ? re::CFE_UNDERLINE : 0u) | (info->strike_out ? re::CFE_STRIKEOUT : 0u);
        cf.charset = info->char_set;
        cf.pitch = info->pitch_and_family;
        return cf;
    }
    u32 options() {
        const u32 sty = style();
        u32 o = 0;
        const u32 kMap[] = {re::ECO_AUTOVSCROLL, re::ECO_AUTOHSCROLL, re::ECO_NOHIDESEL, re::ECO_READONLY,
                            re::ECO_WANTRETURN, re::ECO_SAVESEL, re::ECO_SELECTIONBAR, re::ECO_VERTICAL};
        for (u32 bit : kMap)
            if (sty & bit) o |= bit;   // each ECO_* is its ES_* style bit
        if (st.auto_word_select) o |= re::ECO_AUTOWORDSELECTION;
        // Measured on every class: a multiline control reports
        // ECO_AUTOVSCROLL without the style bit (richedit_classes_probe).
        if (sty & ES_MULTILINE_) o |= re::ECO_AUTOVSCROLL;
        return o;
    }
    void set_style_bits(u32 clear, u32 set) {
        (void)s.m_hwnd_mgr.update_geometry(hwnd, [&](windowing::WindowData& d) { d.style = (d.style & ~clear) | set; });
        invalidate_layout();
        update_scrollbars();
        invalidate();
    }
};

// =============================================================================
// Dispatch
// =============================================================================

bool MessageSendManager::is_richedit_control(windowing::HWND hwnd) {
    auto* win = window_data(hwnd);
    if (!win) return false;
    return is_richedit_class(win->control_class_name());
}

bool MessageSendManager::dispatch_richedit_control(Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam,
                                                   u64 lParam, bool ansi) {
    if (!is_richedit_control(hwnd)) return false;
    // Messages a rich edit control leaves to DefWindowProc.
    switch (msg) {
    case 0x0081: /*WM_NCCREATE*/ case 0x0083: /*WM_NCCALCSIZE*/ case 0x0084: /*WM_NCHITTEST*/
    case 0x0085: /*WM_NCPAINT*/ case 0x0086: /*WM_NCACTIVATE*/ case 0x0046: /*WM_WINDOWPOSCHANGING*/
    case 0x0047: /*WM_WINDOWPOSCHANGED*/ case 0x0018: /*WM_SHOWWINDOW*/ case 0x0003: /*WM_MOVE*/
    case 0x007C: /*WM_STYLECHANGING*/ case WM_CONTEXTMENU_: case 0x0010: /*WM_CLOSE*/
    case 0x0021: /*WM_MOUSEACTIVATE*/ case 0x0024: /*WM_GETMINMAXINFO*/ case 0x0090: /*WM_UAHDESTROYWINDOW*/
    case 0x02A3: /*WM_MOUSELEAVE*/ case 0x0112: /*WM_SYSCOMMAND*/ case 0x0055: /*WM_NOTIFYFORMAT*/
    case 0x003D: /*WM_GETOBJECT*/ case 0x0127: case 0x0128: case 0x0129: /*WM_*UISTATE*/
        return false;
    default: break;
    }
    RichEditState* state = nullptr;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& slot = m_richedits[hwnd];
        if (!slot) slot = std::make_unique<RichEditState>();
        state = slot.get();
    }
    RichEditState& st = *state;
    RichEditCall c(*this, m, hwnd, st, ansi);
    if (msg != WM_NCDESTROY_ && msg != WM_DESTROY_) c.prepare();
    if (windowing::diag::win_diag() && msg >= WM_USER_)
        std::fprintf(stderr, "[richedit] msg=0x%x hwnd=0x%x wParam=0x%llx lParam=0x%llx\n", msg, hwnd,
                     static_cast<unsigned long long>(wParam), static_cast<unsigned long long>(lParam));
    const GuestAddr p = static_cast<GuestAddr>(lParam);
    const auto done = [&](u64 v) { m.set_return(v); return true; };
    const bool text_ansi = !st.unicode;
    const bool x64 = m.cpu_is_64bit();
    const i32 n = c.len();

    // EN_MSGFILTER first (the parent may change or drop the message).
    if ((msg >= WM_KEYDOWN_ && msg <= 0x0109) || (msg >= WM_MOUSEMOVE_ && msg <= WM_MOUSEHWHEEL_)) {
        u32 fmsg = msg;
        u64 fwp = wParam, flp = lParam;
        if (!c.msgfilter(fmsg, fwp, flp)) return done(0);
        msg = fmsg;
        wParam = fwp;
        lParam = flp;
    }

    switch (msg) {
    // ---- Window messages --------------------------------------------------------------
    case WM_CREATE_: return done(0);
    case WM_DESTROY_: return done(0);
    case WM_NCDESTROY_: {
        c.drop_fonts();
        std::lock_guard lock(m_control_state_mutex);
        m_richedits.erase(hwnd);
        return false;
    }
    case WM_PAINT_: {
        if (wParam != 0) {
            c.paint(wParam, {0, 0, c.cw(), c.ch()});
        } else if (m_paint_mgr) {
            PaintStruct ps{};
            const u64 dc = m_paint_mgr->begin_paint(static_cast<u64>(hwnd), ps);
            if (dc != 0) {
                c.paint(dc, {ps.rcPaint.left, ps.rcPaint.top, ps.rcPaint.right, ps.rcPaint.bottom});
                (void)m_paint_mgr->end_paint(static_cast<u64>(hwnd), ps);
            }
        }
        return done(0);
    }
    case WM_PRINTCLIENT_: c.paint(wParam, {0, 0, c.cw(), c.ch()}); return done(0);
    case WM_ERASEBKGND_: return done(1);
    case WM_SIZE_:
        c.invalidate_layout();
        c.update_scrollbars();
        c.invalidate();
        c.request_resize(false);
        return done(0);
    case WM_ENABLE_: c.invalidate(); return done(0);
    case WM_SETREDRAW_: if (wParam) c.invalidate(); return false;
    case WM_STYLECHANGED_:
        c.invalidate_layout();
        c.update_scrollbars();
        c.invalidate();
        return done(0);
    case WM_GETDLGCODE_: {
        // Measured 0x8F for a multiline control (read-only too).
        const u32 code = c.multiline() ? 0x8Fu : 0x89u;
        return done(code);
    }
    case WM_SETFOCUS_:
        st.focused = true;
        // Taking the focus brings the caret into view (richedit_select_scroll_probe
        // "refocus": a caret at 5000 set while unfocused scrolls on focus).
        c.scroll_caret_into_view();
        c.invalidate();
        c.command(re::EN_SETFOCUS);
        return done(0);
    case WM_KILLFOCUS_:
        st.focused = false;
        c.button_up();
        c.invalidate();
        c.command(re::EN_KILLFOCUS);
        return done(0);
    case WM_SETFONT_:
        st.font = wParam;
        if (wParam) c.set_default_format(c.format_from_font(wParam));
        if (windowing::diag::win_diag())
            std::fprintf(stderr, "[richedit] WM_SETFONT hwnd=0x%x font=0x%llx known=%d -> height=%d weight=%u\n", hwnd,
                         static_cast<unsigned long long>(wParam),
                         GdiManager::lookup_font(static_cast<u32>(wParam)) != nullptr, st.default_cf.height,
                         st.default_cf.weight);
        if (lParam) c.invalidate();
        return done(0);
    case WM_GETFONT_: return done(st.font);
    case WM_SETTEXT_: {
        const std::u16string t = read_guest_string(m, p, ansi);
        c.set_text_value(t);
        st.modified = false;
        c.notify_selchange();
        c.after_change();
        return done(1);
    }
    case WM_GETTEXT_: {
        if (wParam == 0 || p == 0) return done(0);
        const std::u16string t = richedit::text_of(st.doc, 0, n, c.text_crlf(), false);
        return done(write_guest_string(m, p, static_cast<i64>(wParam), t, ansi));
    }
    case WM_GETTEXTLENGTH_: {
        const std::u16string t = richedit::text_of(st.doc, 0, n, c.text_crlf(), false);
        if (ansi) return done(to_bytes(t, codepage::kCpAcp).size());
        return done(t.size());
    }
    case WM_SETCURSOR_: {
        if ((lParam & 0xFFFF) != HTCLIENT || static_cast<windowing::HWND>(wParam) != hwnd) return false;
        const auto pt = c.cursor_client();
        const i32 ch = c.char_under(pt.x, pt.y);
        if (ch >= 0 && (st.doc.char_format(ch).effects & re::CFE_LINK)) {
            if (c.notify_link(WM_SETCURSOR_, wParam, lParam, ch) != 0) return done(1);
            if (m_cursor_hook) m_cursor_hook(IDC_HAND);
            return done(1);
        }
        const auto r = c.fmt_rect();
        if (m_cursor_hook) m_cursor_hook(((c.style() & re::ES_SELECTIONBAR) && pt.x < r.left) ? IDC_ARROW : IDC_IBEAM);
        return done(1);
    }
    case WM_KEYDOWN_: c.key_down(static_cast<u32>(wParam), lParam); return done(0);
    case WM_KEYUP_: return done(0);
    case WM_CHAR_: {
        u32 ch = static_cast<u32>(wParam);
        if (ansi && ch >= 0x80) {
            const u8 b = static_cast<u8>(ch);
            const std::u16string t = from_bytes(&b, 1, codepage::kCpAcp);
            ch = t.empty() ? ch : t[0];
        }
        c.char_input(ch, wParam, lParam);
        return done(0);
    }
    case WM_UNICHAR_:
        if (wParam == 0xFFFF) return done(1);   // UNICODE_NOCHAR: the message is supported
        c.char_input(static_cast<u32>(wParam), wParam, lParam);
        return done(0);
    case WM_IME_CHAR_:
        c.char_input(static_cast<u32>(wParam & 0xFFFF), wParam, lParam);
        return done(0);
    case WM_SYSKEYDOWN_: case WM_SYSCHAR_: return false;
    case WM_LBUTTONDOWN_: case WM_LBUTTONDBLCLK_: {
        const auto pt = lparam_point(lParam);
        if (msg == WM_LBUTTONDOWN_ && m_focus_hook && !(m_focus_query && m_focus_query() == hwnd)) m_focus_hook(hwnd);
        const i32 ch = c.char_under(pt.x, pt.y);
        if (ch >= 0 && c.notify_link(msg, wParam, lParam, ch) != 0) return done(0);
        c.button_down(pt, wParam, msg == WM_LBUTTONDBLCLK_);
        return done(0);
    }
    case WM_MOUSEMOVE_: {
        const auto pt = lparam_point(lParam);
        const i32 ch = c.char_under(pt.x, pt.y);
        if (ch >= 0 && c.notify_link(msg, wParam, lParam, ch) != 0) return done(0);
        if (wParam & 0x1 /*MK_LBUTTON*/) c.drag(pt);
        return done(0);
    }
    case WM_LBUTTONUP_: {
        const auto pt = lparam_point(lParam);
        const i32 ch = c.char_under(pt.x, pt.y);
        c.button_up();
        if (ch >= 0 && c.notify_link(msg, wParam, lParam, ch) != 0) return done(0);
        return done(0);
    }
    case WM_RBUTTONDOWN_: case WM_RBUTTONUP_: case WM_RBUTTONDBLCLK_: {
        const auto pt = lparam_point(lParam);
        const i32 ch = c.char_under(pt.x, pt.y);
        if (ch >= 0 && c.notify_link(msg, wParam, lParam, ch) != 0) return done(0);
        if (msg == WM_RBUTTONDOWN_ && m_focus_hook && !(m_focus_query && m_focus_query() == hwnd)) m_focus_hook(hwnd);
        // Without an IRichEditOleCallback there is no menu; DefWindowProc
        // turns the button-up into WM_CONTEXTMENU.
        return msg == WM_RBUTTONUP_ ? false : done(0);
    }
    case WM_CAPTURECHANGED_:
        if (static_cast<windowing::HWND>(lParam) != hwnd) st.selecting = false;
        return done(0);
    case WM_MOUSEWHEEL_: {
        if (wParam & MK_CONTROL) {
            unimplemented("Ctrl+wheel zoom");
            return done(0);
        }
        st.wheel_delta += static_cast<i16>((wParam >> 16) & 0xFFFF);
        const i32 notches = st.wheel_delta / 120;
        st.wheel_delta -= notches * 120;
        if (notches) (void)c.scroll_lines(-notches * kWheelLines);
        return done(0);
    }
    case WM_MOUSEHWHEEL_: {
        const i32 d = static_cast<i16>((wParam >> 16) & 0xFFFF);
        c.hscroll(d > 0 ? SB_LINEDOWN : SB_LINEUP, 0);
        return done(0);
    }
    case WM_VSCROLL_: {
        const u32 code = static_cast<u32>(wParam & 0xFFFF);
        i32 track = static_cast<i32>((wParam >> 16) & 0xFFFF);
        if (auto* w = c.win(); w && (code == SB_THUMBTRACK || code == SB_THUMBPOSITION))
            track = code == SB_THUMBTRACK && w->scroll_bars[1].track_position ? w->scroll_bars[1].track_position : track;
        (void)c.vscroll(code, track);
        return done(0);
    }
    case WM_HSCROLL_: {
        const u32 code = static_cast<u32>(wParam & 0xFFFF);
        i32 track = static_cast<i32>((wParam >> 16) & 0xFFFF);
        c.hscroll(code, track);
        return done(0);
    }
    case WM_DROPFILES_:
        unimplemented("WM_DROPFILES / EN_DROPFILES: dropping files as OLE objects");
        return done(0);
    case WM_COPY_: c.copy(); return done(0);
    case WM_CUT_:
        if (!c.readonly()) { c.copy(); (void)c.delete_range(c.sel_min(), c.sel_max(), re::UID_CUT, msg, wParam, lParam); }
        return done(0);
    case WM_PASTE_: c.paste(); return done(0);
    case WM_CLEAR_:
        if (!c.readonly()) (void)c.delete_range(c.sel_min(), c.sel_max(), re::UID_DELETE, msg, wParam, lParam);
        return done(0);
    case WM_UNDO_: case re::EM_UNDO: return done(c.undo_step(false) ? 1 : 0);
    default: break;
    }
    if (msg < 0x00B0) return false;

    // ---- Edit-control messages a rich edit control supports --------------------------
    switch (msg) {
    case re::EM_GETSEL: {
        if (wParam) (void)m.write_u32(static_cast<GuestAddr>(wParam), static_cast<u32>(c.sel_min()));
        if (lParam) (void)m.write_u32(p, static_cast<u32>(c.sel_max()));
        if (c.sel_max() > 0xFFFF) return done(static_cast<u64>(-1) & (x64_mask(m)));
        return done((static_cast<u64>(c.sel_max()) << 16) | static_cast<u64>(c.sel_min()));
    }
    case re::EM_SETSEL:
        c.set_range(static_cast<i32>(wParam), static_cast<i32>(lParam));
        return done(0);
    case re::EM_GETRECT: {
        const auto r = c.fmt_rect();
        if (p) {
            (void)m.write_u32(p, static_cast<u32>(r.left));
            (void)m.write_u32(p + 4, static_cast<u32>(r.top));
            (void)m.write_u32(p + 8, static_cast<u32>(r.right));
            (void)m.write_u32(p + 12, static_cast<u32>(r.bottom));
        }
        return done(0);
    }
    case re::EM_SETRECT: case re::EM_SETRECTNP: {
        if (msg == re::EM_SETRECTNP) unimplemented("EM_SETRECTNP (Learn: not supported by rich edit; handled as EM_SETRECT)");
        if (p == 0) {
            st.rect_set = false;
        } else {
            windowing::Rect r{read_i32(m, p), read_i32(m, p + 4), read_i32(m, p + 8), read_i32(m, p + 12)};
            if (wParam == 1) {
                const auto cur = c.fmt_rect();
                r = {cur.left + r.left, cur.top + r.top, cur.right + r.right, cur.bottom + r.bottom};
            }
            st.rect = r;
            st.rect_set = true;
        }
        c.invalidate_layout();
        c.update_scrollbars();
        if (msg == re::EM_SETRECT) c.invalidate();
        return done(0);
    }
    case re::EM_SCROLL: {
        const u32 code = static_cast<u32>(wParam);
        if (code > SB_PAGEDOWN) return done(0);
        const u64 lines = c.vscroll(code, 0);
        return done((1ull << 16) | (lines & 0xFFFF));
    }
    case re::EM_LINESCROLL:
        if (static_cast<i32>(wParam) != 0) (void)c.set_scroll(st.scroll_x + static_cast<i32>(wParam) * std::max(1, c.font_for(st.default_cf).ave_width), st.scroll_y);
        (void)c.scroll_lines(static_cast<i32>(lParam));
        return done(1);
    case re::EM_SCROLLCARET: c.scroll_caret_into_view(); return done(0);
    case re::EM_GETMODIFY: return done(st.modified ? static_cast<u64>(-1) & x64_mask(m) : 0);
    case re::EM_SETMODIFY: st.modified = wParam != 0; return done(0);
    case re::EM_GETLINECOUNT: c.ensure_layout(); return done(std::max<usize>(1, st.lines.size()));
    case re::EM_LINEINDEX: {
        c.ensure_layout();
        i32 line = static_cast<i32>(wParam);
        if (line < 0) line = c.line_of(st.active);
        if (line >= static_cast<i32>(st.lines.size())) return done(static_cast<u64>(-1) & x64_mask(m));
        return done(static_cast<u64>(st.lines[static_cast<usize>(line)].start));
    }
    case re::EM_LINELENGTH: {
        c.ensure_layout();
        i32 cp = static_cast<i32>(wParam);
        if (cp < 0) {
            // The unselected characters on the selection's lines.
            const auto& a = st.lines[static_cast<usize>(c.line_of(c.sel_min()))];
            const auto& b = st.lines[static_cast<usize>(c.line_of(c.sel_max()))];
            const i32 be = c.content_end(b);
            return done(static_cast<u64>((c.sel_min() - a.start) + (be - c.sel_max())));
        }
        if (cp > n) return done(0);
        const auto& L = st.lines[static_cast<usize>(c.line_of(cp))];
        return done(static_cast<u64>(c.content_end(L) - L.start));
    }
    case re::EM_LINEFROMCHAR: {
        i32 cp = static_cast<i32>(wParam);
        if (cp < 0) cp = c.sel_min();
        return done(static_cast<u64>(c.line_of(cp)));
    }
    case re::EM_GETLINE: {
        c.ensure_layout();
        const i32 line = static_cast<i32>(wParam);
        if (p == 0 || line < 0 || line >= static_cast<i32>(st.lines.size())) return done(0);
        const u32 cap = m.read_u16(p).value_or(0);
        const auto& L = st.lines[static_cast<usize>(line)];
        const std::u16string t = st.doc.text().substr(static_cast<usize>(L.start), static_cast<usize>(L.end - L.start));
        return done(write_guest_string(m, p, cap, t, text_ansi, false));
    }
    case re::EM_REPLACESEL: {
        const std::u16string t = read_guest_string(m, p, text_ansi);
        if (wParam == 0) c.clear_undo();
        st.typing_group = false;
        (void)c.insert_text(t, wParam ? re::UID_UNKNOWN : 0, true, msg, wParam, lParam);
        return done(0);
    }
    case re::EM_LIMITTEXT: {
        const i32 v = static_cast<i32>(wParam);
        st.limit = v == 0 ? 65536 : v;
        return done(0);
    }
    case re::EM_CANUNDO: return done(st.undo.empty() ? 0 : 1);
    case re::EM_EMPTYUNDOBUFFER: c.clear_undo(); return done(0);
    case re::EM_GETFIRSTVISIBLELINE: return done(static_cast<u64>(c.first_visible()));
    case re::EM_SETREADONLY: {
        // A BOOL (32 bits); a change of the style clears the last error
        // (edit_readonly_probe{32,64}.expected, the rich edit classes).
        const bool want = static_cast<u32>(wParam) != 0;
        if (want != c.readonly()) {
            c.set_style_bits(ES_READONLY_, want ? ES_READONLY_ : 0u);
            set_last_error(0);
        }
        return done(1);
    }
    case re::EM_GETTHUMB: return done(static_cast<u64>(st.scroll_y));
    case re::EM_POSFROMCHAR: {
        // Rich Edit 2.0+: wParam = POINTL*, lParam = character.
        i32 cp = static_cast<i32>(lParam);
        if (cp < 0 || cp > n) cp = n;
        const auto pt = c.pos_of(cp);
        if (wParam >= 0x10000) {
            (void)m.write_u32(static_cast<GuestAddr>(wParam), static_cast<u32>(pt.x));
            (void)m.write_u32(static_cast<GuestAddr>(wParam) + 4, static_cast<u32>(pt.y));
            return done(0);
        }
        // An edit-style call (wParam = character): packed coordinates.
        const auto q = c.pos_of(std::clamp(static_cast<i32>(wParam), 0, n));
        return done((static_cast<u64>(static_cast<u16>(q.y)) << 16) | static_cast<u16>(q.x));
    }
    case re::EM_CHARFROMPOS: {
        if (p == 0) return done(0);
        const i32 x = read_i32(m, p), y = read_i32(m, p + 4);
        return done(static_cast<u64>(c.cp_from_client(x, y)));
    }
    case re::EM_SETMARGINS: {
        const u32 flags = static_cast<u32>(wParam);
        if (flags == re::EC_USEFONTINFO) {
            st.margin_left = st.margin_right = 1;
        } else {
            if (flags & re::EC_LEFTMARGIN) st.margin_left = static_cast<i16>(lParam & 0xFFFF);
            if (flags & re::EC_RIGHTMARGIN) st.margin_right = static_cast<i16>((lParam >> 16) & 0xFFFF);
        }
        c.invalidate_layout();
        c.update_scrollbars();
        c.invalidate();
        return done(0);
    }
    case re::EM_GETMARGINS:
        if (!st.report_margins) return done(0);
        return done((static_cast<u64>(static_cast<u16>(st.margin_right)) << 16) | static_cast<u16>(st.margin_left));
    case re::EM_GETLIMITTEXT: return done(static_cast<u64>(st.limit));
    case re::EM_SETPASSWORDCHAR: st.password = static_cast<u16>(wParam); c.invalidate_layout(); c.invalidate(); return done(0);
    case re::EM_GETPASSWORDCHAR: return done(st.password);
    case re::EM_SETTABSTOPS: {
        ParaFormat pf;
        const i32 count = static_cast<i32>(wParam);
        // Dialog template units: a quarter of the average character width
        // (Learn EM_SETTABSTOPS); no array means the default stops.
        const i32 ave = std::max(1, c.font_for(st.default_cf).ave_width);
        if (count == 1 && p) {
            const i32 every = read_i32(m, p) * ave / 4;
            for (i32 i = 1; i <= static_cast<i32>(re::MAX_TAB_STOPS); ++i) pf.tabs.push_back(every * i * 15);
        } else {
            for (i32 i = 0; i < std::min<i32>(count, static_cast<i32>(re::MAX_TAB_STOPS)); ++i)
                pf.tabs.push_back(read_i32(m, p + static_cast<u32>(i) * 4) * ave / 4 * 15);
        }
        st.doc.set_para_format(0, n, pf, re::PFM_TABSTOPS);
        c.invalidate_layout();
        c.invalidate();
        return done(1);
    }
    case re::EM_FMTLINES: case re::EM_GETHANDLE: case re::EM_SETHANDLE: case re::EM_GETIMESTATUS:
    case re::EM_SETIMESTATUS:
        // Learn "Unsupported Edit Control Functionality": not processed.
        return done(0);
    case re::EM_SETWORDBREAKPROC: case re::EM_GETWORDBREAKPROC:
        unimplemented("EM_SETWORDBREAKPROC / EM_GETWORDBREAKPROC: application word-break procedures");
        return done(0);
    case re::EM_ENABLEFEATURE: return false;
    default: break;
    }
    if (msg < WM_USER_) return false;

    // ---- Rich edit messages ---------------------------------------------------------------
    switch (msg) {
    case re::EM_CANPASTE: {
        if (c.readonly() || !m_edit_clipboard_text) return done(0);
        const u32 fmt = static_cast<u32>(wParam);
        if (fmt != 0 && fmt != 1 /*CF_TEXT*/ && fmt != 13 /*CF_UNICODETEXT*/ && fmt != 7 /*CF_OEMTEXT*/) return done(0);
        return done(m_edit_clipboard_text(m).has_value() ? 1 : 0);
    }
    case re::EM_EXGETSEL:
        if (p) {
            (void)m.write_u32(p, static_cast<u32>(c.sel_min()));
            (void)m.write_u32(p + 4, static_cast<u32>(c.sel_max()));
        }
        return done(0);
    case re::EM_EXLIMITTEXT: {
        const i32 v = static_cast<i32>(lParam);
        st.limit = v == 0 ? 65536 : v;
        return done(0);
    }
    case re::EM_EXLINEFROMCHAR: return done(static_cast<u64>(c.line_of(static_cast<i32>(lParam))));
    case re::EM_EXSETSEL: {
        if (p == 0) return done(static_cast<u64>(c.sel_max()));
        c.set_range(read_i32(m, p), read_i32(m, p + 4));
        return done(static_cast<u64>(c.sel_max()));
    }
    case re::EM_FINDTEXT: case re::EM_FINDTEXTW: case re::EM_FINDTEXTEX: case re::EM_FINDTEXTEXW: {
        if (p == 0) return done(static_cast<u64>(-1) & x64_mask(m));
        const bool wide = msg == re::EM_FINDTEXTW || msg == re::EM_FINDTEXTEXW;
        const bool ex = msg == re::EM_FINDTEXTEX || msg == re::EM_FINDTEXTEXW;
        const auto L = re::FINDTEXTEXW::at(x64);
        const i32 from = read_i32(m, p + L.chrg), to = read_i32(m, p + L.chrg + 4);
        const std::u16string what = read_guest_string(m, static_cast<GuestAddr>(read_ptr(m, p + L.lpstrText)), !wide);
        const u32 flags = static_cast<u32>(wParam);
        const bool down = (flags & re::FR_DOWN) != 0;
        if (flags & ~(re::FR_DOWN | re::FR_WHOLEWORD | re::FR_MATCHCASE))
            unimplemented("EM_FINDTEXT*: FR_MATCHDIAC / FR_MATCHKASHIDA / FR_MATCHALEFHAMZA (matched without them)");
        const auto hit = richedit::find_text(st.doc, from, to, what, down, (flags & re::FR_MATCHCASE) != 0,
                                             (flags & re::FR_WHOLEWORD) != 0);
        if (ex) {
            (void)m.write_u32(p + L.chrgText, hit ? static_cast<u32>(hit->first) : 0xFFFFFFFFu);
            (void)m.write_u32(p + L.chrgText + 4, hit ? static_cast<u32>(hit->second) : 0xFFFFFFFFu);
        }
        return done(hit ? static_cast<u64>(hit->first) : (static_cast<u64>(-1) & x64_mask(m)));
    }
    case re::EM_FINDWORDBREAK: return done(static_cast<u64>(richedit::word_break(st.doc, static_cast<u32>(wParam), static_cast<i32>(lParam))));
    case re::EM_FORMATRANGE: case re::EM_DISPLAYBAND:
        unimplemented("EM_FORMATRANGE / EM_DISPLAYBAND: formatting for a device (printing)");
        return done(0);
    case re::EM_GETAUTOURLDETECT: return done(st.url.flags);
    case re::EM_AUTOURLDETECT: {
        const u32 flags = static_cast<u32>(wParam);
        constexpr u32 kAll = 0x3F;   // AURL_ENABLEURL .. AURL_DISABLEMIXEDLGC
        if (flags & ~kAll) return done(E_INVALIDARG_);
        std::vector<std::u16string> schemes;
        if (p) {
            // char* or WCHAR*: the control detects the type.
            const bool wide = m.read_u8(p + 1).value_or(1) == 0;
            const std::u16string list = read_guest_string(m, p, !wide, 50 * 14);
            std::u16string cur;
            for (char16_t ch : list) {
                if (ch == u':') {
                    if (cur.empty() || cur.size() > 12) return done(E_INVALIDARG_);
                    schemes.push_back(cur);
                    cur.clear();
                } else {
                    const bool ok = (ch >= u'a' && ch <= u'z') || (ch >= u'A' && ch <= u'Z') ||
                                    (!cur.empty() && ((ch >= u'0' && ch <= u'9') || ch == u'.' || ch == u'+' || ch == u'-'));
                    if (!ok) return done(E_INVALIDARG_);
                    cur.push_back(ch);
                }
            }
            if (!cur.empty() || schemes.size() > 50) return done(E_INVALIDARG_);
        }
        if (flags & re::AURL_ENABLETELNO) unimplemented("EM_AUTOURLDETECT: AURL_ENABLETELNO telephone numbers (not detected)");
        if (flags & re::AURL_DISABLEMIXEDLGC) unimplemented("EM_AUTOURLDETECT: AURL_DISABLEMIXEDLGC script mixing check");
        st.url.flags = flags;
        st.url.schemes = std::move(schemes);
        if (richedit::detect_links(st.doc, st.url)) {
            c.invalidate_layout();
            c.invalidate();
        }
        return done(0);
    }
    case re::EM_GETBIDIOPTIONS: {
        const auto L = re::BIDIOPTIONS::at(x64);
        if (p && m.read_u32(p).value_or(0) == L.size) {
            (void)m.write_u16(p + L.wMask, 0xFFFF);
            (void)m.write_u16(p + L.wEffects, st.bidi_effects);
        }
        return done(0);
    }
    case re::EM_SETBIDIOPTIONS: {
        const auto L = re::BIDIOPTIONS::at(x64);
        if (p && m.read_u32(p).value_or(0) == L.size) {
            const u16 mask = m.read_u16(p + L.wMask).value_or(0);
            st.bidi_mask |= mask;
            st.bidi_effects = static_cast<u16>((st.bidi_effects & ~mask) | (m.read_u16(p + L.wEffects).value_or(0) & mask));
        }
        return done(0);
    }
    case re::EM_GETCHARFORMAT: {
        const u32 scope = static_cast<u32>(wParam);
        CharFormat cf;
        u32 mask = st.cf_mask;
        if (scope == re::SCF_DEFAULT) {
            cf = st.default_cf;
        } else if (c.sel_min() == c.sel_max()) {
            cf = c.insertion_format();
        } else {
            cf = st.doc.char_format(c.sel_min());
            for (i32 i = c.sel_min() + 1; i < c.sel_max(); ++i) mask &= richedit::char_format_agreement(cf, st.doc.char_format(i));
        }
        return done(c.write_cf(p, cf, mask));
    }
    case re::EM_SETCHARFORMAT: {
        CharFormat src;
        u32 mask = 0;
        if (!c.read_cf(p, src, mask)) return done(0);
        const u32 scope = static_cast<u32>(wParam);
        if (scope & (re::SCF_ASSOCIATEFONT | re::SCF_ASSOCIATEFONT2 | re::SCF_SMARTFONT | re::SCF_CHARREPFROMLCID)) {
            unimplemented("EM_SETCHARFORMAT: SCF_ASSOCIATEFONT / SCF_SMARTFONT / SCF_CHARREPFROMLCID");
            return done(0);
        }
        if (scope & re::SCF_ALL) {
            st.doc.set_char_format(0, n + 1, src, mask);
        } else if (scope & re::SCF_SELECTION) {
            i32 a = c.sel_min(), b = c.sel_max();
            if ((scope & re::SCF_WORD) && a == b) std::tie(a, b) = richedit::word_at(st.doc, a);
            if (st.text_mode & re::TM_PLAINTEXT) {
                st.doc.set_char_format(0, n + 1, src, mask);
            } else if (a == b) {
                CharFormat ins = c.insertion_format();
                richedit::apply_char_format(ins, src, mask);
                st.insertion_cf = ins;
                if (n == 0) st.doc.set_final_format(ins);
                return done(1);
            } else {
                st.doc.set_char_format(a, b, src, mask);
            }
        } else {
            CharFormat def = st.default_cf;
            richedit::apply_char_format(def, src, mask);
            c.set_default_format(def);
            return done(1);
        }
        c.drop_fonts();
        c.after_change(false);
        return done(1);
    }
    case re::EM_GETEVENTMASK: return done(st.event_mask);
    case re::EM_SETEVENTMASK: {
        const u32 old = st.event_mask;
        st.event_mask = static_cast<u32>(lParam);
        st.last_sel_min = c.sel_min();
        st.last_sel_max = c.sel_max();
        return done(old);
    }
    case re::EM_GETOLEINTERFACE:
        unimplemented("EM_GETOLEINTERFACE: IRichEditOle (COM interface of the control)");
        if (p) write_ptr(m, p, 0);
        return done(0);
    case re::EM_SETOLECALLBACK:
        unimplemented("EM_SETOLECALLBACK: IRichEditOleCallback (OLE objects, context menus)");
        return done(0);
    case re::EM_GETOPTIONS: return done(c.options());
    case re::EM_SETOPTIONS: {
        const u32 op = static_cast<u32>(wParam);
        const u32 val = static_cast<u32>(lParam);
        const u32 cur = c.options();
        u32 next = cur;
        switch (op) {
        case re::ECOOP_SET: next = val; break;
        case re::ECOOP_OR: next = cur | val; break;
        case re::ECOOP_AND: next = cur & val; break;
        case re::ECOOP_XOR: next = cur ^ val; break;
        default: return done(cur);
        }
        constexpr u32 kStyleOptions = 0x40 | 0x80 | 0x100 | 0x800 | 0x1000 | 0x8000 | 0x1000000 | 0x400000;
        if ((next ^ cur) & re::ECO_VERTICAL) unimplemented("ECO_VERTICAL vertical text");
        c.set_style_bits(kStyleOptions, next & kStyleOptions);
        st.auto_word_select = (next & re::ECO_AUTOWORDSELECTION) != 0;
        return done(c.options());
    }
    case re::EM_GETPARAFORMAT: {
        const i32 a = c.sel_min(), b = std::max(c.sel_max(), c.sel_min());
        const ParaFormat first = st.doc.para_format(a);
        u32 mask = re::PFM_ALL2;
        for (i32 i = st.doc.paragraph_end(a) + 1; i <= b && i <= n; i = st.doc.paragraph_end(i) + 1)
            mask &= richedit::para_format_agreement(first, st.doc.para_format(i)) |
                    ((richedit::para_format_agreement(first, st.doc.para_format(i)) & re::PFM_STARTINDENT) ? re::PFM_OFFSETINDENT : 0u);
        return done(c.write_pf(p, first, mask));
    }
    case re::EM_SETPARAFORMAT: {
        ParaFormat src;
        u32 mask = 0;
        if (!c.read_pf(p, src, mask)) return done(0);
        if (st.text_mode & re::TM_PLAINTEXT) st.doc.set_para_format(0, n, src, mask);
        else st.doc.set_para_format(c.sel_min(), c.sel_max(), src, mask);
        if (mask & re::PFM_TABLE) unimplemented("EM_SETPARAFORMAT: PFM_TABLE table rows");
        c.after_change(false);
        return done(1);
    }
    case re::EM_GETSELTEXT: {
        const std::u16string t = st.doc.text().substr(static_cast<usize>(c.sel_min()), static_cast<usize>(c.sel_max() - c.sel_min()));
        if (p == 0) return done(0);
        return done(write_guest_string(m, p, static_cast<i64>(t.size()) + 1, t, text_ansi));
    }
    case re::EM_GETTEXTRANGE: {
        if (p == 0) return done(0);
        const auto L = re::TEXTRANGEW::at(x64);
        i32 a = read_i32(m, p + L.chrg), b = read_i32(m, p + L.chrg + 4);
        if (b < 0) b = n;
        a = std::clamp(a, 0, n);
        b = std::clamp(b, a, n);
        const GuestAddr buf = static_cast<GuestAddr>(read_ptr(m, p + L.lpstrText));
        const std::u16string t = st.doc.text().substr(static_cast<usize>(a), static_cast<usize>(b - a));
        return done(write_guest_string(m, buf, static_cast<i64>(t.size()) * (text_ansi ? 2 : 1) + 1, t, text_ansi));
    }
    case re::EM_HIDESELECTION:
        st.hide_selection = wParam != 0;
        c.invalidate();
        return done(0);
    case re::EM_PASTESPECIAL: {
        const u32 fmt = static_cast<u32>(wParam);
        if (fmt == 0 || fmt == 1 || fmt == 13 || fmt == 7) {
            c.paste();
        } else {
            unimplemented("EM_PASTESPECIAL: clipboard formats other than text (RTF, objects)");
        }
        return done(0);
    }
    case re::EM_REQUESTRESIZE: c.request_resize(true); return done(0);
    case re::EM_SELECTIONTYPE: return done(c.selection_type());
    case re::EM_SETBKGNDCOLOR: {
        const u32 old = st.bk_system ? sys_colors::get(COLOR_WINDOW) : st.bk_color;
        st.bk_system = wParam != 0;
        if (!st.bk_system) st.bk_color = static_cast<u32>(lParam) & 0x00FFFFFFu;
        c.invalidate();
        return done(old);
    }
    case re::EM_SETTARGETDEVICE: {
        st.target_dc = wParam;
        st.target_width = static_cast<i32>(lParam);
        if (wParam != 0) unimplemented("EM_SETTARGETDEVICE: WYSIWYG formatting with a device's metrics (screen metrics used)");
        c.invalidate_layout();
        c.update_scrollbars();
        c.invalidate();
        return done(1);
    }
    case re::EM_STREAMIN: return done(c.stream_in(static_cast<u32>(wParam), p));
    case re::EM_STREAMOUT: return done(c.stream_out(static_cast<u32>(wParam), p));
    case re::EM_SETUNDOLIMIT: {
        st.undo_limit = std::max(0, static_cast<i32>(wParam));
        while (static_cast<i32>(st.undo.size()) > st.undo_limit) st.undo.erase(st.undo.begin());
        if (st.undo_limit == 0) c.clear_undo();
        return done(static_cast<u64>(st.undo_limit));
    }
    case re::EM_REDO: return done(c.undo_step(true) ? 1 : 0);
    case re::EM_CANREDO: return done(st.redo.empty() ? 0 : 1);
    case re::EM_GETUNDONAME: return done(st.undo.empty() ? 0 : st.undo.back().uid);
    case re::EM_GETREDONAME: return done(st.redo.empty() ? 0 : st.redo.back().uid);
    case re::EM_STOPGROUPTYPING: st.typing_group = false; return done(0);
    case re::EM_SETTEXTMODE: {
        if (n != 0) return done(E_UNEXPECTED_);
        u32 mode = st.text_mode;
        const u32 v = static_cast<u32>(wParam);
        if (v & (re::TM_PLAINTEXT | re::TM_RICHTEXT)) mode = (mode & ~(re::TM_PLAINTEXT | re::TM_RICHTEXT)) | (v & (re::TM_PLAINTEXT | re::TM_RICHTEXT));
        if (v & (re::TM_SINGLELEVELUNDO | re::TM_MULTILEVELUNDO)) mode = (mode & ~(re::TM_SINGLELEVELUNDO | re::TM_MULTILEVELUNDO)) | (v & (re::TM_SINGLELEVELUNDO | re::TM_MULTILEVELUNDO));
        if (v & (re::TM_SINGLECODEPAGE | re::TM_MULTICODEPAGE)) mode = (mode & ~(re::TM_SINGLECODEPAGE | re::TM_MULTICODEPAGE)) | (v & (re::TM_SINGLECODEPAGE | re::TM_MULTICODEPAGE));
        st.text_mode = mode;
        if (mode & re::TM_SINGLELEVELUNDO) st.undo_limit = 1;
        return done(0);
    }
    case re::EM_GETTEXTMODE: return done(st.text_mode);
    case re::EM_SETTEXTEX: {
        if (wParam == 0) return done(0);
        const auto L = re::SETTEXTEX::at(x64);
        const u32 flags = m.read_u32(static_cast<GuestAddr>(wParam) + L.flags).value_or(0);
        const u32 cpv = m.read_u32(static_cast<GuestAddr>(wParam) + L.codepage).value_or(0);
        const bool wide = cpv == 1200 || (flags & re::ST_UNICODE);
        std::u16string t;
        std::string bytes;
        if (p) {
            if (wide) t = read_guest_string(m, p, false);
            else {
                for (usize i = 0; i < 0x1000000; ++i) {
                    auto b = m.read_u8(p + i);
                    if (b.is_err() || b.value() == 0) break;
                    bytes.push_back(static_cast<char>(b.value()));
                }
                t = from_bytes(reinterpret_cast<const u8*>(bytes.data()), bytes.size(),
                               cpv == 0 ? codepage::kCpAcp : cpv);
            }
        }
        const bool selection = (flags & re::ST_SELECTION) != 0;
        const bool keep_undo = (flags & re::ST_KEEPUNDO) != 0;
        Fragment f;
        bool rtf = false;
        const std::string_view rtf_bytes = wide ? std::string_view{} : std::string_view(bytes);
        std::string wide_rtf;
        if (wide && t.size() >= 5 && t.compare(0, 5, u"{\\rtf") == 0) {
            for (char16_t ch : t) wide_rtf.push_back(ch < 0x100 ? static_cast<char>(ch) : '?');
        }
        const std::string_view src = wide ? std::string_view(wide_rtf) : rtf_bytes;
        if (richedit::looks_like_rtf(src)) {
            const auto r = richedit::read_rtf(src, selection ? c.insertion_format() : st.default_cf,
                                              selection ? st.doc.para_format(c.sel_min()) : st.default_pf, !selection,
                                              cpv == 0 || cpv == 1200 ? codepage::ansi_code_page() : cpv, f,
                                              st.doc.version1());
            c.log_rtf_unsupported(r);
            rtf = r.ok;
        }
        if (!rtf) f = richedit::plain_fragment(t, selection ? c.insertion_format() : st.default_cf,
                                               selection ? st.doc.para_format(c.sel_min()) : st.default_pf,
                                               c.text_crlf());
        if (selection) {
            const i32 end = c.replace_range(c.sel_min(), c.sel_max(), f, keep_undo ? re::UID_UNKNOWN : 0);
            st.anchor = st.active = end;
            c.notify_selchange();
            c.after_change();
            return done(f.text.size());
        }
        c.replace_all(f, keep_undo);
        if (!keep_undo) c.clear_undo();
        c.notify_selchange();
        c.after_change();
        return done(1);
    }
    case re::EM_GETTEXTEX: {
        if (wParam == 0 || p == 0) return done(0);
        const auto L = re::GETTEXTEX::at(x64);
        const GuestAddr g = static_cast<GuestAddr>(wParam);
        const u32 cb = m.read_u32(g + L.cb).value_or(0);
        const u32 flags = m.read_u32(g + L.flags).value_or(0);
        const u32 cpv = m.read_u32(g + L.codepage).value_or(1200);
        const GuestAddr def_char = static_cast<GuestAddr>(read_ptr(m, g + L.lpDefaultChar));
        const GuestAddr used_def = static_cast<GuestAddr>(read_ptr(m, g + L.lpUsedDefChar));
        const i32 a = (flags & re::GT_SELECTION) ? c.sel_min() : 0;
        const i32 b = (flags & re::GT_SELECTION) ? c.sel_max() : n;
        const std::u16string t = richedit::text_of(st.doc, a, b, (flags & re::GT_USECRLF) != 0 && c.text_crlf(), (flags & re::GT_NOHIDDENTEXT) != 0);
        if (cb == 0) return done(0);
        if (cpv == 1200) return done(write_guest_string(m, p, cb / 2, t, false));
        u8 dc = 0;
        const bool has_def = def_char && m.read_u8(def_char).is_ok();
        if (has_def) dc = m.read_u8(def_char).value_or('?');
        bool used = false;
        std::string out = to_bytes(t, cpv, has_def ? &dc : nullptr, used_def ? &used : nullptr);
        if (out.size() > cb - 1) out.resize(cb - 1);
        for (usize i = 0; i < out.size(); ++i) (void)m.write_u8(p + i, static_cast<u8>(out[i]));
        (void)m.write_u8(p + out.size(), 0);
        if (used_def) (void)m.write_u32(used_def, used ? 1u : 0u);
        return done(out.size());
    }
    case re::EM_GETTEXTLENGTHEX: {
        if (wParam == 0) return done(static_cast<u64>(E_INVALIDARG_));
        const auto L = re::GETTEXTLENGTHEX::at(x64);
        const u32 flags = m.read_u32(static_cast<GuestAddr>(wParam) + L.flags).value_or(0);
        const u32 cpv = m.read_u32(static_cast<GuestAddr>(wParam) + L.codepage).value_or(1200);
        if ((flags & re::GTL_NUMCHARS) && (flags & re::GTL_NUMBYTES)) return done(static_cast<u64>(E_INVALIDARG_));
        if ((flags & re::GTL_PRECISE) && (flags & re::GTL_CLOSE)) return done(static_cast<u64>(E_INVALIDARG_));
        const std::u16string t = richedit::text_of(st.doc, 0, n, (flags & re::GTL_USECRLF) != 0 && c.text_crlf(), false);
        // Measured: characters for GTL_DEFAULT and GTL_NUMCHARS; otherwise
        // the bytes of the code page (2 per unit for 1200).
        if (flags == re::GTL_DEFAULT || (flags & re::GTL_NUMCHARS)) return done(t.size());
        if (cpv == 1200) return done(t.size() * 2);
        return done(to_bytes(t, cpv).size());
    }
    case re::EM_SHOWSCROLLBAR: {
        const bool show = lParam != 0;
        const u32 bar = static_cast<u32>(wParam);
        if (bar == SB_VERT || bar == SB_BOTH) { st.show_vbar = show; if (show) st.wants_vbar = true; }
        if (bar == SB_HORZ || bar == SB_BOTH) { st.show_hbar = show; if (show) st.wants_hbar = true; }
        c.update_scrollbars();
        return done(0);
    }
    case re::EM_SETPALETTE: st.palette = wParam; c.invalidate(); return done(0);
    case re::EM_SETEDITSTYLE: {
        const u32 mask = lParam ? static_cast<u32>(lParam) : static_cast<u32>(wParam);
        const u32 v = static_cast<u32>(wParam) & ~re::SES_EMULATESYSEDIT;   // measured: not kept
        st.edit_style = (st.edit_style & ~mask) | (v & mask);
        if (v & mask & (re::SES_USECTF | re::SES_CTFALLOWEMBED | re::SES_CTFALLOWPROOFING | re::SES_CTFALLOWSMARTTAG))
            unimplemented("EM_SETEDITSTYLE: Text Services Framework (SES_USECTF ...)");
        if (v & mask & re::SES_BIDI) unimplemented("EM_SETEDITSTYLE: SES_BIDI bidirectional layout");
        return done(st.edit_style);
    }
    case re::EM_GETEDITSTYLE: return done(st.edit_style);
    case re::EM_SETEDITSTYLEEX: {
        const u32 mask = static_cast<u32>(lParam);
        st.edit_style_ex = (st.edit_style_ex & ~mask) | (static_cast<u32>(wParam) & mask);
        return done(st.edit_style_ex);
    }
    case re::EM_GETEDITSTYLEEX: return done(st.edit_style_ex);
    case re::EM_SETTYPOGRAPHYOPTIONS: {
        const u32 mask = static_cast<u32>(lParam);
        st.typography = (st.typography & ~mask) | (static_cast<u32>(wParam) & mask);
        return done(1);
    }
    case re::EM_GETTYPOGRAPHYOPTIONS: return done(st.typography);
    case re::EM_SETLANGOPTIONS: st.lang_options = static_cast<u32>(lParam); return done(1);
    case re::EM_GETLANGOPTIONS: return done(st.lang_options);
    case re::EM_GETIMECOMPMODE: return done(0);   // ICM_NOTOPEN: no IME is open
    case re::EM_ISIME: return done(0);            // the input locale is not East Asian
    case re::EM_GETIMEPROPERTY: return done(0);
    case re::EM_SETIMEMODEBIAS: st.ime_mode_bias = static_cast<u32>(lParam); return done(st.ime_mode_bias);
    case re::EM_GETIMEMODEBIAS: return done(st.ime_mode_bias);
    case re::EM_SETCTFMODEBIAS: st.ctf_mode_bias = static_cast<u32>(wParam); return done(st.ctf_mode_bias);
    case re::EM_GETCTFMODEBIAS: return done(st.ctf_mode_bias);
    case re::EM_GETCTFOPENSTATUS: return done(0);
    case re::EM_SETCTFOPENSTATUS:
        unimplemented("EM_SETCTFOPENSTATUS: Text Services Framework keyboard");
        return done(0);
    case re::EM_GETIMECOMPTEXT:
        // No IME composition is in progress.
        return done(0);
    case re::EM_RECONVERSION:
        unimplemented("EM_RECONVERSION: IME reconversion");
        return done(0);
    case re::EM_SETWORDWRAPMODE: { const u32 old = st.word_wrap_mode; st.word_wrap_mode = static_cast<u32>(wParam); return done(old); }
    case re::EM_GETWORDWRAPMODE: return done(st.word_wrap_mode);
    case re::EM_GETIMECOLOR: case re::EM_SETIMECOLOR: case re::EM_GETIMEOPTIONS: case re::EM_SETIMEOPTIONS:
    case re::EM_GETPUNCTUATION: case re::EM_SETPUNCTUATION: case re::EM_CONVPOSITION:
        // Learn: Asian-language Rich Edit 1.0 only; not supported by later versions.
        return done(0);
    case re::EM_SETPAGEROTATE: st.page_rotate = static_cast<u32>(wParam); return done(st.page_rotate);
    case re::EM_GETPAGEROTATE: return done(st.page_rotate);
    case re::EM_GETZOOM: {
        if (wParam) (void)m.write_u32(static_cast<GuestAddr>(wParam), static_cast<u32>(st.zoom_num));
        if (lParam) (void)m.write_u32(p, static_cast<u32>(st.zoom_den));
        return done(1);
    }
    case re::EM_SETZOOM: {
        const i32 num = static_cast<i32>(wParam), den = static_cast<i32>(lParam);
        if (!(num == 0 && den == 0)) {
            if (num <= 0 || den <= 0 || num > 64 * den || den > 64 * num) return done(0);
        }
        st.zoom_num = num;
        st.zoom_den = den;
        c.drop_fonts();
        c.invalidate_layout();
        c.update_scrollbars();
        c.invalidate();
        return done(1);
    }
    case re::EM_GETSCROLLPOS:
        if (p) {
            (void)m.write_u32(p, static_cast<u32>(st.scroll_x));
            (void)m.write_u32(p + 4, static_cast<u32>(st.scroll_y));
        }
        return done(1);
    case re::EM_SETSCROLLPOS:
        if (p) (void)c.set_scroll(read_i32(m, p), read_i32(m, p + 4));
        return done(1);
    case re::EM_SETFONTSIZE: {
        const i32 delta = static_cast<i32>(wParam);
        if (delta < -1637 || delta > 1638) return done(0);
        const i32 a = c.sel_min(), b = c.sel_max();
        auto step = [&](i32 pt) {
            // Learn's size steps: 1 point 4-11, 2 points 12-28, 28 36 48 72 80,
            // then 10 points up to 1638.
            i32 v = pt + delta;
            if (v <= 11) return std::max(1, v);
            if (v <= 28) return delta > 0 ? (v + 1) / 2 * 2 : v / 2 * 2;
            static const i32 kBig[] = {28, 36, 48, 72, 80};
            if (v < 80) {
                for (i32 k : kBig) if (delta > 0 ? k >= v : k > v) return delta > 0 ? k : std::max(28, k == 28 ? 28 : k);
                return 80;
            }
            return std::min(1638, delta > 0 ? (v + 9) / 10 * 10 : v / 10 * 10);
        };
        if (a == b) {
            CharFormat ins = c.insertion_format();
            ins.height = step(ins.height / 20) * 20;
            st.insertion_cf = ins;
            return done(1);
        }
        for (i32 i = a; i < b; ++i) {
            CharFormat cf;
            cf.height = step(st.doc.char_format(i).height / 20) * 20;
            st.doc.set_char_format(i, i + 1, cf, re::CFM_SIZE);
        }
        c.drop_fonts();
        c.after_change(false);
        return done(1);
    }
    case re::EM_GETWORDBREAKPROCEX: case re::EM_SETWORDBREAKPROCEX:
        unimplemented("EM_SETWORDBREAKPROCEX / EM_GETWORDBREAKPROCEX: extended word-break procedures");
        return done(0);
    case re::EM_SETHYPHENATEINFO: case re::EM_GETHYPHENATEINFO:
        unimplemented("EM_SETHYPHENATEINFO / EM_GETHYPHENATEINFO: hyphenation");
        return done(0);
    case re::EM_SETAUTOCORRECTPROC: case re::EM_GETAUTOCORRECTPROC: case re::EM_CALLAUTOCORRECTPROC:
        unimplemented("EM_SETAUTOCORRECTPROC / EM_GETAUTOCORRECTPROC / EM_CALLAUTOCORRECTPROC: auto-correct");
        return done(0);
    case re::EM_OUTLINE: case re::EM_GETVIEWKIND: case re::EM_SETVIEWKIND: case re::EM_GETPAGE: case re::EM_SETPAGE:
    case re::EM_INSERTTABLE: case re::EM_GETTABLEPARMS: case re::EM_SETTABLEPARMS: case re::EM_GETSTORYTYPE:
    case re::EM_SETSTORYTYPE: case re::EM_GETELLIPSISMODE: case re::EM_SETELLIPSISMODE: case re::EM_GETELLIPSISSTATE:
    case re::EM_GETTOUCHOPTIONS: case re::EM_SETTOUCHOPTIONS: case re::EM_INSERTIMAGE: case re::EM_SETUIANAME:
    case re::EM_GETQUERYRTFOBJ: case re::EM_SETQUERYRTFOBJ: case re::EM_SETDISABLEOLELINKCONVERSION:
    case re::EM_SETQUERYCONVERTOLELINKCALLBACK: {
        char what[96];
        std::snprintf(what, sizeof what, "rich edit message 0x%04x (outline, tables, images, ellipsis, touch, UIA)", msg);
        unimplemented(what);
        // HRESULT-returning messages report E_NOTIMPL.
        const bool hresult = msg == re::EM_INSERTTABLE || msg == re::EM_GETTABLEPARMS || msg == re::EM_SETTABLEPARMS ||
                             msg == re::EM_INSERTIMAGE || msg == re::EM_SETUIANAME;
        return done(hresult ? E_NOTIMPL_ : 0);
    }
    default: break;
    }
    if (msg >= WM_USER_ && msg < WM_USER_ + 0x200) {
        char what[64];
        std::snprintf(what, sizeof what, "rich edit message 0x%04x", msg);
        unimplemented(what);
        return done(0);
    }
    return false;
}

} // namespace vitreo::winapi::user32
