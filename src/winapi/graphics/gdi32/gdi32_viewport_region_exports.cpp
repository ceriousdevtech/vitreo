// SPDX-License-Identifier: LGPL-2.1-only

/// @file gdi32_viewport_region_exports.cpp
/// @brief Viewport, window-origin and region exports.
///
/// ExtTextOutW .. GetTextCharsetInfo: the "New GDI32 API stubs" block --
/// viewport and window origin/extent, region construction, pattern and
/// hatch brushes, font enumeration and charset translation. Reads
/// GdiManager::m_dc_states and m_region_objects directly.
///
/// One of the section registrars split out of make_gdi32_exports
/// (gdi32_registration.cpp); see gdi32_registration_internal.hpp. The entries
/// are pushed in their original order.
///
/// The handlers that read GdiManager's private DC and region state
/// (Set/OffsetViewportOrgEx, Set/OffsetWindowOrgEx, CombineRgn) stay lambdas
/// inside add_gdi32_viewport_region_exports, the function GdiManager names as
/// a friend; the rest are table rows, split around them so the order holds.

#include "winapi/graphics/gdi32/gdi32_registration_internal.hpp"
#include "winapi/graphics/gdi32/gdi32_internal.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"

#include <cstdio>
#include <cstdlib>
#include <vector>

