// SPDX-License-Identifier: LGPL-2.1-only

/// @file gdi32_dc_state_palette_exports.cpp
/// @brief DC-state, clipping and palette exports.
///
/// GetDCOrgEx .. StretchDIBits: SaveDC/RestoreDC, Ellipse, clip
/// rectangles and regions, the Pinball palette block and the DIB
/// transfer calls.
///
/// One of the section registrars split out of make_gdi32_exports
/// (gdi32_registration.cpp); see gdi32_registration_internal.hpp. The entries
/// are pushed in their original order.

#include "winapi/core/export_table.hpp"
#include "winapi/graphics/gdi32/gdi32_registration_internal.hpp"
#include "winapi/graphics/gdi32/gdi32_internal.hpp"
#include "winapi/system/ntdll/error/error.hpp"

namespace vitreo::winapi::inline gdi32 {

namespace {

// ---- GetDCOrgEx(hdc, lppt) ----
void gdi32_GetDCOrgEx(Marshaler& m, GdiManager& mgr) {
    auto hdc = static_cast<Handle>(m.arg(0));
    auto lppt = m.arg_ptr(1);
    auto ok = mgr.get_dc_org_ex(hdc, lppt);
    m.set_return(ok ? 1u : 0u);
}

// ---- SaveDC(hdc) ---- returns save level or 0 on failure
void gdi32_SaveDC(Marshaler& m, GdiManager& mgr) {
    auto hdc = static_cast<Handle>(m.arg(0));
    auto level = mgr.save_dc(hdc);
    m.set_return(static_cast<u32>(level));
}

// ---- RestoreDC(hdc, nSavedDC) ----
void gdi32_RestoreDC(Marshaler& m, GdiManager& mgr) {
    auto hdc = static_cast<Handle>(m.arg(0));
    auto nSavedDC = static_cast<i32>(m.arg(1));
    auto ok = mgr.restore_dc(hdc, nSavedDC);
    m.set_return(ok ? 1u : 0u);
}

// ---- Ellipse(hdc, left, top, right, bottom) ----
void gdi32_Ellipse(Marshaler& m, GdiManager& mgr) {
    auto hdc    = static_cast<Handle>(m.arg(0));
    auto left   = static_cast<i32>(m.arg(1));
    auto top    = static_cast<i32>(m.arg(2));
    auto right  = static_cast<i32>(m.arg(3));
    auto bottom = static_cast<i32>(m.arg(4));
    auto ok = mgr.ellipse(hdc, left, top, right, bottom);
    m.set_return(ok ? 1u : 0u);
}

// ---- GdiFlush() ----
void gdi32_GdiFlush(Marshaler& m, GdiManager& mgr) {
    m.set_return(mgr.flush_pending_pixels() ? 1u : 0u);
}

// ---- ExcludeClipRect(hdc, left, top, right, bottom) ----
void gdi32_ExcludeClipRect(Marshaler& m, GdiManager& mgr) {
    auto hdc    = static_cast<Handle>(m.arg(0));
    auto left   = static_cast<i32>(m.arg(1));
    auto top    = static_cast<i32>(m.arg(2));
    auto right  = static_cast<i32>(m.arg(3));
    auto bottom = static_cast<i32>(m.arg(4));
    auto result = mgr.exclude_clip_rect(hdc, left, top, right, bottom);
    m.set_return(static_cast<u32>(result));
}

// ---- IntersectClipRect(hdc, left, top, right, bottom) ----
void gdi32_IntersectClipRect(Marshaler& m, GdiManager& mgr) {
    auto hdc    = static_cast<Handle>(m.arg(0));
    auto left   = static_cast<i32>(m.arg(1));
    auto top    = static_cast<i32>(m.arg(2));
    auto right  = static_cast<i32>(m.arg(3));
    auto bottom = static_cast<i32>(m.arg(4));
    auto result = mgr.intersect_clip_rect(hdc, left, top, right, bottom);
    m.set_return(static_cast<u32>(result));
}

// ---- GetClipBox(hdc, lpRect) ----
void gdi32_GetClipBox(Marshaler& m, GdiManager& mgr) {
    auto hdc    = static_cast<Handle>(m.arg(0));
    auto lpRect = m.arg_ptr(1);
    i32 left = 0, top = 0, right = 0, bottom = 0;
    auto result = mgr.get_clip_box(hdc, left, top, right, bottom);
    if (lpRect && result != RGN_ERROR) {
        // RECT struct: { LONG left; LONG top; LONG right; LONG bottom; }
        (void)m.write_u32(lpRect,      static_cast<u32>(left));
        (void)m.write_u32(lpRect + 4,  static_cast<u32>(top));
        (void)m.write_u32(lpRect + 8,  static_cast<u32>(right));
        (void)m.write_u32(lpRect + 12, static_cast<u32>(bottom));
    }
    m.set_return(static_cast<u32>(result));
}

// ---- SelectClipRgn(hdc, hrgn) ----
void gdi32_SelectClipRgn(Marshaler& m, GdiManager& mgr) {
    auto hdc  = static_cast<Handle>(m.arg(0));
    auto hrgn = static_cast<Handle>(m.arg(1));
    auto result = mgr.select_clip_rgn(hdc, hrgn);
    m.set_return(static_cast<u32>(result));
}

// ---- CreateRectRgn(left, top, right, bottom) ----
void gdi32_CreateRectRgn(Marshaler& m, GdiManager& mgr) {
    auto left   = static_cast<i32>(m.arg(0));
    auto top    = static_cast<i32>(m.arg(1));
    auto right  = static_cast<i32>(m.arg(2));
    auto bottom = static_cast<i32>(m.arg(3));
    auto h = mgr.create_rect_rgn(left, top, right, bottom);
    m.set_return(static_cast<u64>(h));
}

// ---- CreateRectRgnIndirect(lpRect) ----
void gdi32_CreateRectRgnIndirect(Marshaler& m, GdiManager& mgr) {
    auto lpRect = m.arg_ptr(0);
    i32 left = 0, top = 0, right = 0, bottom = 0;
    if (lpRect) {
        auto r_left   = m.read_u32(lpRect);
        auto r_top    = m.read_u32(lpRect + 4);
        auto r_right  = m.read_u32(lpRect + 8);
        auto r_bottom = m.read_u32(lpRect + 12);
        if (r_left.is_ok())   left   = static_cast<i32>(r_left.value());
        if (r_top.is_ok())    top    = static_cast<i32>(r_top.value());
        if (r_right.is_ok())  right  = static_cast<i32>(r_right.value());
        if (r_bottom.is_ok()) bottom = static_cast<i32>(r_bottom.value());
    }
    auto h = mgr.create_rect_rgn(left, top, right, bottom);
    m.set_return(static_cast<u64>(h));
}

// ---- GetBkMode(hdc) ----
void gdi32_GetBkMode(Marshaler& m, GdiManager& mgr) {
    auto hdc = static_cast<Handle>(m.arg(0));
    auto mode = mgr.get_bk_mode(hdc);
    m.set_return(static_cast<u32>(mode));
}

// ---- GetTextColor(hdc) ----
void gdi32_GetTextColor(Marshaler& m, GdiManager& mgr) {
    auto hdc = static_cast<Handle>(m.arg(0));
    auto color = mgr.get_text_color(hdc);
    m.set_return(color);
}

// --- Palette and DIB operations ---

// CreatePalette(lpLogPalette) → HPALETTE
void gdi32_CreatePalette(Marshaler& m, GdiManager& mgr) {
    auto lpLogPalette = m.arg_ptr(0);
    auto h = mgr.create_palette(lpLogPalette);
    m.set_return(static_cast<u64>(h));
}

// CreateHalftonePalette(hdc) → HPALETTE
void gdi32_CreateHalftonePalette(Marshaler& m, GdiManager& mgr) {
    auto hdc = static_cast<Handle>(m.arg(0));
    auto h = mgr.create_halftone_palette(hdc);
    m.set_return(static_cast<u64>(h));
}

// GetDIBColorTable(hdc, iStart, cEntries, prgbq) → UINT
void gdi32_GetDIBColorTable(Marshaler& m, GdiManager& mgr) {
    auto hdc = static_cast<Handle>(m.arg(0));
    auto iStart = static_cast<u32>(m.arg(1));
    auto cEntries = static_cast<u32>(m.arg(2));
    auto prgbq = m.arg_ptr(3);
    auto count = mgr.get_dib_color_table(hdc, iStart, cEntries, prgbq);
    m.set_return(static_cast<u64>(count));
}

// SelectPalette(hdc, hPal, bForceBackground) → HPALETTE
void gdi32_SelectPalette(Marshaler& m, GdiManager& mgr) {
    auto hdc = static_cast<Handle>(m.arg(0));
    auto hPal = static_cast<Handle>(m.arg(1));
    auto bForceBackground = m.arg(2) != 0;
    auto prev = mgr.select_palette(hdc, hPal, bForceBackground);
    m.set_return(static_cast<u64>(prev));
}

// RealizePalette(hdc) → UINT
void gdi32_RealizePalette(Marshaler& m, GdiManager& mgr) {
    auto hdc = static_cast<Handle>(m.arg(0));
    auto mapped = mgr.realize_palette(hdc);
    m.set_return(static_cast<u64>(mapped));
}

// GetPaletteEntries(hPal, iStart, cEntries, pPE) → UINT
void gdi32_GetPaletteEntries(Marshaler& m, GdiManager& mgr) {
    auto hPal = static_cast<Handle>(m.arg(0));
    auto iStart = static_cast<u32>(m.arg(1));
    auto cEntries = static_cast<u32>(m.arg(2));
    auto pPE = m.arg_ptr(3);
    auto count = mgr.get_palette_entries(hPal, iStart, cEntries, pPE);
    m.set_return(static_cast<u64>(count));
}

// SetPaletteEntries(hPal, iStart, cEntries, pPE) → UINT
void gdi32_SetPaletteEntries(Marshaler& m, GdiManager& mgr) {
    auto hPal = static_cast<Handle>(m.arg(0));
    auto iStart = static_cast<u32>(m.arg(1));
    auto cEntries = static_cast<u32>(m.arg(2));
    auto pPE = m.arg_ptr(3);
    auto count = mgr.set_palette_entries(hPal, iStart, cEntries, pPE);
    m.set_return(static_cast<u64>(count));
}

// ResizePalette(hPal, n) → BOOL
void gdi32_ResizePalette(Marshaler& m, GdiManager& mgr) {
    auto hPal = static_cast<Handle>(m.arg(0));
    auto cEntries = static_cast<u32>(m.arg(1));
    auto ok = mgr.resize_palette(hPal, cEntries);
    m.set_return(ok ? 1u : 0u);
}

// GetSystemPaletteEntries(hdc, iStart, cEntries, pPE) → UINT
void gdi32_GetSystemPaletteEntries(Marshaler& m, GdiManager& mgr) {
    auto hdc = static_cast<Handle>(m.arg(0));
    auto iStart = static_cast<u32>(m.arg(1));
    auto cEntries = static_cast<u32>(m.arg(2));
    auto pPE = m.arg_ptr(3);
    auto count = mgr.get_system_palette_entries(hdc, iStart, cEntries, pPE, &m);
    m.set_return(static_cast<u64>(count));
}

// SetSystemPaletteUse(hdc, uUsage) → UINT
void gdi32_SetSystemPaletteUse(Marshaler& m, GdiManager& mgr) {
    if (m.arg(0) == 0) { m.set_return(0); return; }
    auto hdc = static_cast<Handle>(m.arg(0));
    auto uUsage = static_cast<u32>(m.arg(1));
    auto prev = mgr.set_system_palette_use(hdc, uUsage);
    m.set_return(static_cast<u64>(prev));
}

// GetSystemPaletteUse(hdc) -> UINT
void gdi32_GetSystemPaletteUse(Marshaler& m, GdiManager& mgr) {
    const auto hdc = static_cast<Handle>(m.arg(0));
    m.set_return(static_cast<u64>(mgr.get_system_palette_use(hdc)));
}

// CreateDIBitmap(hdc, lpbmih, fdwInit, lpbInit, lpbmi, fuUsage) → HBITMAP
//
// MS Learn: with CBM_INIT this is CreateCompatibleBitmap + SetDIBits.
// Callers load a DIB through CreateDIBitmap(CBM_INIT=4). Ignoring
// lpbInit leaves the HBITMAP empty, and BitBlt/flush presents a blank
// window.
void gdi32_CreateDIBitmap(Marshaler& m, GdiManager& mgr) {
    u32 error=0;
    const Handle bitmap=mgr.create_dib_bitmap(static_cast<Handle>(m.arg(0)),
        m.arg_ptr(1),m.arg32(2),m.arg_ptr(3),m.arg_ptr(4),m.arg32(5),&error);
    if(error!=0)set_last_error(error);
    m.set_return(bitmap);
}

// StretchDIBits(hdc,xD,yD,wD,hD,xS,yS,wS,hS,lpBits,lpBMI,iUsage,dwRop) → int
void gdi32_StretchDIBits(Marshaler& m, GdiManager& mgr) {
    auto hdcDest = static_cast<Handle>(m.arg(0));
    auto xDest   = static_cast<i32>(m.arg(1));
    auto yDest   = static_cast<i32>(m.arg(2));
    auto wDest   = static_cast<i32>(m.arg(3));
    auto hDest   = static_cast<i32>(m.arg(4));
    auto xSrc    = static_cast<i32>(m.arg(5));
    auto ySrc    = static_cast<i32>(m.arg(6));
    auto wSrc    = static_cast<i32>(m.arg(7));
    auto hSrc    = static_cast<i32>(m.arg(8));
    auto lpBits  = m.arg_ptr(9);
    auto lpBMI   = m.arg_ptr(10);
    auto iUsage  = static_cast<u32>(m.arg(11));
    auto dwRop   = static_cast<u32>(m.arg(12));
    auto ret = mgr.stretch_dib_bits(m, hdcDest, xDest, yDest, wDest, hDest,
                                     xSrc, ySrc, wSrc, hSrc,
                                     lpBits, lpBMI, iUsage, dwRop);
    m.set_return(static_cast<u64>(static_cast<u32>(ret)));
}

constexpr ExportRow<GdiManager> kGdi32DcStatePaletteExports[] = {
    row<GdiManager, gdi32_GetDCOrgEx>("GetDCOrgEx", 46, 8),
    row<GdiManager, gdi32_SaveDC>("SaveDC", 0, 4),
    row<GdiManager, gdi32_RestoreDC>("RestoreDC", 0, 8),
    row<GdiManager, gdi32_Ellipse>("Ellipse", 0, 20),
    row<GdiManager, gdi32_GdiFlush>("GdiFlush", 0, 0),
    row<GdiManager, gdi32_ExcludeClipRect>("ExcludeClipRect", 0, 20),
    row<GdiManager, gdi32_IntersectClipRect>("IntersectClipRect", 0, 20),
    row<GdiManager, gdi32_GetClipBox>("GetClipBox", 0, 8),
    row<GdiManager, gdi32_SelectClipRgn>("SelectClipRgn", 0, 8),
    row<GdiManager, gdi32_CreateRectRgn>("CreateRectRgn", 0, 16),
    row<GdiManager, gdi32_CreateRectRgnIndirect>("CreateRectRgnIndirect", 0, 4),
    row<GdiManager, gdi32_GetBkMode>("GetBkMode", 0, 4),
    row<GdiManager, gdi32_GetTextColor>("GetTextColor", 0, 4),
    row<GdiManager, gdi32_CreatePalette>("CreatePalette", 0, 4),
    row<GdiManager, gdi32_CreateHalftonePalette>("CreateHalftonePalette", 0, 4),
    row<GdiManager, gdi32_GetDIBColorTable>("GetDIBColorTable", 0, 16),
    row<GdiManager, gdi32_SelectPalette>("SelectPalette", 0, 12),
    row<GdiManager, gdi32_RealizePalette>("RealizePalette", 0, 4),
    row<GdiManager, gdi32_GetPaletteEntries>("GetPaletteEntries", 0, 16),
    row<GdiManager, gdi32_SetPaletteEntries>("SetPaletteEntries", 0, 16),
    row<GdiManager, gdi32_ResizePalette>("ResizePalette", 0, 8),
    row<GdiManager, gdi32_GetSystemPaletteEntries>("GetSystemPaletteEntries", 0, 16),
    row<GdiManager, gdi32_SetSystemPaletteUse>("SetSystemPaletteUse", 0, 8),
    row<GdiManager, gdi32_GetSystemPaletteUse>("GetSystemPaletteUse", 0, 4),
    row<GdiManager, gdi32_CreateDIBitmap>("CreateDIBitmap", 0, 24),
    row<GdiManager, gdi32_StretchDIBits>("StretchDIBits", 0, 52),
};

}  // namespace

void add_gdi32_dc_state_palette_exports(DllExports& exports, GdiManager& mgr) {
    append_rows(exports, kGdi32DcStatePaletteExports, mgr);
}

}  // namespace vitreo::winapi::gdi32
