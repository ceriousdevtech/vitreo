// SPDX-License-Identifier: LGPL-2.1-only

/// @file property_sheet.cpp
/// @brief Property sheets and wizards (prsht.h). See property_sheet.hpp for
/// the sources; the measured facts cite the propsheet_frame_probe scenario
/// (A..I) that recorded them.

#include "winapi/ui/comctl32/property_sheet.hpp"

#include "winapi/core/marshaler.hpp"
#include "winapi/ui/comctl32/comctl32.hpp"
#include "winapi/ui/comctl32/prsht_contract.hpp"
#include "winapi/user32/ansi_text.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace vitreo::winapi::inline comctl32 {

using namespace prsht;

namespace {

// winuser.h / wingdi.h / winbase.h values used by the frame.
constexpr u32 kWmDestroy = 0x0002, kWmPaint = 0x000F, kWmClose = 0x0010, kWmEraseBkgnd = 0x0014,
              kWmGetFont = 0x0031, kWmNotify = 0x004E, kWmSetIcon = 0x0080, kWmNcDestroy = 0x0082,
              kWmKeyFirst = 0x0100, kWmKeyDown = 0x0100, kWmKeyLast = 0x0109,
              kWmInitDialog = 0x0110, kWmCommand = 0x0111, kWmCtlColorBtn = 0x0135,
              kWmCtlColorDlg = 0x0136, kWmCtlColorStatic = 0x0138, kWmCtlColorEdit = 0x0133;
constexpr u32 kDmSetDefId = 0x0401;  // WM_USER + 1
constexpr u32 kWsPopup = 0x80000000, kWsChild = 0x40000000, kWsVisible = 0x10000000,
              kWsDisabled = 0x08000000, kWsClipSiblings = 0x04000000, kWsCaption = 0x00C00000,
              kWsSysMenu = 0x00080000, kWsThickFrame = 0x00040000, kWsMinimizeBox = 0x00020000,
              kWsTabStop = 0x00010000;
constexpr u32 kDsAbsAlign = 0x01, kDsSysModal = 0x02, kDsModalFrame = 0x80, kDsSetFont = 0x40,
              kDsControl = 0x0400, kDsCenter = 0x0800, kDsCenterMouse = 0x1000,
              kDsContextHelp = 0x2000;
constexpr u32 kWsExControlParent = 0x00010000, kWsExRtlReading = 0x00002000;
constexpr u32 kTcsHotTrack = 0x0040;  // CommCtrl.h
constexpr i32 kGwlStyle = -16, kGwlExStyle = -20;
constexpr u32 kSwHide = 0, kSwShow = 5, kSwShowNa = 8;
constexpr u32 kSwpNoMove = 0x2, kSwpNoZOrder = 0x4, kSwpNoActivate = 0x10;
constexpr u32 kVkTab = 0x09, kVkShift = 0x10, kVkControl = 0x11, kVkPrior = 0x21, kVkNext = 0x22;
constexpr u32 kRtDialog = 5, kImageIcon = 1, kSmCxSmIcon = 49, kSmCySmIcon = 50, kIconSmall = 0;
constexpr u32 kColorWindow = 5, kColorWindowText = 8;
constexpr u32 kLptr = 0x0040;
constexpr u32 kTransparent = 1, kSrcCopy = 0x00CC0020, kFwBold = 700;
constexpr u32 kDtSingleLine = 0x20, kDtNoPrefix = 0x800, kDtWordBreak = 0x10, kDtEndEllipsis = 0x8000;
constexpr u32 kIdOk = 1, kIdCancel = 2, kIdHelp = 9;

// Frame control ids (propsheet_frame_probe PSCB_PRECREATE templates).
constexpr u32 kIdTab = 0x3020, kIdApply = 0x3021, kIdBack = 0x3023, kIdNext = 0x3024,
              kIdFinish = 0x3025, kIdDivider = 0x3026, kIdHeaderLine = 0x3027;

constexpr u32 kScratchSize = 0x20000;
constexpr u32 kPageBlockHeader = 16;

void unimplemented(const char* what) {
    static std::mutex mu;
    static std::vector<std::string> seen;
    std::lock_guard lock(mu);
    if (std::find(seen.begin(), seen.end(), what) != seen.end()) return;
    seen.emplace_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED comctl32!%s\n", what);
}

bool is_intresource(GuestAddr p) { return p != 0 && p < 0x10000; }

// --- DLGTEMPLATE writer -----------------------------------------------------

struct TemplateWriter {
    std::vector<u8> b;
    void w16(u16 v) { b.push_back(static_cast<u8>(v)); b.push_back(static_cast<u8>(v >> 8)); }
    void w32(u32 v) { w16(static_cast<u16>(v)); w16(static_cast<u16>(v >> 16)); }
    void str(std::u16string_view s) { for (char16_t c : s) w16(c); w16(0); }
    void align4() { while (b.size() % 4) b.push_back(0); }
};

struct FrameItem {
    u32 id;
    u16 cls;                 // 0x80 button, 0x82 static, 0 = SysTabControl32
    u32 style;
    i16 x, y, cx, cy;
    const char16_t* text;
};

// The property-sheet frame (scenario A "tmpl" lines).
constexpr FrameItem kPropItems[] = {
    {kIdOk, 0x80, 0x50030001, 4, 122, 50, 14, u"OK"},
    {kIdCancel, 0x80, 0x50010000, 58, 122, 50, 14, u"Cancel"},
    {kIdApply, 0x80, 0x58010000, 112, 122, 50, 14, u"&Apply"},
    {kIdHelp, 0x80, 0x50030000, 166, 122, 50, 14, u"Help"},
    {kIdTab, 0, 0x50030200, 4, 4, 212, 114, u""},
};
// The wizard frame (scenario C "tmpl" lines; D, E and W97 use the same one).
constexpr FrameItem kWizardItems[] = {
    {kIdTab, 0, 0x58020000, 7, 7, 276, 3, u""},
    {kIdDivider, 0x82, 0x50001000, 7, 17, 276, 1, u""},
    {kIdBack, 0x80, 0x50010000, 12, 26, 50, 14, u"< &Back"},
    {kIdNext, 0x80, 0x50010001, 62, 26, 50, 14, u"&Next >"},
    {kIdFinish, 0x80, 0x50010000, 119, 26, 50, 14, u"Finish"},
    {kIdCancel, 0x80, 0x50010000, 176, 26, 50, 14, u"Cancel"},
    {kIdHelp, 0x80, 0x50030000, 233, 26, 50, 14, u"Help"},
    {kIdHeaderLine, 0x82, 0x50001000, 0, 35, 290, 1, u""},
};

bool is_wizard(u32 flags) {
    return (flags & (PSH_WIZARD | PSH_WIZARD97 | PSH_WIZARD_LITE | PSH_AEROWIZARD)) != 0;
}

}  // namespace

std::vector<u8> property_sheet_frame_template(u32 flags) {
    const bool wizard = is_wizard(flags);
    // WS_POPUP | WS_VISIBLE | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME |
    // DS_SETFONT | DS_3DLOOK, with DS_CONTEXTHELP for property sheets unless
    // PSH_NOCONTEXTHELP (H9) and for wizards only with PSH_WIZARDCONTEXTHELP
    // (I3).
    u32 style = 0x90C800C4;
    if (wizard ? (flags & PSH_WIZARDCONTEXTHELP) != 0 : (flags & PSH_NOCONTEXTHELP) == 0)
        style |= kDsContextHelp;
    TemplateWriter w;
    const auto items = wizard ? std::span<const FrameItem>(kWizardItems)
                              : std::span<const FrameItem>(kPropItems);
    w.w32(style);
    w.w32(0);
    w.w16(static_cast<u16>(items.size()));
    w.w16(20); w.w16(20);
    w.w16(wizard ? 290 : 220); w.w16(wizard ? 46 : 140);
    w.w16(0);  // menu
    w.w16(0);  // class
    w.w16(0);  // title
    w.w16(8);
    w.str(u"MS Shell Dlg");
    for (const FrameItem& it : items) {
        w.align4();
        w.w32(it.style);
        w.w32(0);
        w.w16(static_cast<u16>(it.x)); w.w16(static_cast<u16>(it.y));
        w.w16(static_cast<u16>(it.cx)); w.w16(static_cast<u16>(it.cy));
        w.w16(static_cast<u16>(it.id));
        if (it.cls) { w.w16(0xFFFF); w.w16(it.cls); }
        else w.str(u"SysTabControl32");
        w.str(it.text);
        w.w16(0);
    }
    return w.b;
}

// =============================================================================
// State
// =============================================================================

struct PropertySheetManager::Page {
    GuestAddr handle = 0;  // HPROPSHEETPAGE: the block LocalAlloc returned
    GuestAddr copy = 0;    // the PROPSHEETPAGE copy every callback sees
    bool wide = true;
    u32 size = 0, flags = 0;
    GuestAddr hinstance = 0, templ = 0, icon = 0, title = 0, dlgproc = 0, lparam = 0,
              callback = 0, refparent = 0, header_title = 0, header_subtitle = 0, actctx = 0;
};

struct PsSheetPage {
    std::shared_ptr<PropertySheetManager::Page> page;
    u32 hwnd = 0;
    bool changed = false;
    std::u16string title;
    std::optional<std::u16string> header_title, header_subtitle;
};

struct PsRect { i32 x = 0, y = 0, w = 0, h = 0; };

struct PropertySheetManager::Sheet {
    bool wide = true, x64 = false, modeless = false;
    u32 flags = 0;
    u32 owner = 0;
    bool owner_disabled = false;
    GuestAddr hinstance = 0, callback = 0, hicon = 0, icon_name = 0;
    GuestAddr watermark = 0, palette = 0, header_bmp = 0;
    bool own_watermark = false, own_header = false;
    std::u16string caption;
    std::vector<PsSheetPage> pages;
    i32 current = -1;
    u32 frame = 0, tab = 0;
    GuestAddr scratch = 0;
    u32 scratch_used = 0;
    GuestAddr frame_template = 0;
    // Layout, in frame client pixels.
    PsRect interior, exterior, header;
    i32 start = 0;
    bool help_shown = false;
    // Result state.
    bool ended = false, applied = false;
    u32 restart = 0;
    i64 result = -1;
    // Wizard button state.
    bool finish_text = false;
    bool revert_selchange = false;
    // Page windows, topmost first: a new page goes below the others, an
    // activated one to the top; the frame destroys them in this order (A, C3).
    std::vector<u32> zorder;
};

// =============================================================================
// Guest-call context
// =============================================================================

struct SheetOps {
    PropertySheetManager& mgr;
    Marshaler& m;
    bool x64;

    SheetOps(PropertySheetManager& g, Marshaler& mm) : mgr(g), m(mm), x64(mm.cpu_is_64bit()) {}

    u64 call(const char* dll, const char* name, std::initializer_list<u64> args) {
        const auto& gc = mgr.owner_.guest_call();
        if (mgr.thunks_ == nullptr || !gc) return 0;
        auto fn = mgr.thunks_->get_thunk_address(dll, name);
        if (fn.is_err()) {
            std::string what = std::string(name) + ": not registered";
            unimplemented(what.c_str());
            return 0;
        }
        std::vector<u64> v(args);
        u64 r = gc(fn.value(), v.data(), v.size(), x64);
        return x64 ? r : (r & 0xFFFFFFFFull);
    }
    u64 call_internal(const char* name) {
        if (mgr.thunks_ == nullptr) return 0;
        auto fn = mgr.thunks_->get_thunk_address("comctl32.dll", name, true);
        return fn.is_ok() ? fn.value() : 0;
    }
    u64 call_addr(GuestAddr fn, std::initializer_list<u64> args) {
        const auto& gc = mgr.owner_.guest_call();
        if (!gc || fn == 0) return 0;
        std::vector<u64> v(args);
        u64 r = gc(fn, v.data(), v.size(), x64);
        return x64 ? r : (r & 0xFFFFFFFFull);
    }
    static i64 sx(u64 v, bool x64) { return x64 ? static_cast<i64>(v) : static_cast<i32>(v); }
    i64 sres(u64 v) const { return sx(v, x64); }

    u32 ptr_size() const { return x64 ? 8u : 4u; }
    GuestAddr rd_ptr(GuestAddr a) { return a ? static_cast<GuestAddr>(m.read_ptr(a).value_or(0)) : 0; }
    u32 rd32(GuestAddr a) { return m.read_u32(a).value_or(0); }

