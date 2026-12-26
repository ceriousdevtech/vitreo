/// @file common_bars.cpp
/// @brief CreateToolbarEx, CreateStatusWindowW/A and DrawStatusTextW/A.
///
/// Learn documents these as wrappers: CreateToolbarEx creates a
/// TOOLBARCLASSNAME window and sends it TB_BUTTONSTRUCTSIZE, the size
/// messages, TB_ADDBITMAP and TB_ADDBUTTONS; CreateStatusWindow creates a
/// STATUSCLASSNAME window with the text as its window text (part 0).
/// The details Learn leaves open were measured on Windows 11 by
/// tools/oracle_probe/comctl_bars_probe (tests/oracle_data/
/// comctl_bars_probe{32,64}.expected; identical for x86 and x64):
///  - CreateToolbarEx adds CCS_TOP to the style when no CCS_ alignment is
///    given (WS_CHILD -> 0x40000001);
///  - non-zero dxButton/dyButton make the button size exactly
///    (dxButton + 7, dyButton + 6), even below the bitmap's minimum
///    (10x10 -> 17x16), otherwise the size follows the bitmap (+7, +6);
///  - TBBUTTON strings are read as UTF-16 (TB_ADDBUTTONSW);
///  - a WS_CHILD window without a parent fails with
///    ERROR_TLW_WITH_WSCHILD from CreateWindowEx (NULL);
///  - CreateStatusWindow keeps the style as given, its text becomes part 0.

#include "winapi/ui/comctl32/comctl32.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"

#include <string>
#include <vector>