namespace vitreo::winapi::inline gdi32 {

namespace {

void gdi32_ExtTextOutW(Marshaler& m, GdiManager& mgr) {
    gdi_text_exports::ext_text_out(mgr, m, true);
}

// ---- Escape(hdc, nEscape, cbInput, lpszInData, lpszOutData) ----
void gdi32_Escape(Marshaler& m) {
    (void)m.arg(0); (void)m.arg(1); (void)m.arg(2);
    (void)m.arg(3); (void)m.arg(4);
    m.set_return(0);
}

// ---- SetViewportExtEx(hdc, x, y, lpsize) ----
void gdi32_SetViewportExtEx(Marshaler& m, GdiManager& mgr) { gdi_geometry_exports::set_extent(mgr, m, true); }

// ---- ScaleViewportExtEx(hdc, xNum, xDenom, yNum, yDenom, lpsize) ----
void gdi32_ScaleViewportExtEx(Marshaler& m) {
    if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
    (void)m.arg(1); (void)m.arg(2);
    (void)m.arg(3); (void)m.arg(4); (void)m.arg(5);
    m.set_return(1);
}

// ---- SetWindowExtEx(hdc, x, y, lpsize) ----
void gdi32_SetWindowExtEx(Marshaler& m, GdiManager& mgr) { gdi_geometry_exports::set_extent(mgr, m, false); }

// ---- ScaleWindowExtEx(hdc, xNum, xDenom, yNum, yDenom, lpsize) ----
void gdi32_ScaleWindowExtEx(Marshaler& m) {
    if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
    (void)m.arg(1); (void)m.arg(2);
    (void)m.arg(3); (void)m.arg(4); (void)m.arg(5);
    m.set_return(1);
}

// ---- ExtSelectClipRgn(hdc, hrgn, fnMode) ----
void gdi32_ExtSelectClipRgn(Marshaler& m, GdiManager& mgr) {
    auto hdc    = static_cast<Handle>(m.arg(0));
    auto hrgn   = static_cast<Handle>(m.arg(1));
    auto fnMode = static_cast<i32>(m.arg(2));
    auto result = mgr.ext_select_clip_rgn(hdc, hrgn, fnMode);
    m.set_return(static_cast<u32>(result));
}

// ---- CreatePatternBrush(hbmp) ----
void gdi32_CreatePatternBrush(Marshaler& m, GdiManager& mgr) {
    const auto bitmap = static_cast<Handle>(m.arg(0));
    const auto h = mgr.create_pattern_brush(bitmap);
    VITREO_TRACE("[gdi] CreatePatternBrush bitmap=0x%x -> 0x%x\n",
                 bitmap, h);
    m.set_return(static_cast<u64>(h));
}

// ---- GetObjectType(hgdiobj) ----
void gdi32_GetObjectType(Marshaler& m, GdiManager& mgr) {
    m.set_return(mgr.object_type(static_cast<Handle>(m.arg(0))));
}

// ---- CreateHatchBrush(iHatch, color) ----
void gdi32_CreateHatchBrush(Marshaler& m, GdiManager& mgr) {
    m.set_return(static_cast<u64>(mgr.create_hatch_brush(m.arg32(0), m.arg32(1))));
}

// ---- SetRectRgn(hrgn, left, top, right, bottom) ----
void gdi32_SetRectRgn(Marshaler& m, GdiManager& mgr) { m.set_return(mgr.set_rect_region(static_cast<Handle>(m.arg(0)), static_cast<i32>(m.arg32(1)), static_cast<i32>(m.arg32(2)), static_cast<i32>(m.arg32(3)), static_cast<i32>(m.arg32(4))) ? 1u : 0u); }

// ---- DPtoLP(hdc, lpPoints, nCount) ----
void gdi32_DPtoLP(Marshaler& m, GdiManager& mgr) { gdi_geometry_exports::convert_points(mgr, m, true); }

// ---- SetDIBColorTable(hdc, iStart, cEntries, prgbq) ----
void gdi32_SetDIBColorTable(Marshaler& m) {
    (void)m.arg(0); (void)m.arg(1); (void)m.arg(2); (void)m.arg(3);
    m.set_return(0);
}

// ---- EnumFontFamiliesExW(hdc, lpLogfont, lpProc, lParam, dwFlags) ----
void gdi32_EnumFontFamiliesExW(Marshaler& m, GdiManager& mgr) {
    // (hdc, lpLogfont, lpProc, lParam, dwFlags): font_enum.cpp. A NULL
    // LOGFONT enumerates every family ("NULL logfont ret=1").
    const GuestAddr lf = m.arg_ptr(1);
    GdiManager::FontInfo filter;
    filter.char_set = 1;  // DEFAULT_CHARSET
    if (lf != 0) filter = read_logfont(m, lf, true);
    m.set_return(static_cast<u32>(mgr.enum_font_families_ex(static_cast<Handle>(m.arg(0)), filter.face_name,
                                                            filter.char_set, m.arg_ptr(2), m.arg(3), true,
                                                            m.cpu_is_64bit())));
}

// ---- CreateEllipticRgn(left, top, right, bottom) ----
void gdi32_CreateEllipticRgn(Marshaler& m, GdiManager& mgr) { m.set_return(static_cast<u64>(mgr.create_elliptic_region(static_cast<i32>(m.arg32(0)), static_cast<i32>(m.arg32(1)), static_cast<i32>(m.arg32(2)), static_cast<i32>(m.arg32(3))))); }

// ---- CreatePolygonRgn(lppt, cCount, fnPolyFillMode) ----
void gdi32_CreatePolygonRgn(Marshaler& m, GdiManager& mgr) { gdi_geometry_exports::create_polygon_rgn(mgr, m, false); }

// ---- Polyline(hdc, lppt, cCount) ----
void gdi32_Polyline(Marshaler& m, GdiManager& mgr) { gdi_geometry_exports::poly_points(mgr, m, gdi_geometry_exports::PolyKind::Polyline); }

// ---- Polygon(hdc, lppt, cCount) ----
void gdi32_Polygon(Marshaler& m, GdiManager& mgr) { gdi_geometry_exports::poly_points(mgr, m, gdi_geometry_exports::PolyKind::Polygon); }

// The face-name argument of EnumFonts/EnumFontFamilies (A: ACP, W:
// UTF-16). False after setting the error and the 0 return for a name
// that cannot be read or converted. A present but empty name is not the
// NULL "one font per typeface" request: Windows makes no callback and
// returns 1 (enumfontfamilies_legacy*.expected "empty family"). An empty
// face would take the NULL path, so keep a name no family matches.
bool read_face(Marshaler& m, bool wide, GuestAddr name, std::u16string& face) {
    const auto text = wide ? m.read_wide_string(name) : m.read_ansi_string(name);
    if (!text.is_ok()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return false;
    }
    const auto& bytes = text.value();
    std::vector<u16> wide_name(bytes.size() + 1);
    const auto converted = codepage::multi_byte_to_wide(
        wide ? codepage::kCpUtf8 : codepage::ansi_code_page(), 0,
        reinterpret_cast<const u8*>(bytes.data()), bytes.size(),
        wide_name.data(), wide_name.size());
    if (!converted.ok()) {
        set_last_error(converted.error);
        m.set_return(0);
        return false;
    }
    usize count = converted.count;
    while (count > 0 && wide_name[count - 1] == 0) --count;
    face.assign(wide_name.data(), wide_name.data() + count);
    if (face.empty()) face.push_back(u'\uFFFF');
    return true;
}

// EnumFonts{A,W}(hdc, lpFaceName, lpProc, lParam). Learn: four arguments,
// the callback receives a LOGFONT and TEXTMETRIC (the prefixes of the
// structures EnumFontFamiliesEx already writes), and the return is the
// last callback result. A NULL face enumerates one font per typeface.
// A NULL DC fails with ERROR_INVALID_HANDLE. The generic missing-export
// stub pops nothing and returns 0xFFFFFFFF, which is not this contract.
// https://learn.microsoft.com/en-us/windows/win32/api/wingdi/nf-wingdi-enumfontsw
void enum_fonts(GdiManager& mgr, Marshaler& m, bool wide) {
    std::u16string face;
    if (const GuestAddr name = m.arg_ptr(1); name != 0 && !read_face(m, wide, name, face)) return;
    // DEFAULT_CHARSET: every charset the face claims, matching the
    // enumeration EnumFontFamiliesEx uses for an unspecified charset.
    m.set_return(static_cast<u32>(mgr.enum_font_families_ex(
        static_cast<Handle>(m.arg(0)), face, 1, m.arg_ptr(2), m.arg(3), wide,
        m.cpu_is_64bit())));
}
void gdi32_EnumFontsW(Marshaler& m, GdiManager& mgr) { enum_fonts(mgr, m, true); }
void gdi32_EnumFontsA(Marshaler& m, GdiManager& mgr) { enum_fonts(mgr, m, false); }

// EnumFontFamilies{A,W}(hdc, lpLogfont, lpProc, lParam). Learn: despite
// its name lpLogfont is the family-name string; NULL enumerates one font
// of each family, a name every font of that family; the callback gets an
// ENUMLOGFONT and a NEWTEXTMETRIC (prefixes of the -Ex structures) and
// the font type, and the return is the last callback's value.
// https://learn.microsoft.com/en-us/windows/win32/api/wingdi/nf-wingdi-enumfontfamiliesw
// Measured on Windows 11, x86 and x64 alike
// (tools/oracle_probe/enumfontfamilies_legacy{32,64}.expected): each
// style once in its first charset (font_enum.cpp), a missing or empty
// family returns 1 with no calls, a callback's 0 stops with 0, a NULL or
// invalid DC returns 0 with ERROR_INVALID_HANDLE, and the W form with a
// NULL family clears the last error (A leaves it).
void enum_font_families(GdiManager& mgr, Marshaler& m, bool wide) {
    std::u16string face;
    const GuestAddr name = m.arg_ptr(1);
    if (name != 0 && !read_face(m, wide, name, face)) return;
    const auto hdc = static_cast<Handle>(m.arg(0));
    if (wide && name == 0 && mgr.has_dc(hdc)) set_last_error(error_codes::ERROR_SUCCESS);
    m.set_return(static_cast<u32>(mgr.enum_font_families_ex(
        hdc, face, 1, m.arg_ptr(2), m.arg(3), wide, m.cpu_is_64bit(),
        /*one_charset_per_style=*/true)));
}
void gdi32_EnumFontFamiliesW(Marshaler& m, GdiManager& mgr) { enum_font_families(mgr, m, true); }
void gdi32_EnumFontFamiliesA(Marshaler& m, GdiManager& mgr) { enum_font_families(mgr, m, false); }

// ---- GetTextCharsetInfo(hdc, lpSig, dwFlags) ----
void gdi32_TranslateCharsetInfo(Marshaler& m) {
    const u32 flags = static_cast<u32>(m.arg(2));
    if (m.arg_ptr(1) == 0 ||
        (flags != 1 && flags != 2 && flags != 3 && flags != 0x1000)) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
    } else {
        // A successful translation must supply both the code-page and
        // Unicode-subrange signature. No complete translation table is
        // installed yet; do not invent glyph coverage or modify outputs.
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        VITREO_TRACE("[gdi32] TranslateCharsetInfo: translation unavailable (flags=0x%x)\n", flags);
    }
    m.set_return(0);
}

void gdi32_GetTextCharsetInfo(Marshaler& m) {
    (void)m.arg(0); (void)m.arg(1); (void)m.arg(2);
    m.set_return(1); // ANSI_CHARSET
}

// Rows before SetViewportOrgEx.
constexpr ExportRow<GdiManager> kGdi32ViewportHeadExports[] = {
    row<GdiManager, gdi32_ExtTextOutW>("ExtTextOutW", 0, 32),
    row<GdiManager, gdi32_Escape>("Escape", 0, 20),
};

// Rows between OffsetViewportOrgEx and SetWindowOrgEx.
constexpr ExportRow<GdiManager> kGdi32ViewportExtentExports[] = {
    row<GdiManager, gdi32_SetViewportExtEx>("SetViewportExtEx", 0, 16),
    row<GdiManager, gdi32_ScaleViewportExtEx>("ScaleViewportExtEx", 0, 24),
};

// Rows between OffsetWindowOrgEx and CombineRgn.
constexpr ExportRow<GdiManager> kGdi32WindowExtentRegionExports[] = {
    row<GdiManager, gdi32_SetWindowExtEx>("SetWindowExtEx", 0, 16),
    row<GdiManager, gdi32_ScaleWindowExtEx>("ScaleWindowExtEx", 0, 24),
    row<GdiManager, gdi32_ExtSelectClipRgn>("ExtSelectClipRgn", 0, 12),
    row<GdiManager, gdi32_CreatePatternBrush>("CreatePatternBrush", 0, 4),
    row<GdiManager, gdi32_GetObjectType>("GetObjectType", 0, 4),
    row<GdiManager, gdi32_CreateHatchBrush>("CreateHatchBrush", 0, 8),
    row<GdiManager, gdi32_SetRectRgn>("SetRectRgn", 0, 20),
};

// Rows after CombineRgn.
constexpr ExportRow<GdiManager> kGdi32FontRegionTailExports[] = {
    row<GdiManager, gdi32_DPtoLP>("DPtoLP", 0, 12),
    row<GdiManager, gdi32_SetDIBColorTable>("SetDIBColorTable", 0, 16),
    row<GdiManager, gdi32_EnumFontFamiliesExW>("EnumFontFamiliesExW", 0, 20),
    row<GdiManager, gdi32_CreateEllipticRgn>("CreateEllipticRgn", 0, 16),
    row<GdiManager, gdi32_CreatePolygonRgn>("CreatePolygonRgn", 0, 12),
    row<GdiManager, gdi32_Polyline>("Polyline", 0, 12),
    row<GdiManager, gdi32_Polygon>("Polygon", 0, 12),
    row<GdiManager, gdi32_EnumFontsW>("EnumFontsW", 0, 16),
    row<GdiManager, gdi32_EnumFontsA>("EnumFontsA", 0, 16),
    row<GdiManager, gdi32_EnumFontFamiliesW>("EnumFontFamiliesW", 0, 16),
    row<GdiManager, gdi32_EnumFontFamiliesA>("EnumFontFamiliesA", 0, 16),
    row<GdiManager, gdi32_TranslateCharsetInfo>("TranslateCharsetInfo", 0, 12),
    row<GdiManager, gdi32_GetTextCharsetInfo>("GetTextCharsetInfo", 0, 12),
};

}  // namespace