    // user32 wrappers
    u64 send(u32 hwnd, u32 msg, u64 wp, u64 lp) { return call("user32.dll", "SendMessageW", {hwnd, msg, wp, lp}); }
    void post(u32 hwnd, u32 msg, u64 wp, u64 lp) { (void)call("user32.dll", "PostMessageW", {hwnd, msg, wp, lp}); }
    u32 item(u32 dlg, u32 id) { return static_cast<u32>(call("user32.dll", "GetDlgItem", {dlg, id})); }
    void show(u32 h, u32 cmd) { if (h) (void)call("user32.dll", "ShowWindow", {h, cmd}); }
    void enable(u32 h, bool on) { if (h) (void)call("user32.dll", "EnableWindow", {h, on ? 1u : 0u}); }
    bool enabled(u32 h) { return h && call("user32.dll", "IsWindowEnabled", {h}) != 0; }
    bool visible(u32 h) { return h && call("user32.dll", "IsWindowVisible", {h}) != 0; }
    void set_long(u32 h, i32 index, u64 v) {
        (void)call("user32.dll", x64 ? "SetWindowLongPtrW" : "SetWindowLongW",
                   {h, static_cast<u64>(static_cast<i64>(index)) & (x64 ? ~0ull : 0xFFFFFFFFull), v});
    }
    u64 get_long(u32 h, i32 index) {
        return call("user32.dll", x64 ? "GetWindowLongPtrW" : "GetWindowLongW",
                    {h, static_cast<u64>(static_cast<i64>(index)) & (x64 ? ~0ull : 0xFFFFFFFFull)});
    }
    void move(u32 h, const PsRect& r) {
        if (h) (void)call("user32.dll", "SetWindowPos",
                          {h, 0, static_cast<u32>(r.x), static_cast<u32>(r.y), static_cast<u32>(r.w),
                           static_cast<u32>(r.h), kSwpNoZOrder | kSwpNoActivate});
    }
};

namespace {

// --- scratch memory ----------------------------------------------------------

struct Scratch {
    SheetOps& o;
    PropertySheetManager::Sheet& s;
    u32 saved;
    Scratch(SheetOps& ops, PropertySheetManager::Sheet& sh) : o(ops), s(sh), saved(sh.scratch_used) {}
    ~Scratch() { s.scratch_used = saved; }
    GuestAddr alloc(u32 bytes) {
        bytes = (bytes + 7) & ~7u;
        // The last 128 bytes hold the modal loop's MSG.
        if (s.scratch == 0 || s.scratch_used + bytes > kScratchSize - 128) return 0;
        const GuestAddr a = s.scratch + s.scratch_used;
        s.scratch_used += bytes;
        for (u32 i = 0; i < bytes; i += 4) (void)o.m.write_u32(a + i, 0);
        return a;
    }
    GuestAddr wstr(std::u16string_view t) {
        const GuestAddr a = alloc(static_cast<u32>((t.size() + 1) * 2));
        if (a == 0) return 0;
        for (usize i = 0; i < t.size(); ++i) (void)o.m.write_u16(a + i * 2, t[i]);
        return a;
    }
};

std::u16string read_w(Marshaler& m, GuestAddr p) {
    std::u16string out;
    if (p == 0) return out;
    for (u32 i = 0; i < 4096; ++i) {
        const auto c = m.read_u16(p + i * 2);
        if (c.is_err() || c.value() == 0) break;
        out.push_back(static_cast<char16_t>(c.value()));
    }
    return out;
}

std::u16string read_a(Marshaler& m, GuestAddr p) {
    std::string bytes;
    if (p == 0) return {};
    for (u32 i = 0; i < 4096; ++i) {
        const auto c = m.read_u8(p + i);
        if (c.is_err() || c.value() == 0) break;
        bytes.push_back(static_cast<char>(c.value()));
    }
    const std::wstring w = ansi_text::to_wide(bytes);
    std::u16string out;
    for (wchar_t c : w) out.push_back(static_cast<char16_t>(c));
    return out;
}

// --- dialog template parsing -------------------------------------------------

struct TemplateInfo {
    bool ex = false;
    u32 style = 0, exstyle = 0;
    i32 cx = 0, cy = 0;
    std::u16string title;
    u32 length = 0;
};

// Walks a DLGTEMPLATE or DLGTEMPLATEEX (Learn: "DLGTEMPLATEEX structure",
// "DLGITEMTEMPLATEEX") to its end.
std::optional<TemplateInfo> parse_template(Marshaler& m, GuestAddr t) {
    if (t == 0) return std::nullopt;
    TemplateInfo info;
    GuestAddr p = t;
    auto u16at = [&](GuestAddr a) { return m.read_u16(a); };
    auto sig = u16at(t + 2);
    if (sig.is_err()) return std::nullopt;
    info.ex = u16at(t).value_or(0) == 1 && sig.value() == 0xFFFF;
    u32 items = 0;
    if (info.ex) {
        info.exstyle = m.read_u32(t + 8).value_or(0);
        info.style = m.read_u32(t + 12).value_or(0);
        items = u16at(t + 16).value_or(0);
        info.cx = static_cast<i16>(u16at(t + 22).value_or(0));
        info.cy = static_cast<i16>(u16at(t + 24).value_or(0));
        p = t + 26;
    } else {
        info.style = m.read_u32(t).value_or(0);
        info.exstyle = m.read_u32(t + 4).value_or(0);
        items = u16at(t + 8).value_or(0);
        info.cx = static_cast<i16>(u16at(t + 14).value_or(0));
        info.cy = static_cast<i16>(u16at(t + 16).value_or(0));
        p = t + 18;
    }
    auto skip_sz_or_ord = [&](std::u16string* out) -> bool {
        auto first = u16at(p);
        if (first.is_err()) return false;
        if (first.value() == 0xFFFF) { p += 4; return true; }
        for (u32 i = 0; i < 4096; ++i) {
            auto c = u16at(p);
            if (c.is_err()) return false;
            p += 2;
            if (c.value() == 0) return true;
            if (out) out->push_back(static_cast<char16_t>(c.value()));
        }
        return false;
    };
    if (!skip_sz_or_ord(nullptr) || !skip_sz_or_ord(nullptr) || !skip_sz_or_ord(&info.title))
        return std::nullopt;
    if (info.style & kDsSetFont) {
        p += info.ex ? 6 : 2;
        if (!skip_sz_or_ord(nullptr)) return std::nullopt;
    }
    for (u32 i = 0; i < items; ++i) {
        p = (p + 3) & ~static_cast<GuestAddr>(3);
        p += info.ex ? 24 : 18;
        if (!skip_sz_or_ord(nullptr) || !skip_sz_or_ord(nullptr)) return std::nullopt;
        auto extra = u16at(p);
        if (extra.is_err()) return std::nullopt;
        p += 2 + extra.value();
    }
    info.length = static_cast<u32>(p - t);
    if (info.length > 0x100000) return std::nullopt;
    return info;
}

}  // namespace

// =============================================================================
// Pages
// =============================================================================

namespace {

struct PageLayout {
    u32 v1, v4;
    u32 flags, hinstance, templ, icon, title, dlgproc, lparam, callback, refparent,
        header_title, header_subtitle, actctx;
};
const PageLayout& page_layout(bool x64) {
    static const PageLayout k32{layout32::PROPSHEETPAGEW_V1_SIZE, layout32::PROPSHEETPAGEW_V4_SIZE,
                                layout32::PROPSHEETPAGEW_V4_dwFlags_OFFSET, layout32::PROPSHEETPAGEW_V4_hInstance_OFFSET,
                                layout32::PROPSHEETPAGEW_V4_pszTemplate_OFFSET, layout32::PROPSHEETPAGEW_V4_hIcon_OFFSET,
                                layout32::PROPSHEETPAGEW_V4_pszTitle_OFFSET, layout32::PROPSHEETPAGEW_V4_pfnDlgProc_OFFSET,
                                layout32::PROPSHEETPAGEW_V4_lParam_OFFSET, layout32::PROPSHEETPAGEW_V4_pfnCallback_OFFSET,
                                layout32::PROPSHEETPAGEW_V4_pcRefParent_OFFSET, layout32::PROPSHEETPAGEW_V4_pszHeaderTitle_OFFSET,
                                layout32::PROPSHEETPAGEW_V4_pszHeaderSubTitle_OFFSET, layout32::PROPSHEETPAGEW_V4_hActCtx_OFFSET};
    static const PageLayout k64{layout64::PROPSHEETPAGEW_V1_SIZE, layout64::PROPSHEETPAGEW_V4_SIZE,
                                layout64::PROPSHEETPAGEW_V4_dwFlags_OFFSET, layout64::PROPSHEETPAGEW_V4_hInstance_OFFSET,
                                layout64::PROPSHEETPAGEW_V4_pszTemplate_OFFSET, layout64::PROPSHEETPAGEW_V4_hIcon_OFFSET,
                                layout64::PROPSHEETPAGEW_V4_pszTitle_OFFSET, layout64::PROPSHEETPAGEW_V4_pfnDlgProc_OFFSET,
                                layout64::PROPSHEETPAGEW_V4_lParam_OFFSET, layout64::PROPSHEETPAGEW_V4_pfnCallback_OFFSET,
                                layout64::PROPSHEETPAGEW_V4_pcRefParent_OFFSET, layout64::PROPSHEETPAGEW_V4_pszHeaderTitle_OFFSET,
                                layout64::PROPSHEETPAGEW_V4_pszHeaderSubTitle_OFFSET, layout64::PROPSHEETPAGEW_V4_hActCtx_OFFSET};
    return x64 ? k64 : k32;
}

// The A and W header layouts are identical (only string types differ).
struct HeaderLayout {
    u32 v1, v2;
    u32 flags, parent, hinstance, icon, caption, npages, start, pages, callback, watermark, palette, header;
};
const HeaderLayout& header_layout(bool x64) {
    static const HeaderLayout k32{layout32::PROPSHEETHEADERW_V1_SIZE, layout32::PROPSHEETHEADERW_V2_SIZE,
                                  layout32::PROPSHEETHEADERW_V2_dwFlags_OFFSET, layout32::PROPSHEETHEADERW_V2_hwndParent_OFFSET,
                                  layout32::PROPSHEETHEADERW_V2_hInstance_OFFSET, layout32::PROPSHEETHEADERW_V2_hIcon_OFFSET,
                                  layout32::PROPSHEETHEADERW_V2_pszCaption_OFFSET, layout32::PROPSHEETHEADERW_V2_nPages_OFFSET,
                                  layout32::PROPSHEETHEADERW_V2_nStartPage_OFFSET, layout32::PROPSHEETHEADERW_V2_ppsp_OFFSET,
                                  layout32::PROPSHEETHEADERW_V2_pfnCallback_OFFSET, layout32::PROPSHEETHEADERW_V2_hbmWatermark_OFFSET,
                                  layout32::PROPSHEETHEADERW_V2_hplWatermark_OFFSET, layout32::PROPSHEETHEADERW_V2_hbmHeader_OFFSET};
    static const HeaderLayout k64{layout64::PROPSHEETHEADERW_V1_SIZE, layout64::PROPSHEETHEADERW_V2_SIZE,
                                  layout64::PROPSHEETHEADERW_V2_dwFlags_OFFSET, layout64::PROPSHEETHEADERW_V2_hwndParent_OFFSET,
                                  layout64::PROPSHEETHEADERW_V2_hInstance_OFFSET, layout64::PROPSHEETHEADERW_V2_hIcon_OFFSET,
                                  layout64::PROPSHEETHEADERW_V2_pszCaption_OFFSET, layout64::PROPSHEETHEADERW_V2_nPages_OFFSET,
                                  layout64::PROPSHEETHEADERW_V2_nStartPage_OFFSET, layout64::PROPSHEETHEADERW_V2_ppsp_OFFSET,
                                  layout64::PROPSHEETHEADERW_V2_pfnCallback_OFFSET, layout64::PROPSHEETHEADERW_V2_hbmWatermark_OFFSET,
                                  layout64::PROPSHEETHEADERW_V2_hplWatermark_OFFSET, layout64::PROPSHEETHEADERW_V2_hbmHeader_OFFSET};
    return x64 ? k64 : k32;
}

}  // namespace

// Implementation helpers that need the manager's private state.
struct SheetImpl {
    using Page = PropertySheetManager::Page;
    using Sheet = PropertySheetManager::Sheet;

