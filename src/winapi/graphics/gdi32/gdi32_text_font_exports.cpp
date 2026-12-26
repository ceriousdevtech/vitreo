// SPDX-License-Identifier: LGPL-2.1-only

/// @file gdi32_text_font_exports.cpp
/// @brief Text, glyph, font-resource and gamma-ramp exports.
///
/// GetCharABCWidthsW .. UnrealizeObject: character widths, glyph outlines
/// and indices, font resources, ANSI variants, and the device gamma ramp.
///
/// One of the section registrars split out of make_gdi32_exports
/// (gdi32_registration.cpp); see gdi32_registration_internal.hpp. The entries
/// are pushed in their original order.

#include "winapi/graphics/gdi32/gdi32_registration_internal.hpp"
#include "winapi/graphics/gdi32/gdi32_internal.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/system/ntdll/error/error.hpp"

namespace vitreo::winapi::inline gdi32 {

namespace {

// ------------------------------------------------------------------
// ASCII variants of existing wide functions, plus a few font-resource
// entry points.
// ------------------------------------------------------------------
void gdi32_GetCharABCWidthsW(Marshaler& m, GdiManager& mgr) { gdi_text_exports::get_char_abc_widths(mgr, m, true); }

void gdi32_GetCharABCWidthsA(Marshaler& m, GdiManager& mgr) { gdi_text_exports::get_char_abc_widths(mgr, m, false); }

// BOOL GetCharABCWidthsFloatW/A(HDC, UINT first, UINT last, LPABCFLOAT)
void gdi32_GetCharABCWidthsFloatW(Marshaler& m, GdiManager& mgr) {
    gdi_text_exports::get_char_abc_widths_float(mgr, m, true);
}
void gdi32_GetCharABCWidthsFloatA(Marshaler& m, GdiManager& mgr) {
    gdi_text_exports::get_char_abc_widths_float(mgr, m, false);
}

// BOOL GetCharWidthW/A / GetCharWidth32W/A(HDC, UINT first, UINT last, LPINT)
void gdi32_GetCharWidthW(Marshaler& m, GdiManager& mgr) {
    gdi_text_exports::get_char_width(mgr, m, true);
}
void gdi32_GetCharWidthA(Marshaler& m, GdiManager& mgr) {
    gdi_text_exports::get_char_width(mgr, m, false);
}
void gdi32_GetCharWidth32W(Marshaler& m, GdiManager& mgr) {
    gdi_text_exports::get_char_width(mgr, m, true);
}
void gdi32_GetCharWidth32A(Marshaler& m, GdiManager& mgr) {
    gdi_text_exports::get_char_width(mgr, m, false);
}

// BOOL GetCharABCWidthsI(HDC, UINT giFirst, UINT cgi, LPWORD pgi, LPABC)
// Glyph-index ABC widths. qwindows imports this; same synthetic metrics
// as GetCharABCWidthsW (abcA=0, abcB=8, abcC=0).
void gdi32_GetCharABCWidthsI(Marshaler& m, GdiManager& mgr) {
    if (m.arg(0) == 0) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    const u32 result = gdi_font_data::get_char_widths_i(mgr, m, true);
    // Success leaves the last error untouched (measured on Windows 11:
    // last_error_on_success_user_probe.expected).
    if (result == 0) set_last_error(error_codes::ERROR_INVALID_PARAMETER);
    m.set_return(result);
}

// BOOL GetCharWidthI(HDC, UINT giFirst, UINT cgi, LPWORD pgi, LPINT piWidths)
void gdi32_GetCharWidthI(Marshaler& m, GdiManager& mgr) {
    if (m.arg(0) == 0) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    const u32 result = gdi_font_data::get_char_widths_i(mgr, m, false);
    // Success leaves the last error untouched (measured on Windows 11:
    // last_error_on_success_user_probe.expected).
    if (result == 0) set_last_error(error_codes::ERROR_INVALID_PARAMETER);
    m.set_return(result);
}

// DWORD GetGlyphOutlineW(HDC, UINT uChar, UINT fuFormat,
//     LPGLYPHMETRICS, DWORD cjBuffer, LPVOID pvBuffer, const MAT2*)
// 7 args, stdcall_bytes=28. Qt qwindows calls this after ABC floats;
// missing-export returned GDI_ERROR (0xFFFFFFFF) and the process
// TerminateProcess'd itself with 0xc0000409.
// Registered for both GetGlyphOutlineW and GetGlyphOutlineA.
void gdi32_GetGlyphOutline(Marshaler& m, GdiManager& mgr) {
    constexpr u32 GDI_ERROR = 0xFFFFFFFFu;
    if (m.arg(0) == 0) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(GDI_ERROR);
        return;
    }
    if (m.arg_ptr(3) == 0 || m.arg_ptr(6) == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(GDI_ERROR);
        return;
    }
    const u32 result = gdi_font_data::get_glyph_outline(mgr, m);
    set_last_error(result == GDI_ERROR
                       ? error_codes::ERROR_CALL_NOT_IMPLEMENTED
                       : error_codes::ERROR_SUCCESS);
    m.set_return(result);
}

// ---- GetGlyphIndicesW/A(hdc, lpstr, c, pgi, fl) ----
void gdi32_GetGlyphIndicesW(Marshaler& m, GdiManager& mgr) {
    m.set_return(gdi_font_data::get_glyph_indices(mgr, m, true));
}
void gdi32_GetGlyphIndicesA(Marshaler& m, GdiManager& mgr) {
    m.set_return(gdi_font_data::get_glyph_indices(mgr, m, false));
}

void gdi32_EnumFontFamiliesExA(Marshaler& m, GdiManager& mgr) {
    // (hdc, lpLogfont, lpProc, lParam, dwFlags): font_enum.cpp. A NULL
    // LOGFONT enumerates every family ("NULL logfont ret=1").
    const GuestAddr lf = m.arg_ptr(1);
    GdiManager::FontInfo filter;
    filter.char_set = 1;  // DEFAULT_CHARSET
    if (lf != 0) filter = read_logfont(m, lf, false);
    m.set_return(static_cast<u32>(mgr.enum_font_families_ex(static_cast<Handle>(m.arg(0)), filter.face_name,
                                                            filter.char_set, m.arg_ptr(2), m.arg(3), false,
                                                            m.cpu_is_64bit())));
}

void gdi32_SetDCBrushColor(Marshaler& m, GdiManager& mgr) {
    m.set_return(static_cast<u64>(mgr.set_dc_brush_color(static_cast<Handle>(m.arg(0)),
                                                         m.arg32(1))));
}

void gdi32_ExtTextOutA(Marshaler& m, GdiManager& mgr) {
    gdi_text_exports::ext_text_out(mgr, m, false);
}

void gdi32_RemoveFontResourceA(Marshaler& m, GdiManager& mgr) { gdi_text_exports::remove_font_resource(mgr, m, false, false); }

void gdi32_AddFontResourceExA(Marshaler& m, GdiManager& mgr) { gdi_text_exports::add_font_resource(mgr, m, false, true); }

void gdi32_AddFontResourceExW(Marshaler& m, GdiManager& mgr) {
    gdi_text_exports::add_font_resource(mgr, m, true, true);
}
void gdi32_AddFontResourceW(Marshaler& m, GdiManager& mgr) { gdi_text_exports::add_font_resource(mgr, m, true, false); }
void gdi32_RemoveFontResourceExW(Marshaler& m, GdiManager& mgr) { gdi_text_exports::remove_font_resource(mgr, m, true, true); }
void gdi32_RemoveFontResourceW(Marshaler& m, GdiManager& mgr) { gdi_text_exports::remove_font_resource(mgr, m, true, false); }

void gdi32_AddFontResourceA(Marshaler& m, GdiManager& mgr) { gdi_text_exports::add_font_resource(mgr, m, false, false); }

// TEXTMETRICA is 53 bytes of data (56 with padding Windows leaves
// alone). Callers size a stack buffer to that padded size.
void gdi32_GetTextMetricsA(Marshaler& m, GdiManager& mgr) { gdi_text_exports::get_text_metrics(mgr, m, false); }

// CreateFontA(nHeight, nWidth, nEscapement, nOrientation, fnWeight,
//             fdwItalic, fdwUnderline, fdwStrikeOut, fdwCharSet,
//             fdwOutputPrecision, fdwClipPrecision, fdwQuality,
//             fdwPitchAndFamily, lpszFace)
//
// This previously discarded all 14 parameters and returned the constant
// 0x0CAF0F71 as a pseudo-HFONT. That handle was never entered into the font
// registry, so SelectObject did not recognise it as a font (it fell through
// to the brush branch) and get_dc_font_info returned null -- every font
// measured identically no matter what was requested.
//
// A caller sizes its dialog font by creating candidate fonts and
// measuring a sample string until the average character width fits, so a
// measurement that ignores the font never converges and it spins.
// Mirrors CreateFontW; only the face-name encoding differs and
// the face name is not yet used for selection.
void gdi32_CreateFontA(Marshaler& m, GdiManager& mgr) {
    m.set_return(static_cast<u64>(mgr.create_font(read_create_font_args(m, false))));
}

// ---- Gamma ramp ---------------------------------------------------------
//
// BOOL GetDeviceGammaRamp(HDC, LPVOID lpRamp)
// BOOL SetDeviceGammaRamp(HDC, LPVOID lpRamp)
//
// The ramp is WORD[3][256] -- 1536 bytes. Vitreo renders through Metal onto
// a compositing window server, where a process cannot take over the
// display's gamma table; there is no way to make SetDeviceGammaRamp's
// visible effect happen. Games treat the failure as "no gamma control
// available" and fall back to shader/software brightness, so reporting it
// is what keeps them correct. GetDeviceGammaRamp still fills in
// the identity ramp it would read on a display with no adjustment applied,
// which is a true description of the current state.
void gdi32_GetDeviceGammaRamp(Marshaler& m, GdiManager& mgr) {
    // A memory DC has no display gamma: FALSE, error untouched
    // (s3gdi_print_probe "GetDeviceGammaRamp(mem)=0 err=57005").
    const auto hdc = static_cast<Handle>(m.arg(0));
    const GuestAddr ramp = m.arg_ptr(1);
    if (!mgr.has_dc(hdc) || mgr.object_type(hdc) == 10 /* OBJ_MEMDC */ || ramp == 0) {
        m.set_return(0u);
        return;
    }
    for (u32 channel = 0; channel < 3; ++channel) {
        for (u32 index = 0; index < 256; ++index) {
            // The identity ramp maps index i to i * 257, filling the
            // 16-bit range exactly as an unadjusted display would.
            const auto value = static_cast<u16>(index * 257);
            const GuestAddr slot =
                ramp + (channel * 256 + index) * 2;
            if (m.write_u16(slot, value).is_err()) {
                m.set_return(0u);
                return;
            }
        }
    }
    m.set_return(1u);
}

void gdi32_SetDeviceGammaRamp(Marshaler& m) {
    (void)m.arg(0);
    (void)m.arg(1);
    VITREO_TRACE("[gdi32] SetDeviceGammaRamp -> FALSE (display gamma is "
                 "owned by the macOS window server)\n");
    m.set_return(0u);
}

// Brush calls are no-ops; truecolor palettes require no physical remap.
void gdi32_UnrealizeObject(Marshaler& m, GdiManager& mgr) {
    m.set_return(mgr.unrealize_object(static_cast<Handle>(m.arg(0))) ? 1u : 0u);
}

/// In the original push order; GetGlyphOutlineW/A share one implementation.
constexpr ExportRow<GdiManager> kGdi32TextFontExports[] = {
    row<GdiManager, gdi32_GetCharABCWidthsW>("GetCharABCWidthsW", 0, 16),
    row<GdiManager, gdi32_GetCharABCWidthsA>("GetCharABCWidthsA", 0, 16),
    row<GdiManager, gdi32_GetCharABCWidthsFloatW>("GetCharABCWidthsFloatW", 0, 16),
    row<GdiManager, gdi32_GetCharABCWidthsFloatA>("GetCharABCWidthsFloatA", 0, 16),
    row<GdiManager, gdi32_GetCharWidthW>("GetCharWidthW", 0, 16),
    row<GdiManager, gdi32_GetCharWidthA>("GetCharWidthA", 0, 16),
    row<GdiManager, gdi32_GetCharWidth32W>("GetCharWidth32W", 0, 16),
    row<GdiManager, gdi32_GetCharWidth32A>("GetCharWidth32A", 0, 16),
    row<GdiManager, gdi32_GetCharABCWidthsI>("GetCharABCWidthsI", 0, 20),
    row<GdiManager, gdi32_GetCharWidthI>("GetCharWidthI", 0, 20),
    row<GdiManager, gdi32_GetGlyphOutline>("GetGlyphOutlineW", 0, 28),
    row<GdiManager, gdi32_GetGlyphOutline>("GetGlyphOutlineA", 0, 28),
    row<GdiManager, gdi32_GetGlyphIndicesW>("GetGlyphIndicesW", 0, 20),
    row<GdiManager, gdi32_GetGlyphIndicesA>("GetGlyphIndicesA", 0, 20),
    row<GdiManager, gdi32_EnumFontFamiliesExA>("EnumFontFamiliesExA", 0, 20),
    row<GdiManager, gdi32_SetDCBrushColor>("SetDCBrushColor", 0, 8),
    row<GdiManager, gdi32_ExtTextOutA>("ExtTextOutA", 0, 32),
    row<GdiManager, gdi32_RemoveFontResourceA>("RemoveFontResourceA", 0, 4),
    row<GdiManager, gdi32_AddFontResourceExA>("AddFontResourceExA", 0, 12),
    row<GdiManager, gdi32_AddFontResourceExW>("AddFontResourceExW", 0, 12),
    row<GdiManager, gdi32_AddFontResourceW>("AddFontResourceW", 0, 4),
    row<GdiManager, gdi32_RemoveFontResourceExW>("RemoveFontResourceExW", 0, 12),
    row<GdiManager, gdi32_RemoveFontResourceW>("RemoveFontResourceW", 0, 4),
    row<GdiManager, gdi32_AddFontResourceA>("AddFontResourceA", 0, 4),
    row<GdiManager, gdi32_GetTextMetricsA>("GetTextMetricsA", 0, 8),
    row<GdiManager, gdi32_CreateFontA>("CreateFontA", 0, 56),
    row<GdiManager, gdi32_GetDeviceGammaRamp>("GetDeviceGammaRamp", 0, 8),
    row<GdiManager, gdi32_SetDeviceGammaRamp>("SetDeviceGammaRamp", 0, 8),
    row<GdiManager, gdi32_UnrealizeObject>("UnrealizeObject", 0, 4),
};

}  // namespace

void add_gdi32_text_font_exports(DllExports& exports, GdiManager& mgr) {
    append_rows(exports, kGdi32TextFontExports, mgr);
}

}  // namespace vitreo::winapi::gdi32