namespace vitreo::winapi::inline comctl32 {

namespace {

constexpr u32 TB_BUTTONSTRUCTSIZE = 0x041E, TB_SETBITMAPSIZE = 0x0420, TB_ADDBITMAP = 0x0413,
              TB_ADDBUTTONSW = 0x0444;
constexpr u32 CCS_TOP = 0x1, CCS_ALIGNMASK = 0x3;

struct Calls {
    ComCtl32Manager& mgr;
    ThunkRegistry* thunks;
    Marshaler& m;
    bool x64;
    u64 call(const char* dll, const char* name, std::initializer_list<u64> args) {
        const auto& gc = mgr.guest_call();
        if (thunks == nullptr || !gc) return 0;
        auto fn = thunks->get_thunk_address(dll, name);
        if (fn.is_err()) return 0;
        std::vector<u64> v(args);
        const u64 r = gc(fn.value(), v.data(), v.size(), x64);
        return x64 ? r : (r & 0xFFFFFFFFull);
    }
    GuestAddr alloc(u32 bytes) {
        return static_cast<GuestAddr>(call("kernel32.dll", "LocalAlloc", {0x40 /*LPTR*/, bytes}));
    }
    void free(GuestAddr p) { if (p) (void)call("kernel32.dll", "LocalFree", {p}); }
    GuestAddr wide(std::u16string_view text) {
        const GuestAddr p = alloc(static_cast<u32>((text.size() + 1) * 2));
        if (p == 0) return 0;
        for (usize i = 0; i < text.size(); ++i) (void)m.write_u16(p + i * 2, text[i]);
        (void)m.write_u16(p + text.size() * 2, 0);
        return p;
    }
};

} // namespace

void ComCtl32Manager::impl_CreateToolbarEx(Marshaler& m) {
    // HWND CreateToolbarEx(HWND hwnd, DWORD ws, UINT wID, int nBitmaps,
    //   HINSTANCE hBMInst, UINT_PTR wBMID, LPCTBBUTTON lpButtons,
    //   int iNumButtons, int dxButton, int dyButton, int dxBitmap,
    //   int dyBitmap, UINT uStructSize)
    Calls c{*this, m_thunks, m, m.cpu_is_64bit()};
    const u64 parent = m.arg(0);
    u32 style = m.arg32(1);
    const u32 id = m.arg32(2);
    const i32 bitmaps = static_cast<i32>(m.arg32(3));
    const u64 bm_inst = m.arg(4);
    const u64 bm_id = m.arg(5);
    const GuestAddr buttons = m.arg_ptr(6);
    const i32 button_count = static_cast<i32>(m.arg32(7));
    const i32 dx_button = static_cast<i32>(m.arg32(8)), dy_button = static_cast<i32>(m.arg32(9));
    const i32 dx_bitmap = static_cast<i32>(m.arg32(10)), dy_bitmap = static_cast<i32>(m.arg32(11));
    const u32 struct_size = m.arg32(12);
    if ((style & CCS_ALIGNMASK) == 0) style |= CCS_TOP;

    const GuestAddr cls = c.wide(u"ToolbarWindow32");
    if (cls == 0) { m.set_return(0u); return; }
    const u64 hwnd = c.call("user32.dll", "CreateWindowExW",
                            {0, cls, 0, style, 0, 0, 0, 0, parent, id, 0, 0});
    c.free(cls);
    VITREO_TRACE("[comctl32] CreateToolbarEx parent=0x%llx style=0x%x id=%u -> 0x%llx\n",
                 static_cast<unsigned long long>(parent), style, id,
                 static_cast<unsigned long long>(hwnd));
    if (hwnd == 0) { m.set_return(0u); return; }  // CreateWindowEx's last error stands

    (void)c.call("user32.dll", "SendMessageW", {hwnd, TB_BUTTONSTRUCTSIZE, struct_size, 0});
    if (dx_bitmap != 0 && dy_bitmap != 0) {
        (void)c.call("user32.dll", "SendMessageW",
                     {hwnd, TB_SETBITMAPSIZE, 0,
                      (static_cast<u32>(dx_bitmap) & 0xFFFF) | (static_cast<u32>(dy_bitmap) << 16)});
    }
    if (dx_button != 0 && dy_button != 0 && m_toolbar_exact_button_size) {
        // Measured: exactly (dxButton + 7, dyButton + 6), not clamped to
        // the bitmap the way TB_SETBUTTONSIZE is.
        m_toolbar_exact_button_size(static_cast<windowing::HWND>(hwnd), dx_button + 7, dy_button + 6);
    }
    if (bm_inst != 0 || bm_id != 0) {
        // TBADDBITMAP {HINSTANCE hInst; UINT_PTR nID;}
        const u32 ps = c.x64 ? 8u : 4u;
        const GuestAddr tbab = c.alloc(2 * ps);
        if (tbab != 0) {
            (void)m.write_ptr(tbab, bm_inst);
            (void)m.write_ptr(tbab + ps, bm_id);
            (void)c.call("user32.dll", "SendMessageW",
                         {hwnd, TB_ADDBITMAP, static_cast<u64>(static_cast<u32>(bitmaps)), tbab});
            c.free(tbab);
        }
    }
    if (buttons != 0 && button_count > 0) {
        (void)c.call("user32.dll", "SendMessageW",
                     {hwnd, TB_ADDBUTTONSW, static_cast<u64>(button_count), buttons});
    }
    m.set_return(hwnd);
}

void ComCtl32Manager::impl_CreateStatusWindow(Marshaler& m, bool ansi) {
    // HWND CreateStatusWindow(LONG style, LPCTSTR lpszText, HWND hwndParent, UINT wID)
    // Learn: "Creates a status window ... The window is positioned along
    // the bottom of the parent" -- the status class sizes itself.
    Calls c{*this, m_thunks, m, m.cpu_is_64bit()};
    const u32 style = m.arg32(0);
    const GuestAddr text = m.arg_ptr(1);
    const u64 parent = m.arg(2);
    const u32 id = m.arg32(3);
    GuestAddr cls = 0;
    if (ansi) {
        static constexpr char kName[] = "msctls_statusbar32";
        cls = c.alloc(sizeof kName);
        if (cls) (void)m.memory().write_bytes(cls, reinterpret_cast<const u8*>(kName), sizeof kName);
    } else {
        cls = c.wide(u"msctls_statusbar32");
    }
    if (cls == 0) { m.set_return(0u); return; }
    const u64 hwnd = c.call("user32.dll", ansi ? "CreateWindowExA" : "CreateWindowExW",
                            {0, cls, text, style, 0, 0, 0, 0, parent, id, 0, 0});
    c.free(cls);
    VITREO_TRACE("[comctl32] CreateStatusWindow%c parent=0x%llx style=0x%x id=%u -> 0x%llx\n",
                 ansi ? 'A' : 'W', static_cast<unsigned long long>(parent), style, id,
                 static_cast<unsigned long long>(hwnd));
    m.set_return(hwnd);
}

void ComCtl32Manager::impl_DrawStatusText(Marshaler& m, bool ansi) {
    // void DrawStatusText(HDC hDC, LPCRECT lprc, LPCTSTR pszText, UINT uFlags)
    // Learn: draws the text "in the style of a status window with borders":
    // the rectangle filled with the button face, a sunken (SBT_POPOUT:
    // raised; SBT_NOBORDERS: none) border, and the text where tab
    // characters select centre ("\t") or right ("\t\t") alignment.
    constexpr u32 SBT_NOBORDERS = 0x100, SBT_POPOUT = 0x200, SBT_RTLREADING = 0x400;
    constexpr u32 BDR_SUNKENOUTER = 0x2, BDR_RAISEDOUTER = 0x1, BF_RECT = 0xF, BF_ADJUST = 0x2000;
    constexpr u32 DT_LEFT = 0, DT_CENTER = 1, DT_RIGHT = 2, DT_VCENTER = 4, DT_SINGLELINE = 0x20,
                  DT_NOPREFIX = 0x800, DT_RTLREADING = 0x20000;
    Calls c{*this, m_thunks, m, m.cpu_is_64bit()};
    const u64 hdc = m.arg(0);
    const GuestAddr rect = m.arg_ptr(1);
    const GuestAddr text = m.arg_ptr(2);
    const u32 flags = m.arg32(3);
    if (rect == 0) return;
    const GuestAddr rc = c.alloc(16);
    if (rc == 0) return;
    for (u32 i = 0; i < 16; i += 4) (void)m.write_u32(rc + i, m.read_u32(rect + i).value_or(0));
    constexpr u64 COLOR_BTNFACE = 15;
    (void)c.call("user32.dll", "FillRect", {hdc, rc, COLOR_BTNFACE + 1});
    if (!(flags & SBT_NOBORDERS)) {
        (void)c.call("user32.dll", "DrawEdge",
                     {hdc, rc, (flags & SBT_POPOUT) ? BDR_RAISEDOUTER : BDR_SUNKENOUTER, BF_RECT | BF_ADJUST});
    }
    if (text != 0) {
        std::u16string s;
        if (ansi) {
            auto a = m.read_ansi_string(text);
            if (a.is_ok()) for (unsigned char ch : a.value()) s.push_back(ch);
        } else {
            for (u32 i = 0; i < 4096; ++i) {
                const u16 ch = m.read_u16(text + i * 2).value_or(0);
                if (ch == 0) break;
                s.push_back(ch);
            }
        }
        // Leading tabs pick the alignment; the rest is the text.
        u32 align = DT_LEFT;
        usize start = 0;
        while (start < s.size() && s[start] == u'\t' && start < 2) ++start;
        if (start == 1) align = DT_CENTER;
        if (start == 2) align = DT_RIGHT;
        const std::u16string body = s.substr(start);
        // Text inset as the status window draws its parts.
        const i32 left = static_cast<i32>(m.read_u32(rc).value_or(0));
        const i32 right = static_cast<i32>(m.read_u32(rc + 8).value_or(0));
        (void)m.write_u32(rc, static_cast<u32>(left + 2));
        (void)m.write_u32(rc + 8, static_cast<u32>(right - 2));
        const GuestAddr t = c.wide(body);
        if (t != 0) {
            const u64 old_mode = c.call("gdi32.dll", "SetBkMode", {hdc, 1 /*TRANSPARENT*/});
            (void)c.call("user32.dll", "DrawTextW",
                         {hdc, t, static_cast<u64>(static_cast<u32>(-1)), rc,
                          align | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX |
                              ((flags & SBT_RTLREADING) ? DT_RTLREADING : 0u)});
            (void)c.call("gdi32.dll", "SetBkMode", {hdc, old_mode});
            c.free(t);
        }
    }
    c.free(rc);
    (void)ansi;
}

} // namespace vitreo::winapi::comctl32