    // ---- page objects -------------------------------------------------------

    static std::shared_ptr<Page> find_page(PropertySheetManager& g, GuestAddr h) {
        std::lock_guard lock(g.mutex_);
        auto it = g.pages_.find(h);
        return it == g.pages_.end() ? nullptr : it->second;
    }

    static u32 page_callback(SheetOps& o, Page& p, u32 msg) {
        if (!(p.flags & PSP_USECALLBACK) || p.callback == 0) return 1;
        return static_cast<u32>(o.call_addr(p.callback, {0, msg, p.copy}));
    }

    /// CreatePropertySheetPage: a copy of the caller's structure owned by the
    /// handle (scenario B: changing the caller's structure afterwards changes
    /// nothing; every callback sees the copy, "same=0"). A W copy keeps the
    /// caller's trailing bytes (H10); an A copy keeps only the known V1..V4
    /// fields and its own copy of pszTitle (B: trailer zero, diff=pszTitle).
    static GuestAddr create_page(SheetOps& o, GuestAddr src, bool wide) {
        if (src == 0) return 0;
        const PageLayout& L = page_layout(o.x64);
        const auto size_r = o.m.read_u32(src);
        if (size_r.is_err() || size_r.value() < L.v1) return 0;
        const u32 size = size_r.value();
        const u32 flags = o.rd32(src + L.flags);
        const GuestAddr title = o.rd_ptr(src + L.title);
        // The copy owns its own pszTitle string, A and W (A/C: diff=pszTitle).
        u32 title_bytes = 0;
        if (title != 0 && !is_intresource(title)) {
            const u32 unit = wide ? 2u : 1u;
            for (u32 i = 0; i < 4096; ++i) {
                const u32 c = wide ? o.m.read_u16(title + i * 2).value_or(0) : o.m.read_u8(title + i).value_or(0);
                if (c == 0) { title_bytes = (i + 1) * unit; break; }
            }
        }
        const u32 copy_bytes = std::max(size, L.v4);
        const u32 total = kPageBlockHeader + ((copy_bytes + 7) & ~7u) + title_bytes;
        const GuestAddr block = static_cast<GuestAddr>(o.call("kernel32.dll", "LocalAlloc", {kLptr, total}));
        if (block == 0) return 0;
        auto page = std::make_shared<Page>();
        page->handle = block;
        page->copy = block + kPageBlockHeader;
        page->wide = wide;
        page->size = size;
        // W: the caller's dwSize bytes, trailing data included (H10). A: the
        // V1 fields, then each later field only when a flag uses it (B: a V1
        // + 8-byte structure -- the V2 size on x86 -- reads back zero there).
        const u32 keep = wide ? size : L.v1;
        std::vector<u8> bytes(keep);
        (void)o.m.memory().read_bytes(src, bytes.data(), keep);
        (void)o.m.memory().write_bytes(page->copy, bytes.data(), keep);
        if (!wide) {
            const u32 v2s = o.x64 ? layout64::PROPSHEETPAGEW_V2_SIZE : layout32::PROPSHEETPAGEW_V2_SIZE;
            const u32 v3s = o.x64 ? layout64::PROPSHEETPAGEW_V3_SIZE : layout32::PROPSHEETPAGEW_V3_SIZE;
            const u32 hbm = o.x64 ? layout64::PROPSHEETPAGEW_V4_hbmHeader_OFFSET : layout32::PROPSHEETPAGEW_V4_hbmHeader_OFFSET;
            auto keep_ptr = [&](u32 off) { (void)o.m.write_ptr(page->copy + off, o.rd_ptr(src + off)); };
            if (size >= v2s && (flags & PSP_USEHEADERTITLE)) keep_ptr(L.header_title);
            if (size >= v2s && (flags & PSP_USEHEADERSUBTITLE)) keep_ptr(L.header_subtitle);
            if (size >= v3s && (flags & PSP_USEFUSIONCONTEXT)) keep_ptr(L.actctx);
            if (size >= L.v4) keep_ptr(hbm);
        }
        if (title_bytes != 0) {
            const GuestAddr dup = page->copy + ((copy_bytes + 7) & ~7u);
            std::vector<u8> t(title_bytes);
            (void)o.m.memory().read_bytes(title, t.data(), title_bytes);
            (void)o.m.memory().write_bytes(dup, t.data(), title_bytes);
            (void)o.m.write_ptr(page->copy + L.title, dup);
        }
        const GuestAddr c = page->copy;
        page->flags = flags;
        page->hinstance = o.rd_ptr(c + L.hinstance);
        page->templ = o.rd_ptr(c + L.templ);
        page->icon = o.rd_ptr(c + L.icon);
        page->title = o.rd_ptr(c + L.title);
        page->dlgproc = o.rd_ptr(c + L.dlgproc);
        page->lparam = o.rd_ptr(c + L.lparam);
        page->callback = o.rd_ptr(c + L.callback);
        page->refparent = o.rd_ptr(c + L.refparent);
        const u32 v2 = o.x64 ? layout64::PROPSHEETPAGEW_V2_SIZE : layout32::PROPSHEETPAGEW_V2_SIZE;
        const u32 v3 = o.x64 ? layout64::PROPSHEETPAGEW_V3_SIZE : layout32::PROPSHEETPAGEW_V3_SIZE;
        if (size >= v2) {
            page->header_title = o.rd_ptr(c + L.header_title);
            page->header_subtitle = o.rd_ptr(c + L.header_subtitle);
        }
        if (size >= v3) page->actctx = o.rd_ptr(c + L.actctx);
        {
            std::lock_guard lock(o.mgr.mutex_);
            o.mgr.pages_[block] = page;
        }
        // PSPCB_ADDREF is a comctl32 5.80 addition: a V1-sized page does not
        // get it (H9); its PSPCB_CREATE / PSPCB_RELEASE still come.
        if (size > L.v1) (void)page_callback(o, *page, PSPCB_ADDREF);
        if ((flags & PSP_USEREFPARENT) && page->refparent != 0)
            (void)o.m.write_u32(page->refparent, o.rd32(page->refparent) + 1);
        return block;
    }

    static void release_page(SheetOps& o, const std::shared_ptr<Page>& p) {
        if (!p) return;
        (void)page_callback(o, *p, PSPCB_RELEASE);
        if ((p->flags & PSP_USEREFPARENT) && p->refparent != 0)
            (void)o.m.write_u32(p->refparent, o.rd32(p->refparent) - 1);
        {
            std::lock_guard lock(o.mgr.mutex_);
            o.mgr.pages_.erase(p->handle);
        }
        (void)o.call("kernel32.dll", "LocalFree", {p->handle});
    }

    static std::u16string load_string(SheetOps& o, Sheet& s, GuestAddr hinst, GuestAddr id) {
        Scratch sc(o, s);
        const GuestAddr buf = sc.alloc(1024 * 2);
        if (buf == 0) return {};
        const u64 n = o.call("user32.dll", "LoadStringW", {hinst, id & 0xFFFF, buf, 1024});
        return n ? read_w(o.m, buf) : std::u16string{};
    }

    static std::u16string text(SheetOps& o, Sheet& s, GuestAddr hinst, GuestAddr p, bool wide) {
        if (p == 0) return {};
        if (is_intresource(p)) return load_string(o, s, hinst, p);
        return wide ? read_w(o.m, p) : read_a(o.m, p);
    }

    /// The page's dialog template: pResource (PSP_DLGINDIRECT) or the
    /// pszTemplate resource of the page's module.
    static GuestAddr page_template(SheetOps& o, Sheet& s, Page& p) {
        if (p.flags & PSP_DLGINDIRECT) return p.templ;
        GuestAddr name = p.templ;
        Scratch sc(o, s);
        if (!is_intresource(name) && !p.wide) {
            name = sc.wstr(read_a(o.m, p.templ));
        }
        const u64 res = o.call("kernel32.dll", "FindResourceW", {p.hinstance, name, kRtDialog});
        if (res == 0) return 0;
        const u64 mem = o.call("kernel32.dll", "LoadResource", {p.hinstance, res});
        return mem ? static_cast<GuestAddr>(o.call("kernel32.dll", "LockResource", {mem})) : 0;
    }

    // ---- frame geometry -------------------------------------------------------

    static std::pair<i32, i32> dlu(SheetOps& o, Sheet& s, i32 cx, i32 cy) {
        Scratch sc(o, s);
        const GuestAddr r = sc.alloc(16);
        if (r == 0) return {cx, cy};
        (void)o.m.write_u32(r + 8, static_cast<u32>(cx));
        (void)o.m.write_u32(r + 12, static_cast<u32>(cy));
        (void)o.call("user32.dll", "MapDialogRect", {s.frame, r});
        return {static_cast<i32>(o.rd32(r + 8)), static_cast<i32>(o.rd32(r + 12))};
    }

    /// A frame template item's rectangle in pixels, through MapDialogRect
    /// (the dialog manager's MulDiv rounding), not the created window.
    static PsRect template_rect(SheetOps& o, Sheet& s, u32 id) {
        const auto items = is_wizard(s.flags) ? std::span<const FrameItem>(kWizardItems)
                                              : std::span<const FrameItem>(kPropItems);
        for (const FrameItem& it : items) {
            if (it.id != id) continue;
            Scratch sc(o, s);
            const GuestAddr r = sc.alloc(16);
            (void)o.m.write_u32(r, static_cast<u32>(it.x));
            (void)o.m.write_u32(r + 4, static_cast<u32>(it.y));
            (void)o.m.write_u32(r + 8, static_cast<u32>(it.x + it.cx));
            (void)o.m.write_u32(r + 12, static_cast<u32>(it.y + it.cy));
            (void)o.call("user32.dll", "MapDialogRect", {s.frame, r});
            PsRect out;
            out.x = static_cast<i32>(o.rd32(r));
            out.y = static_cast<i32>(o.rd32(r + 4));
            out.w = static_cast<i32>(o.rd32(r + 8)) - out.x;
            out.h = static_cast<i32>(o.rd32(r + 12)) - out.y;
            return out;
        }
        return {};
    }

    static PsRect client(SheetOps& o, Sheet& s) {
        Scratch sc(o, s);
        const GuestAddr r = sc.alloc(16);
        (void)o.call("user32.dll", "GetClientRect", {s.frame, r});
        return {0, 0, static_cast<i32>(o.rd32(r + 8)), static_cast<i32>(o.rd32(r + 12))};
    }

    /// The frame's window size for a client of w x h: AdjustWindowRectEx
    /// with the frame's own styles.
    static void resize_client(SheetOps& o, Sheet& s, i32 w, i32 h) {
        Scratch sc(o, s);
        const GuestAddr r = sc.alloc(16);
        (void)o.m.write_u32(r + 8, static_cast<u32>(w));
        (void)o.m.write_u32(r + 12, static_cast<u32>(h));
        const u64 style = o.get_long(s.frame, kGwlStyle) & 0xFFFFFFFFu;
        const u64 ex = o.get_long(s.frame, kGwlExStyle) & 0xFFFFFFFFu;
        (void)o.call("user32.dll", "AdjustWindowRectEx", {r, style, 0, ex});
        const i32 ww = static_cast<i32>(o.rd32(r + 8)) - static_cast<i32>(o.rd32(r));
        const i32 wh = static_cast<i32>(o.rd32(r + 12)) - static_cast<i32>(o.rd32(r + 4));
        (void)o.call("user32.dll", "SetWindowPos",
                     {s.frame, 0, 0, 0, static_cast<u32>(ww), static_cast<u32>(wh),
                      kSwpNoMove | kSwpNoZOrder | kSwpNoActivate});
    }

    static bool exterior_page(Sheet& s, const PsSheetPage& p) {
        return (s.flags & PSH_WIZARD97) && (p.page->flags & PSP_HIDEHEADER);
    }

    static PsRect page_rect(Sheet& s, i32 index) {
        if (index >= 0 && index < static_cast<i32>(s.pages.size()) && exterior_page(s, s.pages[index]))
            return s.exterior;
        return s.interior;
    }