void add_gdi32_viewport_region_exports(DllExports& exports, GdiManager& mgr) {
    // =========================================================================
    // New GDI32 API stubs (53 additional exports)
    // =========================================================================

    append_rows(exports, kGdi32ViewportHeadExports, mgr);

    // ---- SetViewportOrgEx(hdc, x, y, lppt) ----
    exports.entries.push_back({"SetViewportOrgEx", 0, [&mgr](Marshaler& m) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
        auto hdc  = static_cast<Handle>(m.arg(0));
        auto x    = static_cast<i32>(m.arg(1));
        auto y    = static_cast<i32>(m.arg(2));
        auto lppt = m.arg_ptr(3);
        auto it = mgr.m_dc_states.find(hdc);
        if (it != mgr.m_dc_states.end()) {
            if (lppt) {
                (void)m.write_u32(lppt,     static_cast<u32>(it->second.viewport_org_x));
                (void)m.write_u32(lppt + 4, static_cast<u32>(it->second.viewport_org_y));
            }
            it->second.viewport_org_x = x;
            it->second.viewport_org_y = y;
        }
        m.set_return(1);
    }, 16});

    // ---- OffsetViewportOrgEx(hdc, x, y, lppt) ----
    exports.entries.push_back({"OffsetViewportOrgEx", 0, [&mgr](Marshaler& m) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
        auto hdc  = static_cast<Handle>(m.arg(0));
        auto x    = static_cast<i32>(m.arg(1));
        auto y    = static_cast<i32>(m.arg(2));
        auto lppt = m.arg_ptr(3);
        auto it = mgr.m_dc_states.find(hdc);
        if (it != mgr.m_dc_states.end()) {
            if (lppt) {
                (void)m.write_u32(lppt,     static_cast<u32>(it->second.viewport_org_x));
                (void)m.write_u32(lppt + 4, static_cast<u32>(it->second.viewport_org_y));
            }
            it->second.viewport_org_x += x;
            it->second.viewport_org_y += y;
        }
        m.set_return(1);
    }, 16});

    append_rows(exports, kGdi32ViewportExtentExports, mgr);

    // ---- SetWindowOrgEx(hdc, x, y, lppt) ----
    exports.entries.push_back({"SetWindowOrgEx", 0, [&mgr](Marshaler& m) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
        auto hdc  = static_cast<Handle>(m.arg(0));
        auto x    = static_cast<i32>(m.arg(1));
        auto y    = static_cast<i32>(m.arg(2));
        auto lppt = m.arg_ptr(3);
        auto it = mgr.m_dc_states.find(hdc);
        if (it != mgr.m_dc_states.end()) {
            if (lppt) {
                (void)m.write_u32(lppt,     static_cast<u32>(it->second.window_org_x));
                (void)m.write_u32(lppt + 4, static_cast<u32>(it->second.window_org_y));
            }
            it->second.window_org_x = x;
            it->second.window_org_y = y;
        }
        m.set_return(1);
    }, 16});

    // ---- OffsetWindowOrgEx(hdc, x, y, lppt) ----
    exports.entries.push_back({"OffsetWindowOrgEx", 0, [&mgr](Marshaler& m) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
        auto hdc  = static_cast<Handle>(m.arg(0));
        auto x    = static_cast<i32>(m.arg(1));
        auto y    = static_cast<i32>(m.arg(2));
        auto lppt = m.arg_ptr(3);
        auto it = mgr.m_dc_states.find(hdc);
        if (it != mgr.m_dc_states.end()) {
            if (lppt) {
                (void)m.write_u32(lppt,     static_cast<u32>(it->second.window_org_x));
                (void)m.write_u32(lppt + 4, static_cast<u32>(it->second.window_org_y));
            }
            it->second.window_org_x += x;
            it->second.window_org_y += y;
        }
        m.set_return(1);
    }, 16});

    append_rows(exports, kGdi32WindowExtentRegionExports, mgr);

    // ---- CombineRgn(hrgnDest, hrgnSrc1, hrgnSrc2, fnCombineMode) ----
    exports.entries.push_back({"CombineRgn", 0, [&mgr](Marshaler& m) {
        auto hrgnDest = static_cast<Handle>(m.arg(0));
        auto hrgnSrc1 = static_cast<Handle>(m.arg(1));
        auto hrgnSrc2 = static_cast<Handle>(m.arg(2));
        auto mode     = static_cast<i32>(m.arg(3));

        auto s1 = mgr.m_region_objects.find(hrgnSrc1);
        auto s2 = mgr.m_region_objects.find(hrgnSrc2);

        if (mgr.m_region_objects.find(hrgnDest) == mgr.m_region_objects.end() ||
            s1 == mgr.m_region_objects.end() || mode < 1 || mode > 5 ||
            (mode != 5 && s2 == mgr.m_region_objects.end())) {
            m.set_return(0u);
            return;
        }
        const ClipRect result = ClipRect::combine(
            s1->second, mode == 5 ? ClipRect{} : s2->second, mode);
        mgr.m_region_objects[hrgnDest] = result;
        auto& dest = mgr.m_region_objects[hrgnDest];
        static const bool input_diag_on = std::getenv("VITREO_INPUT_DIAG") != nullptr;
        if (input_diag_on) {
            std::fprintf(stderr,
                "[rgn] CombineRgn dest=0x%x mode=%d -> (%d,%d,%d,%d)\n",
                static_cast<unsigned>(hrgnDest), mode,
                dest.left, dest.top, dest.right, dest.bottom);
        }
        m.set_return(dest.is_empty() ? NULLREGION : dest.rectangles.empty() ? SIMPLEREGION : COMPLEXREGION);
    }, 16});

    append_rows(exports, kGdi32FontRegionTailExports, mgr);
}

}  // namespace vitreo::winapi::gdi32
