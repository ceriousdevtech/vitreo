// SPDX-License-Identifier: LGPL-2.1-only

/// @file command_link.cpp
/// @brief Command link layout and drawing; the contract is in command_link.hpp.

#include "winapi/user32/painting/command_link.hpp"
#include "winapi/user32/painting/frame_drawing.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "windowing/contracts/bitmap_host.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <vector>

namespace vitreo::winapi::command_link {

namespace {

constexpr i32 kMarginX = 7, kMarginY = 10, kGlyphGap = 5, kNoteGap = 1;
constexpr i32 kArrow = 20, kShield = 16;
constexpr i32 kTitleHeight = -16, kNoteHeight = -12;  // Segoe UI (theme TMT_FONT / note)
constexpr u16 kRegular = 400;

constexpr u32 DT_WORDBREAK = 0x10, DT_CALCRECT = 0x400, DT_NOPREFIX = 0x800, DT_HIDEPREFIX = 0x100000;

/// The theme's TMT_TEXTCOLOR per CMDLS_* state (COLORREF).
u32 text_colour(State s) {
    switch (s) {
    case State::Hot: return 0x00E54A07;
    case State::Pressed: return 0x00732006;
    case State::Disabled: return 0x009C857E;
    case State::Normal:
    case State::Defaulted:
    default: return 0x00D77800;
    }
}

i32 text_left(bool shield) { return kMarginX + (shield ? kShield : kArrow) + kGlyphGap; }

struct Fonts {
    GdiManager& gdi;
    Handle title = 0, note = 0;
    explicit Fonts(GdiManager& g) : gdi(g) {
        title = gdi.create_font_w(kTitleHeight, kRegular, false, u"Segoe UI");
        note = gdi.create_font_w(kNoteHeight, kRegular, false, u"Segoe UI");
    }
    ~Fonts() {
        if (title != 0) (void)gdi.delete_object(title);
        if (note != 0) (void)gdi.delete_object(note);
    }
};

/// DT_CALCRECT box of @p text in @p font: width and height.
void calc(GdiManager& gdi, Handle dc, Handle font, std::u16string_view text, u32 format, i32 wrap_width, i32& w,
          i32& h) {
    const Handle old = gdi.select_object(dc, font);
    i32 left = 0, top = 0, right = wrap_width, bottom = 0;
    (void)gdi.draw_text_ex(dc, text, left, top, right, bottom, format | DT_CALCRECT, nullptr);
    (void)gdi.select_object(dc, old);
    w = right - left;
    h = bottom - top;
}

}  // namespace

Text split(std::u16string_view window_text, std::u16string_view bcm_note) {
    Text t;
    const usize nl = window_text.find(u'\n');
    std::u16string_view title = window_text.substr(0, nl);
    if (!title.empty() && title.back() == u'\r') title.remove_suffix(1);
    t.title.assign(title);
    if (!bcm_note.empty()) t.note.assign(bcm_note);
    else if (nl != std::u16string_view::npos) t.note.assign(window_text.substr(nl + 1));
    return t;
}

bool ideal_size(GdiManager& gdi, const Text& text, bool shield, i32 in_cx, i32& cx, i32& cy) {
    if (text.title.empty()) {
        // Measured: cxIdeal x 41, the note left out, except that a note of
        // several lines reports a height not explained by its lines (probe
        // "ideal t=3 n=3": 66).
        if (text.note.find(u'\n') != std::u16string::npos) {
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true)) {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED comctl32!BCM_GETIDEALSIZE: command link with "
                                     "an empty title and a note of several lines\n");
            }
            return false;
        }
        cx = in_cx;
        cy = 41;
        return true;
    }
    const Handle dc = gdi.create_compatible_dc(0);
    if (dc == 0) return false;
    Fonts fonts(gdi);
    const i32 fixed = text_left(shield) + kMarginX;
    u32 format = 0;
    i32 wrap = 0;
    if (in_cx > 0) {
        format = DT_WORDBREAK;
        wrap = std::max(1, in_cx - fixed);
    }
    i32 tw = 0, th = 0, nw = 0, nh = 0;
    calc(gdi, dc, fonts.title, text.title, format, wrap, tw, th);
    if (!text.note.empty()) calc(gdi, dc, fonts.note, text.note, format | DT_NOPREFIX, wrap, nw, nh);
    (void)gdi.delete_dc(dc);
    cx = in_cx > 0 ? std::min(in_cx, fixed + std::max(tw, nw)) : 0;
    cy = kMarginY + th + (text.note.empty() ? 0 : kNoteGap + nh) + kMarginY;
    return true;
}