    /// Sizes the frame from its pages (propsheet_frame_probe A, B, C, C2, C4,
    /// D, D2, D3, E, I1, I3): the page area is the largest page, at least the
    /// template's tab rectangle; everything below and right of it moves with
    /// it; hidden buttons give their slot to the buttons on their left.
    static void layout(SheetOps& o, Sheet& s) {
        i32 max_w = 0, max_h = 0, int_h = 0, ext_h = 0;
        for (i32 i = 0; i < static_cast<i32>(s.pages.size());) {
            PsSheetPage& sp = s.pages[i];
            const auto info = parse_template(o.m, page_template(o, s, *sp.page));
            if (!info) {
                // H3 / H4: a page without a template leaves the sheet before
                // it is shown.
                if (sp.hwnd == 0) remove_at(o, s, i, false);
                else ++i;
                continue;
            }
            ++i;
            const auto [w, h] = dlu(o, s, info->cx, info->cy);
            max_w = std::max(max_w, w);
            max_h = std::max(max_h, h);
            if (exterior_page(s, sp)) ext_h = std::max(ext_h, h);
            else int_h = std::max(int_h, h);
        }
        // The template's cx / cy are the client size (Learn: DLGTEMPLATE).
        const auto [cw0, ch0] = dlu(o, s, is_wizard(s.flags) ? 290 : 220, is_wizard(s.flags) ? 46 : 140);
        const PsRect c0{0, 0, cw0, ch0};
        const PsRect t0 = template_rect(o, s, kIdTab);
        const bool wizard = is_wizard(s.flags);
        std::vector<std::pair<u32, PsRect>> moved;
        auto rect_of = [&](u32 id) { return template_rect(o, s, id); };

        if (!wizard) {
            const i32 pw = std::max(t0.w, max_w), ph = std::max(t0.h, max_h);
            Scratch sc(o, s);
            const GuestAddr r = sc.alloc(16);
            (void)o.m.write_u32(r + 8, static_cast<u32>(pw));
            (void)o.m.write_u32(r + 12, static_cast<u32>(ph));
            (void)o.send(s.tab, TCM_ADJUSTRECT, 1, r);
            const i32 l = static_cast<i32>(o.rd32(r)), t = static_cast<i32>(o.rd32(r + 4));
            const i32 tw = static_cast<i32>(o.rd32(r + 8)) - l, th = static_cast<i32>(o.rd32(r + 12)) - t;
            s.interior = {t0.x - l, t0.y - t, pw, ph};
            s.exterior = s.interior;
            const i32 dx = tw - t0.w, dy = th - t0.h;
            o.move(s.tab, {t0.x, t0.y, tw, th});
            const u32 ids[4] = {kIdOk, kIdCancel, kIdApply, kIdHelp};
            PsRect slot[4];
            for (int i = 0; i < 4; ++i) {
                slot[i] = rect_of(ids[i]);
                slot[i].x += dx;
                slot[i].y += dy;
            }
            const i32 pitch = slot[1].x - slot[0].x;
            std::vector<u32> vis;
            for (u32 id : ids) {
                if (id == kIdApply && (s.flags & PSH_NOAPPLYNOW)) continue;
                if (id == kIdHelp && !s.help_shown) continue;
                vis.push_back(id);
            }
            const usize k = 4 - vis.size();
            for (u32 id : ids) {
                const auto it = std::find(vis.begin(), vis.end(), id);
                PsRect r2 = slot[0];
                if (it != vis.end()) r2.x = slot[static_cast<usize>(it - vis.begin()) + k].x;
                else { r2.x = slot[3].x + pitch; o.show(o.item(s.frame, id), kSwHide); }
                o.move(o.item(s.frame, id), r2);
            }
            resize_client(o, s, c0.w + dx, c0.h + dy);
            return;
        }

        const PsRect div0 = rect_of(kIdDivider);
        const PsRect line0 = rect_of(kIdHeaderLine);
        const i32 margin = div0.y - (t0.y + t0.h);  // 7 DLU
        i32 pw = std::max(t0.w, max_w);
        i32 dx = 0, dy = 0;
        PsRect div = div0;
        if (s.flags & PSH_WIZARD97) {
            const i32 ih = std::max(t0.h, int_h);
            const i32 top = line0.y + t0.y;
            const i32 div_y = std::max(top + ih + margin, ext_h);
            dx = pw - t0.w;
            const i32 cw = c0.w + dx;
            s.interior = {t0.x, div_y - margin - ih, pw, ih};
            s.exterior = {0, 0, cw, div_y};
            s.header = {0, 0, cw, line0.y};
            dy = div_y - div0.y;
            div = {0, div_y, cw, div0.h};
            o.move(s.tab, {t0.x, s.interior.y, t0.w, t0.h});
            // The line sits a margin above the interior pages (D: 36, D3: 93).
            o.move(o.item(s.frame, kIdHeaderLine), {0, s.interior.y - margin, cw, line0.h});
            s.header = {0, 0, cw, s.interior.y - margin};
        } else if (s.flags & PSH_WIZARD_LITE) {
            pw = std::max(c0.w, max_w);
            const i32 ph = std::max(t0.h, max_h);
            s.interior = {0, 0, pw, ph};
            s.exterior = s.interior;
            dx = pw - c0.w;
            dy = ph - div0.y;
            div = {0, ph, pw + dlu(o, s, 4, 0).first, div0.h};  // E: overhangs the client by 4 DLU
            // E: the tab spans the template's client width down to its divider.
            o.move(s.tab, {0, 0, c0.w, div0.y});
            o.show(o.item(s.frame, kIdHeaderLine), kSwHide);
        } else {
            const i32 ph = std::max(t0.h, max_h);
            s.interior = {t0.x, t0.y, pw, ph};
            s.exterior = s.interior;
            dx = pw - t0.w;
            dy = ph - t0.h;
            div = {div0.x, div0.y + dy, div0.w + dx, div0.h};
            o.show(o.item(s.frame, kIdHeaderLine), kSwHide);
        }
        o.move(o.item(s.frame, kIdDivider), div);
        const u32 ids[5] = {kIdBack, kIdNext, kIdFinish, kIdCancel, kIdHelp};
        PsRect r[5];
        for (int i = 0; i < 5; ++i) {
            r[i] = rect_of(ids[i]);
            r[i].x += dx;
            r[i].y += dy;
        }
        const i32 pitch_help = r[4].x - r[3].x, pitch_finish = r[2].x - r[1].x;
        if (!s.help_shown) {
            for (PsRect& b : r) b.x += pitch_help;
            o.show(o.item(s.frame, kIdHelp), kSwHide);
        }
        if (!(s.flags & PSH_WIZARDHASFINISH)) {
            r[0].x += pitch_finish;
            r[1].x += pitch_finish;
            r[2].x = r[1].x;
            o.show(o.item(s.frame, kIdFinish), kSwHide);
        }
        for (int i = 0; i < 5; ++i) o.move(o.item(s.frame, ids[i]), r[i]);
        resize_client(o, s, c0.w + dx, c0.h + dy);
    }

    // ---- notifications --------------------------------------------------------

    static i64 notify(SheetOps& o, Sheet& s, i32 index, u32 code, u64 lp = 0) {
        if (index < 0 || index >= static_cast<i32>(s.pages.size()) || s.pages[index].hwnd == 0) return 0;
        Scratch sc(o, s);
        const u32 ps = o.ptr_size();
        const GuestAddr n = sc.alloc(ps * 4);
        (void)o.m.write_ptr(n, s.frame);                       // hdr.hwndFrom
        (void)o.m.write_ptr(n + ps, 0);                         // hdr.idFrom
        (void)o.m.write_u32(n + 2 * ps, code);                  // hdr.code
        (void)o.m.write_ptr(n + (o.x64 ? layout64::PSHNOTIFY_lParam_OFFSET : layout32::PSHNOTIFY_lParam_OFFSET), lp);
        return o.sres(o.send(s.pages[index].hwnd, kWmNotify, 0, n));
    }

    static void button_pressed(SheetOps& o, Sheet& s, u32 button) {
        if ((s.flags & PSH_USECALLBACK) && s.callback != 0)
            (void)o.call_addr(s.callback, {s.frame, PSCB_BUTTONPRESSED, button});
    }

    static bool kill_active(SheetOps& o, Sheet& s) {
        return s.current < 0 || notify(o, s, s.current, PSN_KILLACTIVE) == 0;
    }

    static void update_apply(SheetOps& o, Sheet& s) {
        bool any = false;
        for (const PsSheetPage& p : s.pages) any |= p.changed;
        o.enable(o.item(s.frame, kIdApply), any);
    }

    static std::u16string page_title(SheetOps& o, Sheet& s, Page& p) {
        if (p.flags & PSP_USETITLE) return text(o, s, p.hinstance, p.title, p.wide);
        const auto info = parse_template(o.m, page_template(o, s, p));
        return info ? info->title : std::u16string{};
    }

    static std::u16string properties_caption(const std::u16string& name) {
        return name + u" Properties";  // comctl32 en-US (A: "Probe Properties")
    }

    static void set_caption(SheetOps& o, Sheet& s, const std::u16string& t) {
        Scratch sc(o, s);
        (void)o.call("user32.dll", "SetWindowTextW", {s.frame, sc.wstr(t)});
    }

    static void insert_tab(SheetOps& o, Sheet& s, i32 index, const std::u16string& title) {
        Scratch sc(o, s);
        const GuestAddr it = sc.alloc(o.x64 ? layout64::TCITEMW_SIZE : layout32::TCITEMW_SIZE);
        (void)o.m.write_u32(it, TCIF_TEXT);
        (void)o.m.write_ptr(it + (o.x64 ? layout64::TCITEMW_pszText_OFFSET : layout32::TCITEMW_pszText_OFFSET),
                            sc.wstr(title));
        (void)o.send(s.tab, TCM_INSERTITEMW, static_cast<u32>(index), it);
    }

    // ---- page creation and activation ----------------------------------------

    enum class Create { Ok, Failed, Refused };

    static void remove_at(SheetOps& o, Sheet& s, i32 index, bool destroy_window) {
        PsSheetPage sp = s.pages[index];
        s.pages.erase(s.pages.begin() + index);
        (void)o.send(s.tab, TCM_DELETEITEM, static_cast<u32>(index), 0);
        if (s.current > index) --s.current;
        else if (s.current == index) s.current = -1;
        std::erase(s.zorder, sp.hwnd);
        if (destroy_window && sp.hwnd) (void)o.call("user32.dll", "DestroyWindow", {sp.hwnd});
        release_page(o, sp.page);
    }

    static Create ensure_created(SheetOps& o, Sheet& s, i32 index) {
        PsSheetPage& sp = s.pages[index];
        if (sp.hwnd) return Create::Ok;
        Page& p = *sp.page;
        if (page_callback(o, p, PSPCB_CREATE) == 0) {
            // H5: the page leaves the sheet and is released.
            remove_at(o, s, index, false);
            return Create::Refused;
        }
        const GuestAddr t = page_template(o, s, p);
        const auto info = parse_template(o.m, t);
        if (!info) {
            remove_at(o, s, index, false);
            return Create::Failed;
        }
        Scratch sc(o, s);
        const GuestAddr copy = sc.alloc(info->length);
        if (copy == 0) {
            remove_at(o, s, index, false);
            return Create::Failed;
        }
        std::vector<u8> bytes(info->length);
        (void)o.m.memory().read_bytes(t, bytes.data(), bytes.size());
        (void)o.m.memory().write_bytes(copy, bytes.data(), bytes.size());
        // A page is a DS_CONTROL child: the caption, popup and frame styles
        // go, WS_TABSTOP and WS_EX_CONTROLPARENT come (A: template 48c00044
        // -> page 40010444, ex 00010000).
        const u32 strip = kWsPopup | kWsCaption | kWsSysMenu | kWsThickFrame | kWsMinimizeBox |
                          kWsDisabled | kWsVisible | kDsModalFrame | kDsSysModal | kDsAbsAlign |
                          kDsCenter | kDsCenterMouse | kDsContextHelp;
        const u32 style = (info->style & ~strip) | kWsChild | kWsTabStop | kDsControl;
        const u32 exstyle = info->exstyle | kWsExControlParent;
        (void)o.m.write_u32(copy + (info->ex ? 12 : 0), style);
        (void)o.m.write_u32(copy + (info->ex ? 8 : 4), exstyle);
        u64 cookie = 0;
        const bool actctx = (p.flags & PSP_USEFUSIONCONTEXT) && p.actctx != 0;
        GuestAddr cookie_slot = actctx ? sc.alloc(8) : 0;
        if (actctx) {
            (void)o.call("kernel32.dll", "ActivateActCtx", {p.actctx, cookie_slot});
            cookie = o.rd_ptr(cookie_slot);
        }
        const u32 hwnd = static_cast<u32>(o.call(
            "user32.dll", p.wide ? "CreateDialogIndirectParamW" : "CreateDialogIndirectParamA",
            {p.hinstance, copy, s.frame, p.dlgproc, p.copy}));
        if (actctx) (void)o.call("kernel32.dll", "DeactivateActCtx", {0, cookie});
        // The page may have been removed or the sheet ended while its
        // WM_INITDIALOG ran; find it again by its handle.
        i32 at = -1;
        for (i32 i = 0; i < static_cast<i32>(s.pages.size()); ++i)
            if (s.pages[i].page.get() == &p) at = i;
        if (hwnd == 0 || at < 0) {
            if (at >= 0) remove_at(o, s, at, false);
            return Create::Failed;
        }
        s.pages[at].hwnd = hwnd;
        s.zorder.push_back(hwnd);
        if (exterior_page(s, s.pages[at]) && (s.flags & PSH_WATERMARK)) {
            const GuestAddr proc = static_cast<GuestAddr>(o.call_internal("VitreoPropSheetPageSubclassProc"));
            if (proc != 0 && o.mgr.owner_.set_window_subclass(hwnd, proc, 0x5053, s.frame)) {
                std::lock_guard lock(o.mgr.mutex_);
                o.mgr.exterior_[hwnd] = o.mgr.sheets_[s.frame];
            }
        }
        return Create::Ok;
    }

