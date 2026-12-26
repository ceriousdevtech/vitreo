// SPDX-License-Identifier: LGPL-2.1-only

/// @file gdi32_drawing_exports.cpp
/// @brief Pixel-format, bitmap and basic drawing exports.
///
/// ChoosePixelFormat .. StretchBlt: pixel formats, DIB sections, text
/// output, pens, brushes, BitBlt, PatBlt, StretchBlt and the text metric
/// queries.
///
/// One of the section registrars split out of make_gdi32_exports
/// (gdi32_registration.cpp); see gdi32_registration_internal.hpp. The entries
/// are pushed in their original order.

#include "winapi/core/export_table.hpp"
#include "winapi/graphics/gdi32/gdi32_registration_internal.hpp"
#include "winapi/graphics/gdi32/gdi32_internal.hpp"
#include "winapi/graphics/gdi32/gdi32_switches.hpp"
#include "winapi/graphics/gdi32/pixel_format_api.hpp"
#include "winapi/graphics/opengl32/gl_pixel_formats.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <cstdlib>

namespace vitreo::winapi::inline gdi32 {

namespace {

// ---- CreateDIBSection(hdc, bmi, usage, bits_ptr, section, offset) ----
void gdi32_CreateDIBSection(Marshaler& m, GdiManager& mgr) {
    u32 error = 0;
    const Handle h = mgr.create_dib_section(static_cast<Handle>(m.arg(0)), m.arg_ptr(1),
                                            m.arg32(2), m.arg_ptr(3), m.cpu_is_64bit(),
                                            m.arg_ptr(4), m.arg32(5), &error);
    if (h == 0 && error != 0) set_last_error(error);
    m.set_return(static_cast<u64>(h));
}

// ---- CreateFontW(14 params) ----
void gdi32_CreateFontW(Marshaler& m, GdiManager& mgr) {
    m.set_return(static_cast<u64>(mgr.create_font(read_create_font_args(m, true))));
}

// ---- CreateICW(driver, device, output, init_data) ----
void gdi32_CreateICW(Marshaler& m, GdiManager& mgr) {
    // Only the display is a device here: "DISPLAY" or \\.\DISPLAYn. A
    // printer name is ERROR_INVALID_PRINTER_NAME, as for a printer
    // Windows does not have ("CreateDCW(NoSuchPrinter)=NULL err=1801").
    const int kind = gdi_display_device(m, m.arg_ptr(0), true);
    if (kind <= 0) {
        if (kind < 0) set_last_error(error_codes::ERROR_INVALID_PRINTER_NAME);
        m.set_return(0u);
        return;
    }
    m.set_return(static_cast<u64>(mgr.create_ic_w()));
}

// ---- CreateICA -- ANSI CreateIC (Learn wingdi CreateICA) ----
// Same contract as CreateICW: information context for device-caps queries.
// ISRT.dll resolves this by name during DllMain; missing export aborts load.
void gdi32_CreateICA(Marshaler& m, GdiManager& mgr) {
    // Only the display is a device here: "DISPLAY" or \\.\DISPLAYn. A
    // printer name is ERROR_INVALID_PRINTER_NAME, as for a printer
    // Windows does not have ("CreateDCW(NoSuchPrinter)=NULL err=1801").
    const int kind = gdi_display_device(m, m.arg_ptr(0), false);
    if (kind <= 0) {
        if (kind < 0) set_last_error(error_codes::ERROR_INVALID_PRINTER_NAME);
        m.set_return(0u);
        return;
    }
    m.set_return(static_cast<u64>(mgr.create_ic_w()));
}

// ---- GetTextExtentPoint32W(hdc, string, count, size_ptr) ----
void gdi32_GetTextExtentPoint32W(Marshaler& m, GdiManager& mgr) {
    gdi_text_exports::get_text_extent_point(mgr, m, true, true);
}

// ---- RemoveFontMemResourceEx(handle) ----
void gdi32_RemoveFontMemResourceEx(Marshaler& m, GdiManager& mgr) {
    gdi_text_exports::remove_font_mem_resource_ex(mgr, m);
}

// ---- SwapBuffers(hdc) ----
void gdi32_SwapBuffers(Marshaler& m, GdiManager& mgr) {
    // A NULL DC, or one whose window has no pixel format, fails with
    // ERROR_INVALID_HANDLE (measured: last_error_on_success_user_probe,
    // and opengl32!wglSwapBuffers -- which SwapBuffers calls -- in
    // gfx_media_exports_probe.expected).
    const auto hdc = static_cast<Handle>(m.arg(0));
    // opengl32 owns the swap: the window's GL drawable exchanges and
    // presents (Opengl32Manager::swap_buffers, the same rule).
    if (const auto& swap = mgr.swap_buffers_handler()) {
        m.set_return(swap(hdc) ? 1 : 0);
        return;
    }
    const i32 index = hdc != 0 ? mgr.pixel_format(hdc) : 0;
    const gl::GlPixelFormat* format = index != 0 ? gl::gl_pixel_format(index) : nullptr;
    if (format == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    // A single-buffered format has no back buffer: FALSE with the last
    // error untouched (wgl_contract_probe64.expected swap-buffers-no-ctx-single).
    // A DC without a window succeeds (swap-buffers-memdc ret=1 gle=untouched).
    m.set_return(format->double_buffer || mgr.window_from_dc(hdc) == 0 ? 1 : 0);
}

// ---- TextOutW(hdc, x, y, string, count) ----
void gdi32_TextOutW(Marshaler& m, GdiManager& mgr) {
    gdi_text_exports::text_out(mgr, m, true);
}

// ---- TextOutA(hdc, x, y, lpString, count) ----
// ANSI sibling of TextOutW. PuTTY (an ANSI app) draws its config-dialog panel
// title via TextOutA; without this it was a missing-export stub, so the
// painted title never appeared.
void gdi32_TextOutA(Marshaler& m, GdiManager& mgr) {
    gdi_text_exports::text_out(mgr, m, false);
}

// ---- SetROP2(hdc, rop2) ----
void gdi32_SetROP2(Marshaler& m, GdiManager& mgr) {
    auto hdc  = static_cast<Handle>(m.arg(0));
    auto mode = static_cast<i32>(m.arg(1));
    auto prev = mgr.set_rop2(hdc, mode);
    m.set_return(static_cast<u64>(static_cast<u32>(prev)));
}

// ---- GetLayout(hdc) ----
void gdi32_GetLayout(Marshaler& m) {
    (void)m.arg(0); // hdc
    m.set_return(0u); // LAYOUT_LTR (left-to-right) -- all DCs default LTR
}

// ---- SetLayout(hdc, layout) ----
void gdi32_SetLayout(Marshaler& m) {
    (void)m.arg(0); // hdc
    (void)m.arg(1); // layout
    m.set_return(0u); // previous layout (always LTR)
}

// ---- LineTo(hdc, x, y) ----
void gdi32_LineTo(Marshaler& m, GdiManager& mgr) {
    auto hdc = static_cast<Handle>(m.arg(0));
    auto x   = static_cast<i32>(m.arg(1));
    auto y   = static_cast<i32>(m.arg(2));
    auto ok  = mgr.line_to(hdc, x, y);
    m.set_return(ok ? 1u : 0u);
}

// ---- CreatePen(style, width, color) ----
void gdi32_CreatePen(Marshaler& m, GdiManager& mgr) {
    auto style = static_cast<i32>(m.arg(0));
    auto width = static_cast<i32>(m.arg(1));
    auto color = static_cast<u32>(m.arg(2));
    auto h = mgr.create_pen(style, width, color);
    m.set_return(static_cast<u64>(h));
}

// CreatePenIndirect(const LOGPEN*). Learn: one pointer argument, NULL on
// failure. LOGPEN is lopnStyle, POINT lopnWidth (x is the width; y is
// unused), lopnColor. A NULL pointer fails and does not invent a last
// error the page does not name.
// https://learn.microsoft.com/en-us/windows/win32/api/wingdi/nf-wingdi-createpenindirect
// https://learn.microsoft.com/en-us/windows/win32/api/wingdi/ns-wingdi-logpen
void gdi32_CreatePenIndirect(Marshaler& m, GdiManager& mgr) {
    const GuestAddr pen = m.arg_ptr(0);
    if (pen == 0) {
        m.set_return(0);
        return;
    }
    const auto style = m.read_u32(pen);
    const auto width = m.read_u32(pen + 4);
    const auto color = m.read_u32(pen + 12);
    if (!style.is_ok() || !width.is_ok() || !color.is_ok()) {
        m.set_return(0);
        return;
    }
    m.set_return(static_cast<u64>(mgr.create_pen(
        static_cast<i32>(style.value()), static_cast<i32>(width.value()), color.value())));
}

// ---- CreateCompatibleBitmap(hdc, width, height) ----
void gdi32_CreateCompatibleBitmap(Marshaler& m, GdiManager& mgr) {
    // NULL or a stale DC: NULL with the last error untouched
    // (s3gdi_bitmap_probe "ccb NULL dc").
    auto hdc    = static_cast<Handle>(m.arg(0));
    auto width  = static_cast<i32>(m.arg32(1));
    auto height = static_cast<i32>(m.arg32(2));
    auto h = mgr.create_compatible_bitmap(hdc, width, height);
    if (h == 0 && hdc != 0 && (width < 0 || height < 0)) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
    }
    m.set_return(static_cast<u64>(h));
}

// ---- SetDIBitsToDevice(hdc, xDest, yDest, w, h, xSrc, ySrc, startScan, lines, bits, bmi, usage) ----
void gdi32_SetDIBitsToDevice(Marshaler& m, GdiManager& mgr) {
    auto hdc       = static_cast<Handle>(m.arg(0));
    auto xDest     = static_cast<i32>(m.arg(1));
    auto yDest     = static_cast<i32>(m.arg(2));
    auto w         = static_cast<u32>(m.arg(3));
    auto h         = static_cast<u32>(m.arg(4));
    auto xSrc      = static_cast<i32>(m.arg(5));
    auto ySrc      = static_cast<i32>(m.arg(6));
    auto startScan = static_cast<u32>(m.arg(7));
    auto cLines    = static_cast<u32>(m.arg(8));
    auto bits      = static_cast<GuestAddr>(m.arg(9));
    auto bmi       = static_cast<GuestAddr>(m.arg(10));
    auto usage     = static_cast<u32>(m.arg(11));
    auto ret = mgr.set_dib_bits_to_device(hdc, xDest, yDest, w, h,
                                           xSrc, ySrc, startScan, cLines,
                                           bits, bmi, usage);
    m.set_return(static_cast<u64>(static_cast<u32>(ret)));
}

// ---- SetDIBits(hdc, hbm, start, lines, bits, bmi, usage) ----
void gdi32_SetDIBits(Marshaler& m, GdiManager& mgr) {
    auto hdc       = static_cast<Handle>(m.arg(0));
    auto hbm       = static_cast<Handle>(m.arg(1));
    auto startScan = static_cast<u32>(m.arg(2));
    auto cLines    = static_cast<u32>(m.arg(3));
    auto bits      = static_cast<GuestAddr>(m.arg(4));
    auto bmi       = static_cast<GuestAddr>(m.arg(5));
    auto usage     = static_cast<u32>(m.arg(6));
    auto ret = mgr.set_dib_bits(hdc, hbm, startScan, cLines, bits, bmi,
                                usage);
    m.set_return(static_cast<u64>(static_cast<u32>(ret)));
}

// ---- GdiAlphaBlend -- gdi32 alias of msimg32!AlphaBlend (same ABI) ----
void gdi32_GdiAlphaBlend(Marshaler& m, GdiManager& mgr) {
    const u32 blend = m.arg32(10);  // BLENDFUNCTION by value
    const u32 error = mgr.alpha_blend_checked(
        static_cast<Handle>(m.arg(0)), static_cast<i32>(m.arg32(1)),
        static_cast<i32>(m.arg32(2)), static_cast<i32>(m.arg32(3)),
        static_cast<i32>(m.arg32(4)), static_cast<Handle>(m.arg(5)),
        static_cast<i32>(m.arg32(6)), static_cast<i32>(m.arg32(7)),
        static_cast<i32>(m.arg32(8)), static_cast<i32>(m.arg32(9)),
        static_cast<u8>(blend & 0xFF), static_cast<u8>((blend >> 16) & 0xFF),
        static_cast<u8>((blend >> 24) & 0xFF));
    if (error != 0 && error != 0xFFFFFFFFu) set_last_error(error);
    m.set_return(error == 0 ? 1u : 0u);
}

// ---- GdiGradientFill / GdiTransparentBlt -- the gdi32 entry points that
// msimg32!GradientFill / TransparentBlt forward to (same ABI and
// contract), on the same implementation msimg32 uses.
void gdi32_GdiGradientFill(Marshaler& m, GdiManager& mgr) {
    const u32 result = mgr.gradient_fill(static_cast<Handle>(m.arg(0)), m.arg_ptr(1),
                                         m.arg32(2), m.arg_ptr(3), m.arg32(4), m.arg32(5));
    if (result != 0 && result != 0xFFFFFFFFu) set_last_error(result);
    m.set_return(result == 0 ? 1u : 0u);
}

void gdi32_GdiTransparentBlt(Marshaler& m, GdiManager& mgr) {
    const bool ok = mgr.transparent_blt(
        static_cast<Handle>(m.arg(0)), static_cast<i32>(m.arg32(1)), static_cast<i32>(m.arg32(2)),
        static_cast<i32>(m.arg32(3)), static_cast<i32>(m.arg32(4)), static_cast<Handle>(m.arg(5)),
        static_cast<i32>(m.arg32(6)), static_cast<i32>(m.arg32(7)), static_cast<i32>(m.arg32(8)),
        static_cast<i32>(m.arg32(9)), m.arg32(10));
    m.set_return(ok ? 1u : 0u);
}

// ---- MoveToEx(hdc, x, y, lppt) ----
void gdi32_MoveToEx(Marshaler& m, GdiManager& mgr) {
    auto hdc  = static_cast<Handle>(m.arg(0));
    auto x    = static_cast<i32>(m.arg(1));
    auto y    = static_cast<i32>(m.arg(2));
    auto lppt = m.arg_ptr(3);
    i32 prev_x = 0, prev_y = 0;
    auto ok = mgr.move_to_ex(hdc, x, y, &prev_x, &prev_y);
    if (lppt) {
        (void)m.write_u32(lppt,     static_cast<u32>(prev_x));
        (void)m.write_u32(lppt + 4, static_cast<u32>(prev_y));
    }
    m.set_return(ok ? 1u : 0u);
}

// ---- GetCurrentPositionEx(hdc, lppt): the pen position MoveToEx,
// LineTo and TA_UPDATECP text move (s3gdi_textdraw_probe "updatecp after").
void gdi32_GetCurrentPositionEx(Marshaler& m, GdiManager& mgr) {
    const auto hdc = static_cast<Handle>(m.arg(0));
    const GuestAddr lppt = m.arg_ptr(1);
    i32 x = 0, y = 0;
    if (!mgr.current_position(hdc, x, y) || lppt == 0) {
        m.set_return(0u);
        return;
    }
    (void)m.write_u32(lppt, static_cast<u32>(x));
    (void)m.write_u32(lppt + 4, static_cast<u32>(y));
    m.set_return(1u);
}

// ---- SetPixel(hdc, x, y, color) ----
void gdi32_SetPixel(Marshaler& m, GdiManager& mgr) {
    auto hdc   = static_cast<Handle>(m.arg(0));
    auto x     = static_cast<i32>(m.arg(1));
    auto y     = static_cast<i32>(m.arg(2));
    auto color = static_cast<u32>(m.arg(3));
    auto ret   = mgr.set_pixel(hdc, x, y, color);
    m.set_return(static_cast<u64>(ret));
}

// ---- BitBlt(hdcDest, x, y, cx, cy, hdcSrc, x1, y1, rop) ----
void gdi32_BitBlt(Marshaler& m, GdiManager& mgr) {
    auto hdcDest = static_cast<Handle>(m.arg(0));
    if (hdcDest == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
    auto x       = static_cast<i32>(m.arg(1));
    auto y       = static_cast<i32>(m.arg(2));
    auto cx      = static_cast<i32>(m.arg(3));
    auto cy      = static_cast<i32>(m.arg(4));
    auto hdcSrc  = static_cast<Handle>(m.arg(5));
    auto x1      = static_cast<i32>(m.arg(6));
    auto y1      = static_cast<i32>(m.arg(7));
    auto rop     = static_cast<u32>(m.arg(8));
    static const bool gdi_diag_on = std::getenv("VITREO_GDI_DIAG") != nullptr;
    if (gdi_diag_on && m.has_cpu() &&
        !m.cpu_is_64bit()) {
        // cards.dll!cdtDrawExt retains its frame across the imported
        // BitBlt call. These values distinguish an upstream card/mode
        // selection error from a GDI bitmap-identity error.
        const auto frame = static_cast<GuestAddr>(
            static_cast<u32>(m.cpu()->gpr.rbp));
        const auto caller = m.read_u32(frame + 4);
        const auto card = m.read_u32(frame + 0x1c);
        const auto mode = m.read_u32(frame + 0x20);
        const auto record_ptr = m.read_u32(frame + 0x30);
        u16 record_word = 0xffffu;
        if (record_ptr) {
            record_word = m.read_u16(
                static_cast<GuestAddr>(record_ptr.value()))
                              .value_or(0xffffu);
        }
        VITREO_TRACE("[gdi-diag] BitBlt guest-frame ebp=0x%llx "
                     "caller=0x%x card=0x%x mode=0x%x "
                     "record=0x%x word=0x%x\n",
                     static_cast<unsigned long long>(frame),
                     caller.value_or(0xffffffffu),
                     card.value_or(0xffffffffu),
                     mode.value_or(0xffffffffu),
                     record_ptr.value_or(0xffffffffu),
                     record_word);
    }
    // Debug: log raw thunk parameters
    VITREO_TRACE( "[gdi] BitBlt raw: dest=0x%x x=%d y=%d cx=%d cy=%d src=0x%x x1=%d y1=%d rop=0x%x\n",
                 hdcDest, x, y, cx, cy, hdcSrc, x1, y1, rop);
    const bool dump_dc = switches::gdi32::dump_window_fb.is_set();
    if (dump_dc) {
        mgr.debug_report_dc_alpha(hdcSrc);
        mgr.debug_report_dc_alpha(hdcDest);
    }
    auto ok = mgr.bit_blt(hdcDest, x, y, cx, cy, hdcSrc, x1, y1, rop);
    m.set_return(ok ? 1u : 0u);
}

// ---- CreateSolidBrush(color) ----
void gdi32_CreateSolidBrush(Marshaler& m, GdiManager& mgr) {
    auto color = static_cast<u32>(m.arg(0));
    auto h = mgr.create_solid_brush(color);
    m.set_return(static_cast<u64>(h));
}

// ---- PatBlt(hdc, x, y, w, h, rop) ----
void gdi32_PatBlt(Marshaler& m, GdiManager& mgr) {
    auto hdc = static_cast<Handle>(m.arg(0));
    if (hdc == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
    auto x   = static_cast<i32>(m.arg(1));
    auto y   = static_cast<i32>(m.arg(2));
    auto w   = static_cast<i32>(m.arg(3));
    auto h   = static_cast<i32>(m.arg(4));
    auto rop = static_cast<u32>(m.arg(5));
    auto ok = mgr.pat_blt(hdc, x, y, w, h, rop);
    m.set_return(ok ? 1u : 0u);
}

// ---- SetBrushOrgEx(hdc, x, y, lppt) ----
void gdi32_SetBrushOrgEx(Marshaler& m, GdiManager& mgr) {
    auto hdc = static_cast<Handle>(m.arg(0));
    auto x   = static_cast<i32>(m.arg(1));
    auto y   = static_cast<i32>(m.arg(2));
    // lppt (arg3) -- old origin, we don't store it
    auto ok = mgr.set_brush_org_ex(hdc, x, y);
    m.set_return(ok ? 1u : 0u);
}

// ---- GetTextMetricsW(hdc, lptm) ----
void gdi32_GetTextMetricsW(Marshaler& m, GdiManager& mgr) {
    gdi_text_exports::get_text_metrics(mgr, m, true);
}

// Learn: https://learn.microsoft.com/en-us/windows/win32/api/wingdi/nf-wingdi-getoutlinetextmetricsw
void gdi32_GetOutlineTextMetricsW(Marshaler& m, GdiManager& mgr) {
    const auto hdc = static_cast<Handle>(m.arg(0));
    const auto cj = static_cast<u32>(m.arg(1));
    const GuestAddr potm = m.arg_ptr(2);
    m.set_return(mgr.get_outline_text_metrics(
        hdc, cj, potm, true, m.cpu_is_64bit()));
}

void gdi32_GetOutlineTextMetricsA(Marshaler& m, GdiManager& mgr) {
    const auto hdc = static_cast<Handle>(m.arg(0));
    const auto cj = static_cast<u32>(m.arg(1));
    const GuestAddr potm = m.arg_ptr(2);
    m.set_return(mgr.get_outline_text_metrics(
        hdc, cj, potm, false, m.cpu_is_64bit()));
}

// ---- LineDDA(xStart, yStart, xEnd, yEnd, lpProc, lData) ----
// Stub -- skip the per-pixel callback. Real Windows returns 0 when
// lpProc is NULL (no last_error change).
void gdi32_LineDDA(Marshaler& m) {
    if (m.arg(4) == 0) { m.set_return(0); return; }
    m.set_return(1u);
}

// ---- PtVisible(hdc, x, y) ----
void gdi32_PtVisible(Marshaler& m, GdiManager& mgr) {
    auto hdc = static_cast<Handle>(m.arg(0));
    auto x   = static_cast<i32>(m.arg(1));
    auto y   = static_cast<i32>(m.arg(2));
    m.set_return(mgr.pt_visible(hdc, x, y) ? 1u : 0u);
}

// ---- GetPixel(hdc, x, y) ----
void gdi32_GetPixel(Marshaler& m, GdiManager& mgr) {
    auto hdc = static_cast<Handle>(m.arg(0));
    auto x   = static_cast<i32>(m.arg(1));
    auto y   = static_cast<i32>(m.arg(2));
    m.set_return(static_cast<u64>(mgr.get_pixel(hdc, x, y)));
}

// ---- GetObjectA(hObj, cbBuffer, lpvObject) ----
void gdi32_GetObjectA(Marshaler& m, GdiManager& mgr) {
    auto hObj   = static_cast<Handle>(m.arg(0));
    auto cb     = static_cast<i32>(m.arg32(1));
    auto lpObj  = m.arg_ptr(2);
    u32 error = 0;
    auto result = mgr.get_object(hObj, cb, lpObj, m.cpu_is_64bit(), false, &error);
    if (result == 0 && error != 0) set_last_error(error);
    m.set_return(static_cast<u64>(static_cast<u32>(result)));
}

// ---- StretchBlt(hdcDest, xd, yd, wd, hd, hdcSrc, xs, ys, ws, hs, rop) ----
void gdi32_StretchBlt(Marshaler& m, GdiManager& mgr) {
    auto hdcDest = static_cast<Handle>(m.arg(0));
    if (hdcDest == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
    auto xd      = static_cast<i32>(m.arg(1));
    auto yd      = static_cast<i32>(m.arg(2));
    auto wd      = static_cast<i32>(m.arg(3));
    auto hd      = static_cast<i32>(m.arg(4));
    auto hdcSrc  = static_cast<Handle>(m.arg(5));
    auto xs      = static_cast<i32>(m.arg(6));
    auto ys      = static_cast<i32>(m.arg(7));
    auto ws      = static_cast<i32>(m.arg(8));
    auto hs      = static_cast<i32>(m.arg(9));
    auto rop     = static_cast<u32>(m.arg(10));
    auto ok = mgr.stretch_blt(hdcDest, xd, yd, wd, hd, hdcSrc, xs, ys, ws, hs, rop);
    m.set_return(ok ? 1u : 0u);
}

constexpr ExportRow<GdiManager> kGdi32DrawingExports[] = {
    // ---- ChoosePixelFormat(hdc, pfd) ----
    // https://learn.microsoft.com/en-us/windows/win32/api/wingdi/nf-wingdi-choosepixelformat
    row<GdiManager, pixel_format_choose>("ChoosePixelFormat", 18, 8),
    row<GdiManager, gdi32_CreateDIBSection>("CreateDIBSection", 19, 24),
    row<GdiManager, gdi32_CreateFontW>("CreateFontW", 20, 56),
    row<GdiManager, gdi32_CreateICW>("CreateICW", 21, 16),
    row<GdiManager, gdi32_CreateICA>("CreateICA", 0, 16),
    row<GdiManager, gdi32_GetTextExtentPoint32W>("GetTextExtentPoint32W", 22, 16),
    row<GdiManager, gdi32_RemoveFontMemResourceEx>("RemoveFontMemResourceEx", 23, 4),
    // ---- SetPixelFormat(hdc, format, pfd) ----
    row<GdiManager, pixel_format_set>("SetPixelFormat", 24, 12),
    row<GdiManager, gdi32_SwapBuffers>("SwapBuffers", 25, 4),
    row<GdiManager, gdi32_TextOutW>("TextOutW", 26, 20),
    row<GdiManager, gdi32_TextOutA>("TextOutA", 0, 20),
    row<GdiManager, gdi32_SetROP2>("SetROP2", 27, 8),
    row<GdiManager, gdi32_GetLayout>("GetLayout", 28, 4),
    row<GdiManager, gdi32_SetLayout>("SetLayout", 29, 8),
    row<GdiManager, gdi32_LineTo>("LineTo", 30, 12),
    row<GdiManager, gdi32_CreatePen>("CreatePen", 31, 12),
    row<GdiManager, gdi32_CreatePenIndirect>("CreatePenIndirect", 0, 4),
    row<GdiManager, gdi32_CreateCompatibleBitmap>("CreateCompatibleBitmap", 32, 12),
    row<GdiManager, gdi32_SetDIBitsToDevice>("SetDIBitsToDevice", 33, 48),
    row<GdiManager, gdi32_SetDIBits>("SetDIBits", 0, 28),
    row<GdiManager, gdi32_GdiAlphaBlend>("GdiAlphaBlend", 0, 44),
    row<GdiManager, gdi32_GdiGradientFill>("GdiGradientFill", 0, 24),
    row<GdiManager, gdi32_GdiTransparentBlt>("GdiTransparentBlt", 0, 44),
    row<GdiManager, gdi32_MoveToEx>("MoveToEx", 34, 16),
    row<GdiManager, gdi32_GetCurrentPositionEx>("GetCurrentPositionEx", 0, 8),
    row<GdiManager, gdi32_SetPixel>("SetPixel", 35, 16),
    row<GdiManager, gdi32_BitBlt>("BitBlt", 36, 36),
    row<GdiManager, gdi32_CreateSolidBrush>("CreateSolidBrush", 37, 4),
    row<GdiManager, gdi32_PatBlt>("PatBlt", 38, 24),
    row<GdiManager, gdi32_SetBrushOrgEx>("SetBrushOrgEx", 39, 16),
    row<GdiManager, gdi32_GetTextMetricsW>("GetTextMetricsW", 40, 8),
    row<GdiManager, gdi32_GetOutlineTextMetricsW>("GetOutlineTextMetricsW", 0, 12),
    row<GdiManager, gdi32_GetOutlineTextMetricsA>("GetOutlineTextMetricsA", 0, 12),
    row<GdiManager, gdi32_LineDDA>("LineDDA", 41, 24),
    row<GdiManager, gdi32_PtVisible>("PtVisible", 42, 12),
    row<GdiManager, gdi32_GetPixel>("GetPixel", 43, 12),
    row<GdiManager, gdi32_GetObjectA>("GetObjectA", 44, 12),
    row<GdiManager, gdi32_StretchBlt>("StretchBlt", 45, 44),
};

}  // namespace

void add_gdi32_drawing_exports(DllExports& exports, GdiManager& mgr) {
    append_rows(exports, kGdi32DrawingExports, mgr);
}

}  // namespace vitreo::winapi::gdi32