void paint(GdiManager& gdi, windowing::BitmapHost* host, Handle dc, i32 width, i32 height, const Text& text,
           const PaintState& ps) {
    // The state's frame (theme BP_COMMANDLINK background).
    auto frame = [&](u32 colour) {
        (void)gdi.fill_rect_gdi(dc, 0, 0, width, 1, colour);
        (void)gdi.fill_rect_gdi(dc, 0, height - 1, width, height, colour);
        (void)gdi.fill_rect_gdi(dc, 0, 0, 1, height, colour);
        (void)gdi.fill_rect_gdi(dc, width - 1, 0, width, height, colour);
    };
    switch (ps.state) {
    case State::Hot: frame(0x00E5E5E5); break;
    case State::Pressed:
        (void)gdi.fill_rect_gdi(dc, 0, 0, width, height, 0x00E5E5E5);
        frame(0x00CCCCCC);
        break;
    case State::Defaulted: frame(0x00F5DDBF); break;
    default: break;
    }
    const u32 colour = text_colour(ps.state);
    // The glyph: the host's arrow or shield in the state's colour.
    const i32 glyph = ps.shield ? kShield : kArrow;
    if (host != nullptr) {
        std::vector<u8> rgba;
        const u32 glyph_colour = ps.state == State::Disabled ? 0x00CCCCCCu : colour;
        using G = windowing::BitmapHost::CommandLinkGlyph;
        if (host->render_command_link_glyph(ps.shield ? G::Shield : G::Arrow, glyph_colour, glyph, glyph, rgba)) {
            GdiManager::IconDraw icon;
            icon.width = static_cast<u32>(glyph);
            icon.height = static_cast<u32>(glyph);
            icon.color = rgba.data();
            icon.alpha = true;
            std::vector<u8> mask(static_cast<usize>(glyph) * glyph * 2, 0);
            icon.mask = mask.data();
            constexpr u32 DI_NORMAL = 3;
            (void)gdi.draw_icon(dc, kMarginX, kMarginY, glyph, glyph, icon, DI_NORMAL, 0, nullptr);
        }
    }
    // The title, then the note below it.
    Fonts fonts(gdi);
    const i32 left = text_left(ps.shield), right = std::max(left, width - kMarginX);
    (void)gdi.set_bk_mode(dc, 1);  // TRANSPARENT
    const u32 old_colour = gdi.set_text_color(dc, colour);
    const Handle old_font = gdi.select_object(dc, fonts.title);
    i32 l = left, t = kMarginY, r = right, b = std::max(kMarginY, height);
    const i32 th = gdi.draw_text_ex(dc, text.title, l, t, r, b, DT_WORDBREAK | (ps.hide_prefix ? DT_HIDEPREFIX : 0u),
                                    nullptr);
    if (!text.note.empty()) {
        (void)gdi.select_object(dc, fonts.note);
        l = left;
        t = kMarginY + th + kNoteGap;
        r = right;
        b = std::max(t, height);
        (void)gdi.draw_text_ex(dc, text.note, l, t, r, b, DT_WORDBREAK | DT_NOPREFIX, nullptr);
    }
    (void)gdi.select_object(dc, old_font);
    (void)gdi.set_text_color(dc, old_colour);
    if (ps.focus_rect && width > 6 && height > 6) {
        (void)user_draw::draw_focus_rect(gdi, dc, Rect{3, 3, width - 3, height - 3});
    }
}

}  // namespace vitreo::winapi::command_link