    static void update_wizard_chrome(SheetOps& o, Sheet& s) {
        if (!is_wizard(s.flags) || s.current < 0) return;
        PsSheetPage& sp = s.pages[s.current];
        std::u16string t = sp.title;
        set_caption(o, s, t.empty() ? s.caption : t);
        if (s.flags & PSH_WIZARD97) {
            const bool ext = exterior_page(s, sp);
            o.show(o.item(s.frame, kIdHeaderLine), ext ? kSwHide : kSwShowNa);
            o.show(s.tab, ext ? kSwHide : kSwShowNa);  // D: hidden on exterior pages
            Scratch sc(o, s);
            const GuestAddr r = sc.alloc(16);
            (void)o.m.write_u32(r + 8, static_cast<u32>(s.header.w));
            (void)o.m.write_u32(r + 12, static_cast<u32>(s.header.h));
            (void)o.call("user32.dll", "InvalidateRect", {s.frame, r, 1});
        }
    }

    static void initial_focus(SheetOps& o, Sheet& s) {
        if (s.current < 0) return;
        const u32 page = s.pages[s.current].hwnd;
        const u32 first = static_cast<u32>(o.call("user32.dll", "GetNextDlgTabItem", {page, 0, 0}));
        const u64 r = static_cast<u64>(notify(o, s, s.current, PSN_QUERYINITIALFOCUS, first));
        const u32 target = r != 0 ? static_cast<u32>(r) : first;
        if (target) (void)o.call("user32.dll", "SetFocus", {target});
    }

    /// Activates page @p index (no PSN_KILLACTIVE: the caller sent it).
    /// Wizards follow PSN_SETACTIVE's -1 / resource-id answers in @p dir.
    static Create activate(SheetOps& o, Sheet& s, i32 index, i32 dir) {
        for (u32 guard = 0; guard < 128; ++guard) {
            if (index < 0 || index >= static_cast<i32>(s.pages.size())) return Create::Failed;
            const Create c = ensure_created(o, s, index);
            if (c != Create::Ok) return c;
            PsSheetPage& sp = s.pages[index];
            const PsRect r = page_rect(s, index);
            (void)o.call("user32.dll", "SetWindowPos",
                         {sp.hwnd, 0, static_cast<u32>(r.x), static_cast<u32>(r.y), static_cast<u32>(r.w),
                          static_cast<u32>(r.h), kSwpNoActivate});
            std::erase(s.zorder, sp.hwnd);
            s.zorder.insert(s.zorder.begin(), sp.hwnd);
            const i64 res = notify(o, s, index, PSN_SETACTIVE);
            if (is_wizard(s.flags) && res == -1) {
                index += dir == 0 ? 1 : dir;
                continue;
            }
            if (is_wizard(s.flags) && res != 0) {
                const i32 to = index_of_id(s, static_cast<GuestAddr>(res));
                if (to >= 0 && to != index) { index = to; continue; }
            }
            const u32 old = s.current >= 0 && s.current < static_cast<i32>(s.pages.size())
                                ? s.pages[s.current].hwnd : 0;
            o.show(sp.hwnd, kSwShow);
            if (old && old != sp.hwnd) o.show(old, kSwHide);
            s.current = index;
            (void)o.send(s.tab, TCM_SETCURSEL, static_cast<u32>(index), 0);
            if (s.help_shown) o.enable(o.item(s.frame, kIdHelp), (sp.page->flags & PSP_HASHELP) != 0);
            update_wizard_chrome(o, s);
            initial_focus(o, s);
            return Create::Ok;
        }
        return Create::Failed;
    }

    static void reactivate_current(SheetOps& o, Sheet& s) {
        if (s.current < 0) return;
        (void)notify(o, s, s.current, PSN_SETACTIVE);
        initial_focus(o, s);
    }

    static i32 index_of_id(Sheet& s, GuestAddr id) {
        for (i32 i = 0; i < static_cast<i32>(s.pages.size()); ++i)
            if (s.pages[i].page->templ == id) return i;
        return -1;
    }
    static i32 index_of_page(Sheet& s, GuestAddr h) {
        for (i32 i = 0; i < static_cast<i32>(s.pages.size()); ++i)
            if (s.pages[i].page->handle == h) return i;
        return -1;
    }
    static i32 index_of_hwnd(Sheet& s, u32 h) {
        if (h == 0) return -1;
        for (i32 i = 0; i < static_cast<i32>(s.pages.size()); ++i)
            if (s.pages[i].hwnd == h) return i;
        return -1;
    }

    /// PSM_SETCURSEL / PSM_SETCURSELID / Ctrl+Tab (A, H4, H5).
    static u64 set_cur_sel(SheetOps& o, Sheet& s, i32 index) {
        if (!kill_active(o, s)) return 0;
        if (index < 0 || index >= static_cast<i32>(s.pages.size())) {
            reactivate_current(o, s);
            return 0;
        }
        const i32 dir = index >= s.current ? 1 : -1;
        const u32 old_hwnd = s.current >= 0 ? s.pages[s.current].hwnd : 0;
        const Create c = activate(o, s, index, dir);
        if (c == Create::Ok) return 1;
        s.current = index_of_hwnd(s, old_hwnd);
        if (s.current >= 0) (void)o.send(s.tab, TCM_SETCURSEL, static_cast<u32>(s.current), 0);
        if (c == Create::Refused) return 1;  // H5: no reactivation, TRUE
        reactivate_current(o, s);
        return 0;
    }

    // ---- ending -----------------------------------------------------------------

    static void end(SheetOps& o, Sheet& s, bool success) {
        (void)o;
        s.ended = true;
        if (s.restart) s.result = s.restart;
        else s.result = (success || s.applied) ? 1 : 0;
    }

    /// PSN_APPLY to every created page, in page order. FALSE when a page
    /// refuses (PSNRET_INVALID makes that page current, A).
    static bool apply_all(SheetOps& o, Sheet& s, bool ok) {
        for (i32 i = 0; i < static_cast<i32>(s.pages.size()); ++i) {
            if (s.pages[i].hwnd == 0) continue;
            const i64 r = notify(o, s, i, PSN_APPLY, ok ? 1 : 0);
            if (r == PSNRET_INVALID) {
                (void)activate(o, s, i, 0);
                return false;
            }
            if (r == PSNRET_INVALID_NOCHANGEPAGE) return false;
        }
        return true;
    }

    static u64 do_apply(SheetOps& o, Sheet& s) {
        if (!kill_active(o, s)) return 0;
        button_pressed(o, s, PSBTN_APPLYNOW);
        if (!apply_all(o, s, false)) return 0;
        s.applied = true;
        for (PsSheetPage& p : s.pages) p.changed = false;
        update_apply(o, s);
        reactivate_current(o, s);
        return 1;
    }

    static void do_cancel(SheetOps& o, Sheet& s, bool close_box) {
        if (notify(o, s, s.current, PSN_QUERYCANCEL) != 0) return;
        button_pressed(o, s, PSBTN_CANCEL);
        for (i32 i = 0; i < static_cast<i32>(s.pages.size()); ++i)
            if (s.pages[i].hwnd) (void)notify(o, s, i, PSN_RESET, close_box ? 1 : 0);
        end(o, s, false);
    }

    static void wizard_step(SheetOps& o, Sheet& s, bool next) {
        const i64 r = notify(o, s, s.current, next ? PSN_WIZNEXT : PSN_WIZBACK);
        if (r == -1) return;
        const i32 target = r == 0 ? s.current + (next ? 1 : -1) : index_of_id(s, static_cast<GuestAddr>(r));
        if (target < 0) return;  // C3: Back on the first page
        if (!kill_active(o, s)) return;
        if (target >= static_cast<i32>(s.pages.size())) {
            reactivate_current(o, s);  // C: Next on the last page
            return;
        }
        const u32 old_hwnd = s.current >= 0 ? s.pages[s.current].hwnd : 0;
        if (activate(o, s, target, next ? 1 : -1) != Create::Ok) {
            s.current = index_of_hwnd(s, old_hwnd);
            reactivate_current(o, s);
        }
    }

    static void button(SheetOps& o, Sheet& s, u32 id) {
        if (s.ended) return;
        switch (id) {
        case kIdOk:
            if (!kill_active(o, s)) return;
            button_pressed(o, s, PSBTN_OK);
            if (apply_all(o, s, true)) end(o, s, true);
            return;
        case kIdApply: (void)do_apply(o, s); return;
        case kIdCancel: do_cancel(o, s, false); return;
        case kIdHelp: (void)notify(o, s, s.current, PSN_HELP); return;
        case kIdBack: wizard_step(o, s, false); return;
        case kIdNext: wizard_step(o, s, true); return;
        case kIdFinish:
            if (notify(o, s, s.current, PSN_WIZFINISH) == 0) end(o, s, true);
            return;
        default: return;
        }
    }

    /// PSM_SETWIZBUTTONS (C: Back follows PSWIZB_BACK; FINISH or
    /// DISABLEDFINISH shows Finish in Next's place; after PSM_SETFINISHTEXT
    /// Back and Next stay hidden).
    static void set_wiz_buttons(SheetOps& o, Sheet& s, u32 f) {
        const u32 back = o.item(s.frame, kIdBack), next = o.item(s.frame, kIdNext),
                  fin = o.item(s.frame, kIdFinish);
        const bool has_finish = (s.flags & PSH_WIZARDHASFINISH) != 0;
        o.enable(back, (f & PSWIZB_BACK) != 0);
        const bool finish = s.finish_text || (f & (PSWIZB_FINISH | PSWIZB_DISABLEDFINISH)) != 0;
        if (finish) {
            o.enable(fin, (f & PSWIZB_FINISH) != 0 || (s.finish_text && !(f & PSWIZB_DISABLEDFINISH)));
            o.show(fin, kSwShowNa);
            if (!has_finish) {
                o.enable(next, false);
                o.show(next, kSwHide);
            } else {
                o.enable(next, (f & PSWIZB_NEXT) != 0);
            }
            (void)o.send(s.frame, kDmSetDefId, kIdFinish, 0);
        } else {
            o.enable(next, (f & PSWIZB_NEXT) != 0);
            o.show(next, kSwShowNa);
            if (!has_finish) o.show(fin, kSwHide);
            (void)o.send(s.frame, kDmSetDefId, kIdNext, 0);
        }
    }

    // ---- keyboard ---------------------------------------------------------------

    static u64 is_dialog_message(SheetOps& o, Sheet& s, GuestAddr msg) {
        if (msg == 0) return 0;
        const u32 ps = o.ptr_size();
        const u32 target = static_cast<u32>(o.rd_ptr(msg));
        const u32 message = o.rd32(msg + ps);
        const u64 wp = o.rd_ptr(msg + 2 * ps);
        (void)target;  // IsDialogMessage decides; PSN_TRANSLATEACCELERATOR comes first (A)
        // Ctrl+Tab / Ctrl+PageUp / Ctrl+PageDown first: no
        // PSN_TRANSLATEACCELERATOR for them (G1).
        if (message == kWmKeyDown && !is_wizard(s.flags) && !s.pages.empty()) {
            const bool ctrl = (o.call("user32.dll", "GetKeyState", {kVkControl}) & 0x8000) != 0;
            const bool shift = (o.call("user32.dll", "GetKeyState", {kVkShift}) & 0x8000) != 0;
            i32 delta = 0;
            if (ctrl && wp == kVkTab) delta = shift ? -1 : 1;
            else if (ctrl && wp == kVkNext) delta = 1;
            else if (ctrl && wp == kVkPrior) delta = -1;
            if (delta != 0) {
                const i32 n = static_cast<i32>(s.pages.size());
                (void)set_cur_sel(o, s, ((s.current < 0 ? 0 : s.current) + delta + n) % n);
                return 1;
            }
        }
        if (message >= kWmKeyFirst && message <= kWmKeyLast && s.current >= 0) {
            if (notify(o, s, s.current, PSN_TRANSLATEACCELERATOR, msg) == PSNRET_MESSAGEHANDLED) return 1;
        }
        return o.call("user32.dll", "IsDialogMessageW", {s.frame, msg}) != 0 ? 1 : 0;
    }

    // ---- painting (Wizard97 header and watermark) -------------------------------

    static GuestAddr bold_font(SheetOps& o, Sheet& s) {
        const u64 font = o.send(s.frame, kWmGetFont, 0, 0);
        Scratch sc(o, s);
        const GuestAddr lf = sc.alloc(92);
        if (font == 0 || o.call("gdi32.dll", "GetObjectW", {font, 92, lf}) == 0) return 0;
        (void)o.m.write_u32(lf + 16, kFwBold);
        return static_cast<GuestAddr>(o.call("gdi32.dll", "CreateFontIndirectW", {lf}));
    }

    static void draw_bitmap(SheetOps& o, Sheet& s, u64 hdc, GuestAddr bmp, const PsRect& dst, bool stretch) {
        if (bmp == 0) return;
        Scratch sc(o, s);
        const GuestAddr bm = sc.alloc(32);
        if (o.call("gdi32.dll", "GetObjectW", {bmp, o.x64 ? 32u : 24u, bm}) == 0) return;
        const i32 bw = static_cast<i32>(o.rd32(bm + 4)), bh = static_cast<i32>(o.rd32(bm + 8));
        const u64 mdc = o.call("gdi32.dll", "CreateCompatibleDC", {hdc});
        const u64 old = o.call("gdi32.dll", "SelectObject", {mdc, bmp});
        u64 oldpal = 0;
        if ((s.flags & PSH_USEHPLWATERMARK) && s.palette) {
            oldpal = o.call("gdi32.dll", "SelectPalette", {hdc, s.palette, 0});
            (void)o.call("gdi32.dll", "RealizePalette", {hdc});
        }
        if (stretch)
            (void)o.call("gdi32.dll", "StretchBlt", {hdc, static_cast<u32>(dst.x), static_cast<u32>(dst.y),
                                                     static_cast<u32>(dst.w), static_cast<u32>(dst.h), mdc, 0, 0,
                                                     static_cast<u32>(bw), static_cast<u32>(bh), kSrcCopy});
        else
            (void)o.call("gdi32.dll", "BitBlt", {hdc, static_cast<u32>(dst.x), static_cast<u32>(dst.y),
                                                 static_cast<u32>(std::min(bw, dst.w)),
                                                 static_cast<u32>(std::min(bh, dst.h)), mdc, 0, 0, kSrcCopy});
        if (oldpal) (void)o.call("gdi32.dll", "SelectPalette", {hdc, oldpal, 0});
        (void)o.call("gdi32.dll", "SelectObject", {mdc, old});
        (void)o.call("gdi32.dll", "DeleteDC", {mdc});
    }

    static bool paint_header(SheetOps& o, Sheet& s) {
        if (!(s.flags & PSH_WIZARD97) || s.current < 0 || exterior_page(s, s.pages[s.current])) return false;
        Scratch sc(o, s);
        const GuestAddr ps = sc.alloc(72);
        const u64 hdc = o.call("user32.dll", "BeginPaint", {s.frame, ps});
        if (hdc == 0) return false;
        const GuestAddr r = sc.alloc(16);
        (void)o.m.write_u32(r + 8, static_cast<u32>(s.header.w));
        (void)o.m.write_u32(r + 12, static_cast<u32>(s.header.h));
        (void)o.call("user32.dll", "FillRect", {hdc, r, o.call("user32.dll", "GetSysColorBrush", {kColorWindow})});
        const auto [u8x, u8y] = dlu(o, s, 8, 8);
        if (s.flags & PSH_HEADER) {
            Scratch inner(o, s);
            const GuestAddr bm = inner.alloc(32);
            i32 bw = 0, bh = 0;
            if (s.header_bmp && o.call("gdi32.dll", "GetObjectW", {s.header_bmp, o.x64 ? 32u : 24u, bm})) {
                bw = static_cast<i32>(o.rd32(bm + 4));
                bh = static_cast<i32>(o.rd32(bm + 8));
            }
            draw_bitmap(o, s, hdc, s.header_bmp,
                        {s.header.w - bw - u8x / 2, std::max(0, (s.header.h - bh) / 2), bw, bh}, false);
        }
        PsSheetPage& sp = s.pages[s.current];
        Page& p = *sp.page;
        const std::u16string title = sp.header_title ? *sp.header_title
                                     : (p.flags & PSP_USEHEADERTITLE) ? text(o, s, p.hinstance, p.header_title, p.wide)
                                                                      : std::u16string{};
        const std::u16string sub = sp.header_subtitle ? *sp.header_subtitle
                                   : (p.flags & PSP_USEHEADERSUBTITLE) ? text(o, s, p.hinstance, p.header_subtitle, p.wide)
                                                                       : std::u16string{};
        (void)o.call("gdi32.dll", "SetBkMode", {hdc, kTransparent});
        (void)o.call("gdi32.dll", "SetTextColor", {hdc, o.call("user32.dll", "GetSysColor", {kColorWindowText})});
        const u64 bold = bold_font(o, s);
        const u64 normal = o.send(s.frame, kWmGetFont, 0, 0);
        const u64 old = o.call("gdi32.dll", "SelectObject", {hdc, bold ? bold : normal});
        (void)o.m.write_u32(r, static_cast<u32>(u8x * 2));
        (void)o.m.write_u32(r + 4, static_cast<u32>(u8y / 2 + 2));
        (void)o.m.write_u32(r + 8, static_cast<u32>(s.header.w - u8x * 9));
        (void)o.m.write_u32(r + 12, static_cast<u32>(u8y * 2));
        (void)o.call("user32.dll", "DrawTextW", {hdc, sc.wstr(title), 0xFFFFFFFFull & (o.x64 ? ~0ull : 0xFFFFFFFFull),
                                                 r, kDtSingleLine | kDtNoPrefix | kDtEndEllipsis});
        (void)o.call("gdi32.dll", "SelectObject", {hdc, normal});
        (void)o.m.write_u32(r, static_cast<u32>(u8x * 3));
        (void)o.m.write_u32(r + 4, static_cast<u32>(u8y * 2));
        (void)o.m.write_u32(r + 12, static_cast<u32>(s.header.h));
        (void)o.call("user32.dll", "DrawTextW", {hdc, sc.wstr(sub), 0xFFFFFFFFull & (o.x64 ? ~0ull : 0xFFFFFFFFull),
                                                 r, kDtWordBreak | kDtNoPrefix});
        (void)o.call("gdi32.dll", "SelectObject", {hdc, old});
        if (bold) (void)o.call("gdi32.dll", "DeleteObject", {bold});
        (void)o.call("user32.dll", "EndPaint", {s.frame, ps});
        return true;
    }

    // ---- frame lifetime -----------------------------------------------------------

    static void init_frame(SheetOps& o, Sheet& s) {
        s.tab = o.item(s.frame, kIdTab);
        const u64 ex = o.get_long(s.frame, kGwlExStyle);
        o.set_long(s.frame, kGwlExStyle,
                   ex | kWsExControlParent | ((s.flags & PSH_RTLREADING) ? kWsExRtlReading : 0));
        o.set_long(s.tab, kGwlStyle, o.get_long(s.tab, kGwlStyle) | kWsClipSiblings | kTcsHotTrack);
        if (s.flags & PSH_USEHICON) {
            if (s.hicon) (void)o.send(s.frame, kWmSetIcon, kIconSmall, s.hicon);
        } else if ((s.flags & PSH_USEICONID) && s.icon_name) {
            const u64 cx = o.call("user32.dll", "GetSystemMetrics", {kSmCxSmIcon});
            const u64 cy = o.call("user32.dll", "GetSystemMetrics", {kSmCySmIcon});
            Scratch sc(o, s);
            GuestAddr name = s.icon_name;
            if (!is_intresource(name) && !s.wide) name = sc.wstr(read_a(o.m, s.icon_name));
            const u64 icon = o.call("user32.dll", "LoadImageW", {s.hinstance, name, kImageIcon, cx, cy, 0});
            if (icon) (void)o.send(s.frame, kWmSetIcon, kIconSmall, icon);
        }
        s.help_shown = (s.flags & PSH_HASHELP) != 0;
        for (PsSheetPage& sp : s.pages) {
            sp.title = page_title(o, s, *sp.page);
            s.help_shown |= (sp.page->flags & PSP_HASHELP) != 0;
            if (sp.page->flags & PSP_RTLREADING) unimplemented("PropertySheet: PSP_RTLREADING tab text direction");
        }
        for (i32 i = 0; i < static_cast<i32>(s.pages.size()); ++i) insert_tab(o, s, i, s.pages[i].title);
        if (!is_wizard(s.flags)) {
            set_caption(o, s, (s.flags & PSH_PROPTITLE) ? properties_caption(s.caption) : s.caption);
        } else {
            (void)o.send(s.frame, kDmSetDefId, kIdNext, 0);
            if ((s.flags & PSH_WIZARD97) && (s.flags & PSH_HEADER) && !(s.flags & PSH_USEHBMHEADER) &&
                s.header_bmp != 0) {
                s.header_bmp = static_cast<GuestAddr>(o.call("user32.dll", "LoadBitmapW", {s.hinstance, s.header_bmp}));
                s.own_header = true;
            }
            if ((s.flags & PSH_WIZARD97) && (s.flags & PSH_WATERMARK) && !(s.flags & PSH_USEHBMWATERMARK) &&
                s.watermark != 0) {
                s.watermark = static_cast<GuestAddr>(o.call("user32.dll", "LoadBitmapW", {s.hinstance, s.watermark}));
                s.own_watermark = true;
            }
        }
        layout(o, s);
        if ((s.flags & PSH_USECALLBACK) && s.callback)
            (void)o.call_addr(s.callback, {s.frame, PSCB_INITIALIZED, 0});
        // The start page, then the next creatable one (H3: none -> the sheet
        // ends with 0).
        i32 start = s.start;
        bool active = false;
        for (usize tries = s.pages.size() + 1; tries > 0 && !s.pages.empty(); --tries) {
            if (start >= static_cast<i32>(s.pages.size())) start = 0;
            const Create c = activate(o, s, start, 1);
            if (c == Create::Ok) { active = true; break; }
            if (c == Create::Failed && start < static_cast<i32>(s.pages.size()) &&
                s.pages[start].hwnd != 0) ++start;  // created but refused activation
        }
        if (!active) {
            end(o, s, false);
            return;
        }
        // PSP_PREMATURE pages are created now, hidden (A: p2 after p0).
        for (i32 i = 0; i < static_cast<i32>(s.pages.size()); ++i) {
            if ((s.pages[i].page->flags & PSP_PREMATURE) && s.pages[i].hwnd == 0) (void)ensure_created(o, s, i);
        }
    }

    static void destroy_frame(SheetOps& o, const std::shared_ptr<Sheet>& sp) {
        Sheet& s = *sp;
        // Pages go in z-order (A: p0 p2 p1), then release in reverse order.
        std::vector<u32> order;
        for (u32 h : s.zorder)
            if (index_of_hwnd(s, h) >= 0) order.push_back(h);
        for (u32 h : order) {
            {
                std::lock_guard lock(o.mgr.mutex_);
                o.mgr.exterior_.erase(h);
            }
            (void)o.call("user32.dll", "DestroyWindow", {h});
        }
        std::vector<PsSheetPage> pages;
        pages.swap(s.pages);
        for (auto it = pages.rbegin(); it != pages.rend(); ++it) release_page(o, it->page);
        if (s.own_header && s.header_bmp) (void)o.call("gdi32.dll", "DeleteObject", {s.header_bmp});
        if (s.own_watermark && s.watermark) (void)o.call("gdi32.dll", "DeleteObject", {s.watermark});
        s.own_header = s.own_watermark = false;
        if (!s.ended) end(o, s, false);
        s.current = -1;
    }

    // ---- PSM_* ------------------------------------------------------------------

    static std::optional<u64> psm(SheetOps& o, Sheet& s, u32 msg, u64 wp, u64 lp) {
        const i32 n = static_cast<i32>(s.pages.size());
        auto valid = [&](i64 i) { return i >= 0 && i < n; };
        switch (msg) {
        case PSM_SETCURSEL: {
            i32 index = static_cast<i32>(wp);
            if (lp != 0) index = index_of_page(s, static_cast<GuestAddr>(lp));
            return set_cur_sel(o, s, index);
        }
        case PSM_SETCURSELID: return set_cur_sel(o, s, index_of_id(s, static_cast<GuestAddr>(lp)));
        case PSM_REMOVEPAGE: {
            i32 index = static_cast<i32>(wp);
            if (lp != 0) index = index_of_page(s, static_cast<GuestAddr>(lp));
            if (!valid(index)) return 0;
            const Page* gone = s.pages[index].page.get();
            if (index == s.current) {
                // A: the page before it (or after the first) becomes current
                // first, then the removed page is destroyed and released.
                (void)kill_active(o, s);
                const i32 next = index > 0 ? index - 1 : (n > 1 ? 1 : -1);
                if (next >= 0) (void)activate(o, s, next, next > index ? 1 : -1);
            }
            for (i32 i = 0; i < static_cast<i32>(s.pages.size()); ++i) {
                if (s.pages[i].page.get() == gone) {
                    if (s.current == i) s.current = -1;
                    remove_at(o, s, i, true);
                    break;
                }
            }
            return 0;
        }
        case PSM_ADDPAGE:
        case PSM_INSERTPAGE: {
            auto page = find_page(o.mgr, static_cast<GuestAddr>(lp));
            if (!page || index_of_page(s, page->handle) >= 0) return 0;
            i32 at = n;
            if (msg == PSM_INSERTPAGE) {
                const i32 after = index_of_page(s, static_cast<GuestAddr>(wp));
                at = after >= 0 ? after + 1 : std::min<i32>(static_cast<i32>(wp), n);
            }
            PsSheetPage sp;
            sp.page = page;
            sp.title = page_title(o, s, *page);
            s.pages.insert(s.pages.begin() + at, sp);
            if (s.current >= at) ++s.current;
            insert_tab(o, s, at, sp.title);
            if (s.current >= 0) (void)o.send(s.tab, TCM_SETCURSEL, static_cast<u32>(s.current), 0);
            return 1;
        }
        case PSM_CHANGED:
        case PSM_UNCHANGED: {
            const i32 i = index_of_hwnd(s, static_cast<u32>(wp));
            if (i >= 0) s.pages[i].changed = msg == PSM_CHANGED;
            update_apply(o, s);
            return 0;
        }
        case PSM_RESTARTWINDOWS: s.restart |= ID_PSRESTARTWINDOWS; return 0;
        case PSM_REBOOTSYSTEM: s.restart |= ID_PSREBOOTSYSTEM; return 0;
        case PSM_CANCELTOCLOSE: {
            Scratch sc(o, s);
            (void)o.call("user32.dll", "SetWindowTextW", {o.item(s.frame, kIdOk), sc.wstr(u"Close")});
            o.enable(o.item(s.frame, kIdCancel), false);
            return 0;
        }
        case PSM_QUERYSIBLINGS:
            for (i32 i = 0; i < n; ++i) {
                if (s.pages[i].hwnd == 0) continue;
                const u64 r = o.send(s.pages[i].hwnd, PSM_QUERYSIBLINGS, wp, lp);
                if (r != 0) return r;
            }
            return 0;
        case PSM_APPLY: return do_apply(o, s);
        case PSM_SETTITLEA:
        case PSM_SETTITLEW: {
            const std::u16string t = text(o, s, s.hinstance, static_cast<GuestAddr>(lp), msg == PSM_SETTITLEW);
            s.caption = t;
            set_caption(o, s, (wp & PSH_PROPTITLE) ? properties_caption(t) : t);
            return 0;
        }
        case PSM_SETWIZBUTTONS: set_wiz_buttons(o, s, static_cast<u32>(lp)); return 0;
        case PSM_PRESSBUTTON: {
            static constexpr u32 ids[] = {kIdBack, kIdNext, kIdFinish, kIdOk, kIdApply, kIdCancel, kIdHelp};
            if (wp > PSBTN_MAX) return 0;
            // Pressed whatever its state (C: Next while hidden for Finish).
            button(o, s, ids[wp]);
            return 0;
        }
        case PSM_SETFINISHTEXTA:
        case PSM_SETFINISHTEXTW: {
            const std::u16string t = text(o, s, s.hinstance, static_cast<GuestAddr>(lp), msg == PSM_SETFINISHTEXTW);
            Scratch sc(o, s);
            const u32 fin = o.item(s.frame, kIdFinish);
            (void)o.call("user32.dll", "SetWindowTextW", {fin, sc.wstr(t)});
            s.finish_text = true;
            o.show(o.item(s.frame, kIdBack), kSwHide);
            o.show(o.item(s.frame, kIdNext), kSwHide);
            o.enable(fin, true);
            o.show(fin, kSwShowNa);
            (void)o.send(s.frame, kDmSetDefId, kIdFinish, 0);
            return 0;
        }
        case PSM_GETTABCONTROL: return s.tab;
        case PSM_ISDIALOGMESSAGE: return is_dialog_message(o, s, static_cast<GuestAddr>(lp));
        case PSM_GETCURRENTPAGEHWND:
            return (s.ended || !valid(s.current)) ? 0 : s.pages[s.current].hwnd;
        case PSM_SETHEADERTITLEA:
        case PSM_SETHEADERTITLEW:
        case PSM_SETHEADERSUBTITLEA:
        case PSM_SETHEADERSUBTITLEW: {
            if (!valid(static_cast<i64>(wp))) return 0;
            const bool wide = msg == PSM_SETHEADERTITLEW || msg == PSM_SETHEADERSUBTITLEW;
            PsSheetPage& sp = s.pages[wp];
            const std::u16string t = text(o, s, sp.page->hinstance, static_cast<GuestAddr>(lp), wide);
            if (msg == PSM_SETHEADERTITLEA || msg == PSM_SETHEADERTITLEW) sp.header_title = t;
            else sp.header_subtitle = t;
            update_wizard_chrome(o, s);
            return 0;
        }
        case PSM_HWNDTOINDEX: return static_cast<u64>(static_cast<i64>(index_of_hwnd(s, static_cast<u32>(wp))));
        case PSM_INDEXTOHWND: return valid(static_cast<i64>(wp)) ? s.pages[wp].hwnd : 0;
        case PSM_PAGETOINDEX: return static_cast<u64>(static_cast<i64>(index_of_page(s, static_cast<GuestAddr>(lp))));
        case PSM_INDEXTOPAGE: return valid(static_cast<i64>(wp)) ? s.pages[wp].page->handle : 0;
        case PSM_IDTOINDEX: return static_cast<u64>(static_cast<i64>(index_of_id(s, static_cast<GuestAddr>(lp))));
        case PSM_INDEXTOID:
            // A: a PSP_DLGINDIRECT page has no resource id (0).
            if (!valid(static_cast<i64>(wp)) || (s.pages[wp].page->flags & PSP_DLGINDIRECT)) return 0;
            return s.pages[wp].page->templ;
        case PSM_GETRESULT: return s.ended ? static_cast<u64>(s.result) : ~0ull;
        case PSM_RECALCPAGESIZES:
            layout(o, s);
            if (valid(s.current)) o.move(s.pages[s.current].hwnd, page_rect(s, s.current));
            return 0;  // A: RECALCPAGESIZES=0
        case PSM_SETNEXTTEXTW:
        case PSM_SHOWWIZBUTTONS:
        case PSM_ENABLEWIZBUTTONS:
        case PSM_SETBUTTONTEXTW:
            // Aero-wizard messages: no effect and 0 on any other sheet (D).
            return 0;
        default:
            return std::nullopt;
        }
    }
};

// =============================================================================
// Exports
// =============================================================================

PropertySheetManager::~PropertySheetManager() = default;

void PropertySheetManager::impl_CreatePropertySheetPage(Marshaler& m, bool wide) {
    SheetOps o(*this, m);
    // Windows leaves the last error alone on every failure
    // (propsheet_theme_session_probe createpage_*).
    m.set_return(SheetImpl::create_page(o, m.arg_ptr(0), wide));
}

void PropertySheetManager::impl_DestroyPropertySheetPage(Marshaler& m) {
    SheetOps o(*this, m);
    auto page = SheetImpl::find_page(*this, m.arg_ptr(0));
    if (!page) {
        m.set_return(0);
        return;
    }
    SheetImpl::release_page(o, page);
    m.set_return(1);
}

void PropertySheetManager::impl_PropertySheet(Marshaler& m, bool wide) {
    SheetOps o(*this, m);
    const GuestAddr psh = m.arg_ptr(0);
    const u64 fail = m.cpu_is_64bit() ? ~0ull : 0xFFFFFFFFull;
    m.set_return(fail);
    if (psh == 0) return;
    const HeaderLayout& L = header_layout(o.x64);
    const auto size_r = m.read_u32(psh);
    if (size_r.is_err() || size_r.value() < L.v1) return;  // H7: -1, last error untouched
    const u32 size = size_r.value();
    auto sheet = std::make_shared<Sheet>();
    Sheet& s = *sheet;
    s.wide = wide;
    s.x64 = o.x64;
    s.flags = o.rd32(psh + L.flags);
    if (s.flags & PSH_AEROWIZARD) {
        unimplemented("PropertySheet: PSH_AEROWIZARD (Windows builds the Aero wizard from DirectUI)");
        return;
    }
    s.modeless = (s.flags & PSH_MODELESS) != 0;
    s.owner = static_cast<u32>(o.rd_ptr(psh + L.parent));
    s.hinstance = o.rd_ptr(psh + L.hinstance);
    const GuestAddr icon = o.rd_ptr(psh + L.icon);
    if (s.flags & PSH_USEHICON) s.hicon = icon;
    else s.icon_name = icon;
    const GuestAddr caption = o.rd_ptr(psh + L.caption);
    const u32 npages = o.rd32(psh + L.npages);
    const GuestAddr start = o.rd_ptr(psh + L.start);
    const GuestAddr pages = o.rd_ptr(psh + L.pages);
    s.callback = o.rd_ptr(psh + L.callback);
    if (size >= L.v2) {
        s.watermark = o.rd_ptr(psh + L.watermark);
        s.palette = o.rd_ptr(psh + L.palette);
        s.header_bmp = o.rd_ptr(psh + L.header);
    }
    if (npages == 0 || pages == 0) return;  // H0: -1

    s.scratch = static_cast<GuestAddr>(o.call("kernel32.dll", "LocalAlloc", {kLptr, kScratchSize}));
    if (s.scratch == 0) return;
    auto free_scratch = [&] { (void)o.call("kernel32.dll", "LocalFree", {s.scratch}); s.scratch = 0; };

    // Pages: PSH_PROPSHEETPAGE walks the array by each element's dwSize and
    // creates a handle for each (A: PSPCB_ADDREF before PSCB_PRECREATE);
    // otherwise phpage handles, NULL or unknown ones skipped (H6). A page
    // structure below the V1 size is skipped (H2).
    if (s.flags & PSH_PROPSHEETPAGE) {
        const u32 v1 = page_layout(o.x64).v1;
        GuestAddr p = pages;
        for (u32 i = 0; i < npages && i < MAXPROPPAGES; ++i) {
            const u32 psz = o.rd32(p);
            const GuestAddr h = SheetImpl::create_page(o, p, wide);
            if (h != 0) {
                PsSheetPage sp;
                sp.page = SheetImpl::find_page(*this, h);
                s.pages.push_back(sp);
            }
            p += psz >= v1 ? psz : v1;
        }
    } else {
        for (u32 i = 0; i < npages && i < MAXPROPPAGES; ++i) {
            auto page = SheetImpl::find_page(*this, o.rd_ptr(pages + i * o.ptr_size()));
            if (!page) continue;
            PsSheetPage sp;
            sp.page = page;
            s.pages.push_back(sp);
        }
    }
    if (s.pages.empty()) {
        free_scratch();
        return;
    }
    s.caption = SheetImpl::text(o, s, s.hinstance, caption, wide);
    if (s.flags & PSH_USEPSTARTPAGE) {
        const std::u16string want = SheetImpl::text(o, s, s.hinstance, start, wide);
        for (i32 i = 0; i < static_cast<i32>(s.pages.size()); ++i) {
            std::u16string t = SheetImpl::page_title(o, s, *s.pages[i].page);
            auto low = [](std::u16string v) {
                for (char16_t& c : v) if (c >= u'A' && c <= u'Z') c = static_cast<char16_t>(c + 32);
                return v;
            };
            if (low(t) == low(want)) { s.start = i; break; }
        }
    } else {
        const u32 ns = static_cast<u32>(start);
        s.start = ns < s.pages.size() ? static_cast<i32>(ns) : 0;  // H1
    }
    // PSH_USEPAGELANG picks the frame template in the pages' language; Vitreo
    // carries one (en-US) frame template, which is therefore the match.

    // PSCB_PRECREATE gets the frame template and may edit it.
    const std::vector<u8> t = property_sheet_frame_template(s.flags);
    s.frame_template = s.scratch;
    (void)m.memory().write_bytes(s.frame_template, t.data(), t.size());
    s.scratch_used = static_cast<u32>((t.size() + 15) & ~15u);
    if ((s.flags & PSH_USECALLBACK) && s.callback)
        (void)o.call_addr(s.callback, {0, PSCB_PRECREATE, s.frame_template});

    const GuestAddr proc = static_cast<GuestAddr>(o.call_internal("VitreoPropSheetFrameProc"));
    if (proc == 0) {
        unimplemented("PropertySheet: frame dialog procedure is not registered");
        for (auto it = s.pages.rbegin(); it != s.pages.rend(); ++it) SheetImpl::release_page(o, it->page);
        free_scratch();
        return;
    }
    u64 cookie;
    {
        std::lock_guard lock(mutex_);
        cookie = next_cookie_++;
        pending_[cookie] = sheet;
    }
    const u32 frame = static_cast<u32>(o.call("user32.dll", "CreateDialogIndirectParamW",
                                              {s.hinstance, s.frame_template, s.owner, proc, cookie}));
    {
        std::lock_guard lock(mutex_);
        pending_.erase(cookie);
    }
    if (frame == 0) {
        for (auto it = s.pages.rbegin(); it != s.pages.rend(); ++it) SheetImpl::release_page(o, it->page);
        s.pages.clear();
        free_scratch();
        return;
    }
    if (s.modeless) {
        m.set_return(frame);
        return;
    }
    // Modal: the owner is disabled for the sheet's life (I1) and the sheet
    // runs its own loop through PSM_ISDIALOGMESSAGE until it ends.
    if (s.owner != 0 && o.enabled(s.owner)) {
        o.enable(s.owner, false);
        s.owner_disabled = true;
    }
    const GuestAddr msg = s.scratch + kScratchSize - 64;
    while (!s.ended && o.call("user32.dll", "IsWindow", {frame}) != 0) {
        const i64 r = o.sres(o.call("user32.dll", "GetMessageW", {msg, 0, 0, 0}));
        if (r == 0) {
            (void)o.call("user32.dll", "PostQuitMessage", {o.rd_ptr(msg + 2 * o.ptr_size())});
            break;
        }
        if (r < 0) break;
        if (o.send(frame, PSM_ISDIALOGMESSAGE, 0, msg) == 0) {
            (void)o.call("user32.dll", "TranslateMessage", {msg});
            (void)o.call("user32.dll", "DispatchMessageW", {msg});
        }
    }
    if (s.owner_disabled) o.enable(s.owner, true);
    if (o.call("user32.dll", "IsWindow", {frame}) != 0) (void)o.call("user32.dll", "DestroyWindow", {frame});
    if (!s.ended) SheetImpl::end(o, s, false);
    const i64 result = s.result;
    free_scratch();
    m.set_return(static_cast<u64>(result) & fail);
}

void PropertySheetManager::impl_FrameProc(Marshaler& m) {
    SheetOps o(*this, m);
    const u32 hwnd = static_cast<u32>(m.arg(0));
    const u32 msg = static_cast<u32>(m.arg(1));
    const u64 wp = m.arg(2), lp = m.arg(3);
    std::shared_ptr<Sheet> sp;
    {
        std::lock_guard lock(mutex_);
        if (msg == kWmInitDialog) {
            auto it = pending_.find(lp);
            if (it != pending_.end()) {
                sp = it->second;
                sheets_[hwnd] = sp;
            }
        } else if (auto it = sheets_.find(hwnd); it != sheets_.end()) {
            sp = it->second;
        }
    }
    m.set_return(0);
    if (!sp) return;
    Sheet& s = *sp;
    switch (msg) {
    case kWmInitDialog:
        s.frame = hwnd;
        SheetImpl::init_frame(o, s);
        m.set_return(0);  // the sheet set the focus itself
        return;
    case kWmCommand:
        if (((wp >> 16) & 0xFFFF) == 0) {
            SheetImpl::button(o, s, static_cast<u32>(wp & 0xFFFF));
            m.set_return(1);
        }
        return;
    case kWmClose:
        if (o.enabled(o.item(s.frame, kIdCancel)) || is_wizard(s.flags)) SheetImpl::do_cancel(o, s, true);
        m.set_return(1);
        return;
    case kWmNotify: {
        const u32 ps = o.ptr_size();
        if (lp == 0 || o.rd_ptr(static_cast<GuestAddr>(lp)) != s.tab) return;
        const u32 code = o.rd32(static_cast<GuestAddr>(lp) + 2 * ps);
        if (code == TCN_SELCHANGING) {
            const bool ok = SheetImpl::kill_active(o, s);
            if (!ok) {
                // Refused: the selection stays (and is put back when the tab
                // already moved before notifying).
                if (static_cast<i32>(o.send(s.tab, TCM_GETCURSEL, 0, 0)) != s.current) {
                    (void)o.send(s.tab, TCM_SETCURSEL, static_cast<u32>(s.current), 0);
                    s.revert_selchange = true;
                }
                o.set_long(s.frame, 0, 1);  // DWLP_MSGRESULT = TRUE
                m.set_return(1);
            }
        } else if (code == TCN_SELCHANGE) {
            if (s.revert_selchange) {
                s.revert_selchange = false;
                (void)o.send(s.tab, TCM_SETCURSEL, static_cast<u32>(s.current), 0);
                return;
            }
            const i32 to = static_cast<i32>(o.send(s.tab, TCM_GETCURSEL, 0, 0));
            const u32 old_hwnd = s.current >= 0 ? s.pages[s.current].hwnd : 0;
            if (SheetImpl::activate(o, s, to, to >= s.current ? 1 : -1) != SheetImpl::Create::Ok) {
                s.current = SheetImpl::index_of_hwnd(s, old_hwnd);
                if (s.current >= 0) (void)o.send(s.tab, TCM_SETCURSEL, static_cast<u32>(s.current), 0);
                SheetImpl::reactivate_current(o, s);
            }
        }
        return;
    }
    case kWmPaint:
        if (SheetImpl::paint_header(o, s)) m.set_return(1);
        return;
    case kWmDestroy: {
        SheetImpl::destroy_frame(o, sp);
        std::lock_guard lock(mutex_);
        sheets_.erase(hwnd);
        return;
    }
    case kWmNcDestroy: {
        std::lock_guard lock(mutex_);
        sheets_.erase(hwnd);
        return;
    }
    default:
        break;
    }
    if (msg >= PSM_SETCURSEL && msg <= PSM_SETBUTTONTEXTW) {
        const auto r = SheetImpl::psm(o, s, msg, wp, lp);
        if (r) {
            o.set_long(s.frame, 0, *r);  // DWLP_MSGRESULT
            m.set_return(1);
        }
    }
}

void PropertySheetManager::impl_PageSubclassProc(Marshaler& m) {
    SheetOps o(*this, m);
    const u32 hwnd = static_cast<u32>(m.arg(0));
    const u32 msg = static_cast<u32>(m.arg(1));
    const u64 wp = m.arg(2), lp = m.arg(3);
    std::shared_ptr<Sheet> sp;
    {
        std::lock_guard lock(mutex_);
        if (auto it = exterior_.find(hwnd); it != exterior_.end()) sp = it->second;
    }
    auto def = [&] { return o.call("comctl32.dll", "DefSubclassProc", {hwnd, msg, wp, lp}); };
    if (!sp) {
        m.set_return(def());
        return;
    }
    Sheet& s = *sp;
    switch (msg) {
    case kWmEraseBkgnd: {
        Scratch sc(o, s);
        const GuestAddr r = sc.alloc(16);
        (void)o.call("user32.dll", "GetClientRect", {hwnd, r});
        (void)o.call("user32.dll", "FillRect", {wp, r, o.call("user32.dll", "GetSysColorBrush", {kColorWindow})});
        const i32 h = static_cast<i32>(o.rd32(r + 12));
        Scratch inner(o, s);
        const GuestAddr bm = inner.alloc(32);
        if (s.watermark && o.call("gdi32.dll", "GetObjectW", {s.watermark, o.x64 ? 32u : 24u, bm})) {
            const i32 bw = static_cast<i32>(o.rd32(bm + 4)), bh = static_cast<i32>(o.rd32(bm + 8));
            const bool stretch = (s.flags & PSH_STRETCHWATERMARK) != 0;
            SheetImpl::draw_bitmap(o, s, wp, s.watermark, {0, 0, bw, stretch ? h : bh}, stretch);
        }
        m.set_return(1);
        return;
    }
    case kWmCtlColorStatic:
    case kWmCtlColorBtn:
    case kWmCtlColorEdit: {
        // A Wizard97 exterior (watermark) page is white: measured on Windows
        // 11, x86 = x64 (tools/oracle_probe/wizard97_colors_probe.c,
        // tests/oracle_data/wizard97_colors_probe{32,64}.expected). When
        // the page's DLGPROC leaves the message (returns 0) the control gets
        // the COLOR_WINDOW brush with COLOR_WINDOW behind its text and
        // COLOR_WINDOWTEXT for the text ("ext_watermark static/btn/edit").
        // When the DLGPROC answers, its text colour and background mode stand
        // but the brush is COLOR_BTNFACE with that colour as background
        // ("ext_custom static"). WM_CTLCOLORDLG keeps the default.
        // The DLGPROC is asked directly: DefDlgProc never answers 0 here.
        constexpr i32 kDwlpDlgProc = 1;  // DWLP_MSGRESULT + sizeof(LRESULT)
        const GuestAddr dlgproc = static_cast<GuestAddr>(o.call(
            "user32.dll", "GetWindowLongPtrW", {hwnd, static_cast<u64>(kDwlpDlgProc * o.ptr_size())}));
        const u64 answered = dlgproc != 0 ? o.call_addr(dlgproc, {hwnd, msg, wp, lp}) : 0;
        constexpr u32 kColorBtnFace = 15;
        const u32 color = answered != 0 ? kColorBtnFace : kColorWindow;
        if (answered == 0) {
            (void)o.call("gdi32.dll", "SetTextColor", {wp, o.call("user32.dll", "GetSysColor", {kColorWindowText})});
        }
        (void)o.call("gdi32.dll", "SetBkColor", {wp, o.call("user32.dll", "GetSysColor", {color})});
        m.set_return(o.call("user32.dll", "GetSysColorBrush", {color}));
        return;
    }
    case kWmNcDestroy: {
        (void)owner_.remove_window_subclass(hwnd, static_cast<GuestAddr>(o.call_internal("VitreoPropSheetPageSubclassProc")), 0x5053);
        {
            std::lock_guard lock(mutex_);
            exterior_.erase(hwnd);
        }
        m.set_return(def());
        return;
    }
    default:
        m.set_return(def());
        return;
    }
}

}  // namespace vitreo::winapi::comctl32
