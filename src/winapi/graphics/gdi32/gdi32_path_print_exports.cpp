// SPDX-License-Identifier: LGPL-2.1-only

/// @file gdi32_path_print_exports.cpp
/// @brief Path, enhanced-metafile and printing exports.
///
/// The "Audit completions" block, BeginPath .. SetAbortProc: paths,
/// ExtCreatePen, DC pen/brush colours, enhanced-metafile entry points
/// and the print-spooler calls. Reads GdiManager::m_region_objects
/// directly.
///
/// One of the section registrars split out of make_gdi32_exports
/// (gdi32_registration.cpp); see gdi32_registration_internal.hpp. The entries
/// are pushed in their original order.

#include "winapi/system/ntdll/io/vfs_status.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "capsule/vfs/vfs.hpp"
#include "winapi/graphics/gdi32/gdi32_registration_internal.hpp"
#include "winapi/graphics/gdi32/gdi32_internal.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline gdi32 {
#include "recording_creation_contract.inc"
namespace {

void gdi_log_unimplemented_once(bool& logged, const char* api, const char* why) {
    if (logged) return;
    logged = true;
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED gdi32!%s: %s\n", api, why);
}

constexpr u32 SP_ERROR = 0xFFFFFFFFu;   // StartDoc/StartPage failure

// -- Paths (geometry_ops.cpp; contracts from s3gdi_region_probe).
template <gdi_geometry_exports::PathOp Op>
void gdi32_PathOp(Marshaler& m, GdiManager& mgr) {
    gdi_geometry_exports::path_op(mgr, m, Op);
}
// -- Arc / ArcTo / Chord / Pie (hdc, l, t, r, b, xStart, yStart, xEnd, yEnd)
// and AngleArc (hdc, x, y, r, StartAngle, SweepAngle): geometry_ops.cpp.
// Measured (gdi_arc_maskblt_probe): a bad DC fails with
// ERROR_INVALID_HANDLE; success leaves the last error alone.
template <GdiManager::ArcFigure Kind>
void gdi32_ArcFigure(Marshaler& m, GdiManager& mgr) {
    const auto hdc = static_cast<Handle>(m.arg(0));
    const auto arg = [&](usize i) { return static_cast<i32>(m.arg32(i)); };
    if (!mgr.arc_figure(hdc, Kind, arg(1), arg(2), arg(3), arg(4), arg(5), arg(6), arg(7), arg(8))) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0u);
        return;
    }
    m.set_return(1u);
}
void gdi32_AngleArc(Marshaler& m, GdiManager& mgr) {
    const u32 error = mgr.angle_arc(static_cast<Handle>(m.arg(0)), static_cast<i32>(m.arg32(1)),
                                    static_cast<i32>(m.arg32(2)), m.arg32(3), m.arg_f32(4), m.arg_f32(5));
    if (error != 0) {
        set_last_error(error);
        m.set_return(0u);
        return;
    }
    m.set_return(1u);
}
// GetBrushOrgEx(hdc, lppt): measured, a NULL point or an unknown DC fail
// with ERROR_INVALID_PARAMETER; the origin is reported as SetBrushOrgEx
// stored it (negative and large values unchanged); success leaves the last
// error alone.
void gdi32_GetBrushOrgEx(Marshaler& m, GdiManager& mgr) {
    const auto hdc = static_cast<Handle>(m.arg(0));
    const GuestAddr point = m.arg_ptr(1);
    i32 x = 0, y = 0;
    if (point == 0 || !mgr.get_brush_org_ex(hdc, x, y) ||
        !m.write_u32(point, static_cast<u32>(x)).is_ok() || !m.write_u32(point + 4, static_cast<u32>(y)).is_ok()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    m.set_return(1u);
}
// MaskBlt(hdcDest, x, y, w, h, hdcSrc, xSrc, ySrc, hbmMask, xMask, yMask, rop4)
void gdi32_MaskBlt(Marshaler& m, GdiManager& mgr) {
    const auto arg = [&](usize i) { return static_cast<i32>(m.arg32(i)); };
    const u32 error = mgr.mask_blt(static_cast<Handle>(m.arg(0)), arg(1), arg(2), arg(3), arg(4),
                                   static_cast<Handle>(m.arg(5)), arg(6), arg(7), static_cast<Handle>(m.arg(8)),
                                   arg(9), arg(10), m.arg32(11));
    if (error == GdiManager::kMaskBltOk) {
        m.set_return(1u);
        return;
    }
    if (error != GdiManager::kMaskBltFailKeepError) set_last_error(error);
    m.set_return(0u);
}
void gdi32_PolylineTo(Marshaler& m, GdiManager& mgr) {
        gdi_geometry_exports::poly_points(mgr, m, gdi_geometry_exports::PolyKind::PolylineTo);
}
void gdi32_PolyBezier(Marshaler& m, GdiManager& mgr) {
        gdi_geometry_exports::poly_points(mgr, m, gdi_geometry_exports::PolyKind::PolyBezier);
}
void gdi32_CreatePolyPolygonRgn(Marshaler& m, GdiManager& mgr) {
        gdi_geometry_exports::create_polygon_rgn(mgr, m, true);
}
// BOOL PolyDraw(HDC, const POINT* apt, const BYTE* aj, int cpt)
// Learn: PT_MOVETO starts a figure, PT_LINETO draws a line, PT_BEZIERTO
// comes in threes (two control points and the end point); PT_CLOSEFIGURE is
// OR-ed into a PT_LINETO or the end point of a Bezier and closes the figure.
// The figures are drawn with the current pen, or added to an open path.
// Measured (wine_staples_batch2_probe "-- PolyDraw"):
//  * every type is validated before anything is drawn: a type other than
//    PT_MOVETO, PT_LINETO, PT_LINETO|PT_CLOSEFIGURE or PT_BEZIERTO
//    (PT_CLOSEFIGURE only on a triple's end point), or a Bezier run that is
//    not a multiple of three, is FALSE with nothing drawn and the current
//    position unchanged; x64 sets ERROR_INVALID_PARAMETER, x86 leaves the
//    last error;
//  * cpt 0 is TRUE; a negative cpt or a NULL array FALSE, last error
//    untouched; an invalid DC FALSE / ERROR_INVALID_HANDLE;
//  * after PT_CLOSEFIGURE the current position stays at the figure's last
//    point, and the next line or Bezier starts a new figure at the closed
//    figure's start (the path gets a PT_MOVETO there).
void gdi32_PolyDraw(Marshaler& m, GdiManager& mgr) {
    constexpr u8 kClose = 0x01, kLine = 0x02, kBezier = 0x04, kMove = 0x06;
    const auto hdc = static_cast<Handle>(m.arg(0));
    const GuestAddr apt = m.arg_ptr(1);
    const GuestAddr aj = m.arg_ptr(2);
    const i32 cpt = static_cast<i32>(m.arg32(3));
    if (!mgr.has_dc(hdc)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0u);
        return;
    }
    if (cpt == 0) { m.set_return(1u); return; }
    if (cpt < 0 || apt == 0 || aj == 0 || cpt > 0x100000) { m.set_return(0u); return; }
    const usize n = static_cast<usize>(cpt);
    std::vector<u8> types(n);
    std::vector<i32> raw(n * 2);
    if (m.memory().read_bytes(aj, types.data(), n).is_err() ||
        m.memory().read_bytes(apt, reinterpret_cast<u8*>(raw.data()), n * 8).is_err()) {
        m.set_return(0u);
        return;
    }
    const auto invalid = [&] {
        if (m.cpu_is_64bit()) set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
    };
    for (usize i = 0; i < n;) {
        const u8 t = types[i];
        if (t == kMove || t == kLine || t == (kLine | kClose)) { ++i; continue; }
        if (t != kBezier || i + 2 >= n || types[i + 1] != kBezier ||
            (types[i + 2] != kBezier && types[i + 2] != (kBezier | kClose))) {
            invalid();
            return;
        }
        i += 3;
    }
    i32 start_x = 0, start_y = 0;
    (void)mgr.current_position(hdc, start_x, start_y);
    bool closed = false;
    bool ok = true;
    const auto reopen = [&] {
        if (!closed) return;
        closed = false;
        ok = mgr.move_to_ex(hdc, start_x, start_y, nullptr, nullptr) && ok;
    };
    const auto close = [&](i32 x, i32 y) {
        if (!mgr.close_figure(hdc)) {
            // No open path: draw the closing line, keeping the current
            // position at the figure's last point as a path does.
            ok = mgr.line_to(hdc, start_x, start_y) && ok;
            ok = mgr.move_to_ex(hdc, x, y, nullptr, nullptr) && ok;
        }
        closed = true;
    };
    for (usize i = 0; i < n;) {
        const i32 x = raw[i * 2], y = raw[i * 2 + 1];
        const u8 t = types[i];
        if (t == kMove) {
            closed = false;
            ok = mgr.move_to_ex(hdc, x, y, nullptr, nullptr) && ok;
            start_x = x;
            start_y = y;
            ++i;
        } else if ((t & kLine) != 0) {
            reopen();
            ok = mgr.line_to(hdc, x, y) && ok;
            if ((t & kClose) != 0) close(x, y);
            ++i;
        } else {
            reopen();
            const std::vector<GdiManager::IPoint> pts{{raw[i * 2], raw[i * 2 + 1]},
                                                       {raw[i * 2 + 2], raw[i * 2 + 3]},
                                                       {raw[i * 2 + 4], raw[i * 2 + 5]}};
            ok = mgr.poly_bezier(hdc, pts, true) && ok;
            if ((types[i + 2] & kClose) != 0) close(raw[i * 2 + 4], raw[i * 2 + 5]);
            i += 3;
        }
    }
    m.set_return(ok ? 1u : 0u);
}
void gdi32_PolyBezierTo(Marshaler& m, GdiManager& mgr) { gdi_geometry_exports::poly_points(mgr, m, gdi_geometry_exports::PolyKind::PolyBezierTo); }
void gdi32_ExtCreatePen(Marshaler& m, GdiManager& mgr) {
        // ExtCreatePen(iPenStyle, cWidth, const LOGBRUSH*, cStyle, pstyle)
        GdiManager::ExtPenInfo info;
        info.style = m.arg32(0);
        info.width = m.arg32(1);
        const GuestAddr lb = m.arg_ptr(2);
        const u32 count = m.arg32(3);
        const GuestAddr entries = m.arg_ptr(4);
        if (lb == 0) { set_last_error(error_codes::ERROR_INVALID_PARAMETER); m.set_return(0); return; }
        info.brush_style = m.read_u32(lb).value_or(0xFFFFFFFFu);
        info.color = m.read_u32(lb + 4).value_or(0);
        info.hatch = m.cpu_is_64bit() ? m.memory().read_u64(lb + 8).value_or(0)
                                      : m.read_u32(lb + 8).value_or(0);
        if (count > 16 || (count != 0 && entries == 0) || (count == 0 && entries != 0)) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
        for (u32 i = 0; i < count; ++i) info.style_entries.push_back(m.read_u32(entries + i * 4).value_or(0));
        u32 error = 0;
        const Handle h = mgr.create_ext_pen(std::move(info), &error);
        if (h == 0 && error != 0) set_last_error(error);
        m.set_return(static_cast<u64>(h));
}
void gdi32_SetDCPenColor(Marshaler& m, GdiManager& mgr) {
        m.set_return(static_cast<u64>(mgr.set_dc_pen_color(static_cast<Handle>(m.arg(0)),
                                                           m.arg32(1))));
}
void gdi32_GetDCBrushColor(Marshaler& m, GdiManager& mgr) {
        const u32 prev = mgr.set_dc_brush_color(static_cast<Handle>(m.arg(0)), 0);
        if (prev != 0xFFFFFFFFu) (void)mgr.set_dc_brush_color(static_cast<Handle>(m.arg(0)), prev);
        m.set_return(static_cast<u64>(prev));
}
void gdi32_GetDCPenColor(Marshaler& m, GdiManager& mgr) {
        const u32 prev = mgr.set_dc_pen_color(static_cast<Handle>(m.arg(0)), 0);
        if (prev != 0xFFFFFFFFu) (void)mgr.set_dc_pen_color(static_cast<Handle>(m.arg(0)), prev);
        m.set_return(static_cast<u64>(prev));
}
void gdi32_CreateDIBPatternBrushPt(Marshaler& m, GdiManager& mgr) {
        m.set_return(static_cast<u64>(mgr.create_dib_pattern_brush(m.arg_ptr(0), m.arg32(1))));
}
void gdi32_CancelDC(Marshaler& m, GdiManager& mgr) {
        // Nothing long-running to cancel on a live DC: TRUE; a bad DC is
        // FALSE with the error untouched ("CancelDC(NULL)=0").
        m.set_return(mgr.has_dc(static_cast<Handle>(m.arg(0))) ? 1u : 0u);
}

// -- Enhanced metafiles.
void gdi32_CloseEnhMetaFile(Marshaler& m) {
        // No metafile DC can exist (CreateEnhMetaFileW fails), so there is
        // nothing to close: every handle is the "not a metafile DC" case,
        // NULL / ERROR_INVALID_HANDLE (wine_staples_lib_probe closeenh_null,
        // closeenh_screen, metadc_closeenh).
        (void)m.arg(0);
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0u);
}
// HMETAFILE CloseMetaFile(HDC). Learn: closes a metafile DC and returns the
// Windows-format metafile; NULL on failure. CreateMetaFileA/W fail
// (kRecordingCreationExports), so no metafile DC exists and every handle is
// the measured failure for a DC that is no metafile DC: NULL /
// ERROR_INVALID_HANDLE (wine_staples_lib_probe close_null, close_screen,
// close_memdc, close_bad, close_metadc_again, enhdc_closemeta).
void gdi32_CloseMetaFile(Marshaler& m) {
        (void)m.arg(0);
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0u);
}
// HRGN ExtCreateRegion(const XFORM* lpx, DWORD nCount, const RGNDATA* lpData)
void gdi32_ExtCreateRegion(Marshaler& m, GdiManager& mgr) {
        const GuestAddr xform_ptr = m.arg_ptr(0);
        const u32 bytes = m.arg32(1);
        const GuestAddr data_ptr = m.arg_ptr(2);
        if (data_ptr == 0 || bytes < 32) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0u);
            return;
        }
        std::array<double, 6> xform{};
        if (xform_ptr != 0) {
            std::array<float, 6> raw{};
            if (m.memory().read_bytes(xform_ptr, reinterpret_cast<u8*>(raw.data()), sizeof(raw)).is_err()) {
                set_last_error(error_codes::ERROR_NOACCESS);
                m.set_return(0u);
                return;
            }
            for (usize i = 0; i < raw.size(); ++i) xform[i] = raw[i];
        }
        // Read the header first: nCount may promise more than rdh.nCount
        // needs, and only what the rectangles occupy is read.
        std::vector<u8> data(32);
        if (m.memory().read_bytes(data_ptr, data.data(), data.size()).is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            m.set_return(0u);
            return;
        }
        u32 rects = 0;
        std::memcpy(&rects, data.data() + 8, 4);
        const u64 need = 32 + static_cast<u64>(rects) * 16;
        if (need <= bytes) {
            data.resize(static_cast<usize>(need));
            if (data.size() > 32 &&
                m.memory().read_bytes(data_ptr + 32, data.data() + 32, data.size() - 32).is_err()) {
                set_last_error(error_codes::ERROR_NOACCESS);
                m.set_return(0u);
                return;
            }
        } else {
            data.resize(bytes);  // too short for rdh.nCount: rejected below
        }
        u32 error = 0;
        const Handle h = mgr.ext_create_region(xform_ptr != 0 ? &xform : nullptr, data, error);
        if (h == 0 && error != 0) set_last_error(error);
        m.set_return(static_cast<u64>(h));
}
// int GetROP2(HDC)
void gdi32_GetROP2(Marshaler& m, GdiManager& mgr) {
        m.set_return(static_cast<u32>(mgr.get_rop2(static_cast<Handle>(m.arg(0)))));
}
void gdi32_DeleteEnhMetaFile(Marshaler& m, GdiManager& mgr) {
        m.set_return(mgr.delete_enh_metafile(static_cast<Handle>(m.arg(0))) ? 1u : 0u);
}
void gdi32_GetEnhMetaFileBits(Marshaler& m, GdiManager& mgr) {
        // (hemf, nSize, lpbBuffer): the size with a NULL buffer, else the
        // bytes copied; 0 for an unknown handle or a short buffer.
        const auto* bytes = mgr.enh_metafile(static_cast<Handle>(m.arg(0)));
        const u32 size = m.arg32(1);
        const GuestAddr out = m.arg_ptr(2);
        if (bytes == nullptr) { m.set_return(0u); return; }
        if (out == 0) { m.set_return(static_cast<u32>(bytes->size())); return; }
        if (size < bytes->size() || m.memory().write_bytes(out, bytes->data(), bytes->size()).is_err()) {
            m.set_return(0u);
            return;
        }
        m.set_return(static_cast<u32>(bytes->size()));
}
void gdi32_SetEnhMetaFileBits(Marshaler& m, GdiManager& mgr) {
        const u32 size = m.arg32(0);
        const GuestAddr data = m.arg_ptr(1);
        if (data == 0 || size == 0 || size > (64u << 20)) { m.set_return(0u); return; }
        std::vector<u8> bytes(size);
        if (m.memory().read_bytes(data, bytes.data(), size).is_err()) { m.set_return(0u); return; }
        m.set_return(static_cast<u64>(mgr.set_enh_metafile_bits(bytes)));
}
// ENHMETAHEADER (wingdi.h): nDescription at 60, offDescription at 64,
// nPalEntries at 68; the palette itself rides in the EMR_EOF record
// (type 14: nPalEntries at 8, offPalEntries at 12 from the record start).
u32 emf_u32(const std::vector<u8>& b, usize at) {
    u32 v = 0;
    if (at + 4 <= b.size()) std::memcpy(&v, b.data() + at, 4);
    return v;
}

// HENHMETAFILE CopyEnhMetaFile{A,W}(HENHMETAFILE hemfSrc, LPCTSTR lpszFile)
// Learn: a NULL file name copies into memory; otherwise the metafile is
// written to that file and the returned handle names the copy. NULL on
// failure.
void copy_enh_metafile(Marshaler& m, GdiManager& mgr, bool wide) {
    const auto* bytes = mgr.enh_metafile(static_cast<Handle>(m.arg(0)));
    if (bytes == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0u);
        return;
    }
    const std::vector<u8> copy = *bytes;
    if (const GuestAddr name = m.arg_ptr(1); name != 0) {
        auto path = wide ? m.read_wide_string(name) : m.read_ansi_string(name);
        auto* vfs = mgr.vfs();
        if (path.is_err() || vfs == nullptr) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0u);
            return;
        }
        auto file = vfs->open(path.value(), capsule::AccessMode::Write, capsule::ShareMode::None,
                              capsule::CreationDisposition::CreateAlways);
        if (file.is_err()) {
            set_last_error(ntdll::vfs_error_to_win32(file.error(), ntdll::VfsNameCollision::FileExists));
            m.set_return(0u);
            return;
        }
        const auto wrote = vfs->write(file.value(), std::span<const u8>(copy.data(), copy.size()));
        (void)vfs->close(file.value());
        if (wrote.is_err() || wrote.value() != copy.size()) {
            set_last_error(error_codes::ERROR_WRITE_FAULT);
            m.set_return(0u);
            return;
        }
    }
    m.set_return(static_cast<u64>(mgr.set_enh_metafile_bits(copy)));
}
void gdi32_CopyEnhMetaFileW(Marshaler& m, GdiManager& mgr) { copy_enh_metafile(m, mgr, true); }
void gdi32_CopyEnhMetaFileA(Marshaler& m, GdiManager& mgr) { copy_enh_metafile(m, mgr, false); }

// UINT GetEnhMetaFileDescription{A,W}(HENHMETAFILE, UINT cchBuffer, LPTSTR)
// Learn: 0 when the metafile has no description; with a NULL buffer the
// description's length in characters; otherwise the characters copied
// (at most cchBuffer); GDI_ERROR for a bad handle.
void get_enh_metafile_description(Marshaler& m, GdiManager& mgr, bool wide) {
    const auto* bytes = mgr.enh_metafile(static_cast<Handle>(m.arg(0)));
    if (bytes == nullptr) {
        m.set_return(0xFFFFFFFFu);
        return;
    }
    const u32 count = emf_u32(*bytes, 60);
    const u32 offset = emf_u32(*bytes, 64);
    if (count == 0 || offset == 0 || offset + u64{count} * 2 > bytes->size()) {
        m.set_return(0u);
        return;
    }
    const u32 cch = m.arg32(1);
    const GuestAddr out = m.arg_ptr(2);
    std::vector<u16> text(count);
    std::memcpy(text.data(), bytes->data() + offset, count * 2u);
    if (wide) {
        if (out == 0) { m.set_return(count); return; }
        const u32 n = std::min(cch, count);
        (void)m.memory().write_bytes(out, reinterpret_cast<const u8*>(text.data()), n * 2u);
        m.set_return(n);
        return;
    }
    // A: the same characters in CP_ACP.
    std::string acp;
    acp = utf8_to_acp(utf16_to_utf8(text.data(), static_cast<int>(text.size())));
    if (out == 0) { m.set_return(static_cast<u32>(acp.size())); return; }
    const u32 n = std::min<u32>(cch, static_cast<u32>(acp.size()));
    (void)m.memory().write_bytes(out, reinterpret_cast<const u8*>(acp.data()), n);
    m.set_return(n);
}
void gdi32_GetEnhMetaFileDescriptionW(Marshaler& m, GdiManager& mgr) { get_enh_metafile_description(m, mgr, true); }
void gdi32_GetEnhMetaFileDescriptionA(Marshaler& m, GdiManager& mgr) { get_enh_metafile_description(m, mgr, false); }

// UINT GetEnhMetaFilePaletteEntries(HENHMETAFILE, UINT cEntries,
//   LPPALETTEENTRY lppe) -- Learn: 0 when the metafile has no palette; with
// a NULL array the number of entries; otherwise the entries copied (at most
// cEntries); GDI_ERROR on failure.
void gdi32_GetEnhMetaFilePaletteEntries(Marshaler& m, GdiManager& mgr) {
    const auto* bytes = mgr.enh_metafile(static_cast<Handle>(m.arg(0)));
    if (bytes == nullptr) {
        m.set_return(0xFFFFFFFFu);
        return;
    }
    if (emf_u32(*bytes, 68) == 0) {
        m.set_return(0u);
        return;
    }
    // Find EMR_EOF (14), the last record.
    usize at = 0, eof = 0;
    bool found = false;
    while (at + 8 <= bytes->size()) {
        const u32 type = emf_u32(*bytes, at);
        const u32 size = emf_u32(*bytes, at + 4);
        if (size < 8) break;
        if (type == 14) { eof = at; found = true; }
        at += size;
    }
    if (!found) { m.set_return(0xFFFFFFFFu); return; }
    const u32 n = emf_u32(*bytes, eof + 8);
    const u32 off = emf_u32(*bytes, eof + 12);
    if (n == 0 || eof + off + u64{n} * 4 > bytes->size()) { m.set_return(0u); return; }
    const GuestAddr out = m.arg_ptr(2);
    if (out == 0) { m.set_return(n); return; }
    const u32 copied = std::min(m.arg32(1), n);
    (void)m.memory().write_bytes(out, bytes->data() + eof + off, copied * 4u);
    m.set_return(copied);
}

// GetWinMetaFileBits / SetWinMetaFileBits convert between the enhanced and
// the Windows (16-bit) metafile formats record by record; Vitreo has no
// converter, so both fail with their documented failure values (0 / NULL).
void gdi32_GetWinMetaFileBits(Marshaler& m, GdiManager& mgr) {
    (void)mgr;
    static bool logged = false;
    gdi_log_unimplemented_once(logged, "GetWinMetaFileBits", "no EMF -> WMF record converter");
    m.set_return(0u);
}
void gdi32_SetWinMetaFileBits(Marshaler& m, GdiManager& mgr) {
    (void)mgr;
    static bool logged = false;
    gdi_log_unimplemented_once(logged, "SetWinMetaFileBits", "no WMF -> EMF record converter");
    m.set_return(0u);
}

void gdi32_GetEnhMetaFileHeader(Marshaler& m, GdiManager& mgr) {
        // (hemf, nSize, lpemh): the header record's size ("header=108"), or
        // the bytes of it copied; 0 with the error untouched for NULL.
        const auto* bytes = mgr.enh_metafile(static_cast<Handle>(m.arg(0)));
        const u32 size = m.arg32(1);
        const GuestAddr out = m.arg_ptr(2);
        if (bytes == nullptr) { m.set_return(0u); return; }
        u32 header = 0;
        std::memcpy(&header, bytes->data() + 4, 4);
        if (out == 0) { m.set_return(header); return; }
        const u32 n = std::min(size, header);
        (void)m.memory().write_bytes(out, bytes->data(), n);
        m.set_return(n);
}
void gdi32_PlayEnhMetaFile(Marshaler& m, GdiManager& mgr) {
        // Playback needs an interpreter for every EMR_* record: FALSE with
        // ERROR_CALL_NOT_IMPLEMENTED for a real metafile.
        if (mgr.enh_metafile(static_cast<Handle>(m.arg(1))) == nullptr) { m.set_return(0u); return; }
        static bool logged = false;
        gdi_log_unimplemented_once(logged, "PlayEnhMetaFile", "no EMF record interpreter");
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        m.set_return(0u);
}
void gdi32_PlayEnhMetaFileRecord(Marshaler& m) {
        static bool logged = false;
        gdi_log_unimplemented_once(logged, "PlayEnhMetaFileRecord", "no EMF record interpreter");
        (void)m.arg(0);
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        m.set_return(0u);
}
void gdi32_EnumEnhMetaFile(Marshaler& m, GdiManager& mgr) {
        // (hdc, hemf, proc, data, rect): metafile_ops.cpp.
        m.set_return(static_cast<u32>(mgr.enum_enh_metafile(static_cast<Handle>(m.arg(0)),
                                                            static_cast<Handle>(m.arg(1)), m.arg_ptr(2),
                                                            m.arg(3), m.cpu_is_64bit())));
}
void gdi32_GdiComment(Marshaler& m, GdiManager& mgr) {
        // Outside a metafile DC the comment is accepted and ignored
        // ("GdiComment(mem)=1").
        m.set_return(mgr.has_dc(static_cast<Handle>(m.arg(0))) ? 1u : 0u);
}

// -- Printing. There is no spooler behind a Vitreo DC.
void gdi32_StartDocW(Marshaler& m) {
        (void)m.arg(0); (void)m.arg_ptr(1);
        VITREO_TRACE("[gdi32] StartDocW -> SP_ERROR (no print spooler)\n");
        m.set_return(SP_ERROR);
}
// HDC ResetDCW(HDC hdc, const DEVMODEW* lpdm). Learn: updates a printer or
// plotter DC; NULL on failure. Measured (gimp_misc_probe "ResetDCW", x86 =
// x64): a display or memory DC, or an unknown handle, is NULL with the last
// error untouched; a NULL hdc is NULL with ERROR_INVALID_HANDLE. Vitreo has
// no print spooler, so no DC is a printer DC.
void gdi32_ResetDCW(Marshaler& m) {
        const u64 hdc = m.arg(0);
        (void)m.arg_ptr(1);
        if (hdc == 0) set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
}
void gdi32_EndDoc(Marshaler& m) {
        (void)m.arg(0); m.set_return(SP_ERROR);
}
void gdi32_StartPage(Marshaler& m) {
        (void)m.arg(0); m.set_return(SP_ERROR);
}
void gdi32_EndPage(Marshaler& m) {
        (void)m.arg(0); m.set_return(SP_ERROR);
}
// int AbortDoc(HDC hdc). Learn: stops the current print job; SP_ERROR on
// failure. StartDoc never starts a job here (no print spooler), so no DC
// ever has one to abort: every call fails the way Windows fails for a DC
// without a job -- SP_ERROR with ERROR_INVALID_HANDLE, for screen, memory,
// NULL and bogus DCs alike (shlwapi_regsec_shell_probe abortdoc_*).
void gdi32_AbortDoc(Marshaler& m) {
        (void)m.arg(0);
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(SP_ERROR);
}
void gdi32_SetAbortProc(Marshaler& m) {
        (void)m.arg(0); (void)m.arg_ptr(1);
        m.set_return(SP_ERROR);
}

namespace geo = gdi_geometry_exports;

// BeginPath .. CancelDC, in registration order.
constexpr ExportRow<GdiManager> kPathPenExports[] = {
    row<GdiManager, gdi32_PathOp<geo::PathOp::Begin>>("BeginPath", 0, 4),
    row<GdiManager, gdi32_PathOp<geo::PathOp::End>>("EndPath", 0, 4),
    row<GdiManager, gdi32_PathOp<geo::PathOp::Abort>>("AbortPath", 0, 4),
    row<GdiManager, gdi32_PathOp<geo::PathOp::CloseFigure>>("CloseFigure", 0, 4),
    row<GdiManager, gdi32_PathOp<geo::PathOp::Fill>>("FillPath", 0, 4),
    row<GdiManager, gdi32_PathOp<geo::PathOp::Stroke>>("StrokePath", 0, 4),
    row<GdiManager, gdi32_PathOp<geo::PathOp::StrokeAndFill>>("StrokeAndFillPath", 0, 4),
    row<GdiManager, gdi32_PathOp<geo::PathOp::Flatten>>("FlattenPath", 0, 4),
    row<GdiManager, gdi32_PathOp<geo::PathOp::Widen>>("WidenPath", 0, 4),
    row<GdiManager, geo::select_clip_path>("SelectClipPath", 0, 8),
    row<GdiManager, geo::path_to_region>("PathToRegion", 0, 4),
    row<GdiManager, geo::get_path>("GetPath", 0, 16),
    row<GdiManager, gdi32_PolylineTo>("PolylineTo", 0, 12),
    row<GdiManager, gdi32_PolyBezier>("PolyBezier", 0, 12),
    row<GdiManager, gdi32_ArcFigure<GdiManager::ArcFigure::Arc>>("Arc", 0, 36),
    row<GdiManager, gdi32_ArcFigure<GdiManager::ArcFigure::ArcTo>>("ArcTo", 0, 36),
    row<GdiManager, gdi32_ArcFigure<GdiManager::ArcFigure::Chord>>("Chord", 0, 36),
    row<GdiManager, gdi32_ArcFigure<GdiManager::ArcFigure::Pie>>("Pie", 0, 36),
    row<GdiManager, gdi32_AngleArc>("AngleArc", 0, 24),
    row<GdiManager, gdi32_GetBrushOrgEx>("GetBrushOrgEx", 0, 8),
    row<GdiManager, gdi32_MaskBlt>("MaskBlt", 0, 48),
    row<GdiManager, geo::poly_polygon>("PolyPolygon", 0, 16),
    row<GdiManager, gdi32_CreatePolyPolygonRgn>("CreatePolyPolygonRgn", 0, 16),
    row<GdiManager, geo::get_map_mode>("GetMapMode", 0, 4),
    row<GdiManager, geo::get_miter_limit>("GetMiterLimit", 0, 8),
    row<GdiManager, geo::get_arc_direction>("GetArcDirection", 0, 4),
    row<GdiManager, geo::offset_clip_rgn>("OffsetClipRgn", 0, 12),
    row<GdiManager, gdi32_PolyBezierTo>("PolyBezierTo", 0, 12),
    row<GdiManager, gdi32_PolyDraw>("PolyDraw", 0, 16),
    row<GdiManager, geo::set_miter_limit>("SetMiterLimit", 0, 12),
    row<GdiManager, geo::set_arc_direction>("SetArcDirection", 0, 8),
    row<GdiManager, gdi32_ExtCreatePen>("ExtCreatePen", 0, 20),
    row<GdiManager, gdi32_SetDCPenColor>("SetDCPenColor", 0, 8),
    row<GdiManager, gdi32_GetDCBrushColor>("GetDCBrushColor", 0, 4),
    row<GdiManager, gdi32_GetDCPenColor>("GetDCPenColor", 0, 4),
    row<GdiManager, gdi32_CreateDIBPatternBrushPt>("CreateDIBPatternBrushPt", 0, 8),
    row<GdiManager, gdi32_CancelDC>("CancelDC", 0, 4),
};

// After EqualRgn, which stays a lambda: it reads GdiManager's private
// m_region_objects, which only the befriended registrar may.
constexpr ExportRow<GdiManager> kClipRgnExports[] = {
    row<GdiManager, geo::get_clip_rgn>("GetClipRgn", 0, 8),
};

// CloseEnhMetaFile .. SetAbortProc, after the recording-creation loop.
constexpr ExportRow<GdiManager> kMetafilePrintExports[] = {
    row<GdiManager, gdi32_CloseEnhMetaFile>("CloseEnhMetaFile", 0, 4),
    row<GdiManager, gdi32_DeleteEnhMetaFile>("DeleteEnhMetaFile", 0, 4),
    row<GdiManager, gdi32_GetEnhMetaFileBits>("GetEnhMetaFileBits", 0, 12),
    row<GdiManager, gdi32_SetEnhMetaFileBits>("SetEnhMetaFileBits", 0, 8),
    row<GdiManager, gdi32_GetEnhMetaFileHeader>("GetEnhMetaFileHeader", 0, 12),
    row<GdiManager, gdi32_PlayEnhMetaFile>("PlayEnhMetaFile", 0, 12),
    row<GdiManager, gdi32_PlayEnhMetaFileRecord>("PlayEnhMetaFileRecord", 0, 16),
    row<GdiManager, gdi32_EnumEnhMetaFile>("EnumEnhMetaFile", 0, 20),
    row<GdiManager, gdi32_GdiComment>("GdiComment", 0, 12),
    row<GdiManager, gdi32_StartDocW>("StartDocW", 0, 8),
    row<GdiManager, gdi32_EndDoc>("EndDoc", 0, 4),
    row<GdiManager, gdi32_StartPage>("StartPage", 0, 4),
    row<GdiManager, gdi32_EndPage>("EndPage", 0, 4),
    row<GdiManager, gdi32_AbortDoc>("AbortDoc", 0, 4),
    row<GdiManager, gdi32_SetAbortProc>("SetAbortProc", 0, 8),
    row<GdiManager, gdi32_ResetDCW>("ResetDCW", 0, 8),
    // Appended so earlier entries keep their thunk addresses.
    row<GdiManager, gdi32_CopyEnhMetaFileW>("CopyEnhMetaFileW", 0, 8),
    row<GdiManager, gdi32_CopyEnhMetaFileA>("CopyEnhMetaFileA", 0, 8),
    row<GdiManager, gdi32_GetEnhMetaFileDescriptionW>("GetEnhMetaFileDescriptionW", 0, 12),
    row<GdiManager, gdi32_GetEnhMetaFileDescriptionA>("GetEnhMetaFileDescriptionA", 0, 12),
    row<GdiManager, gdi32_GetEnhMetaFilePaletteEntries>("GetEnhMetaFilePaletteEntries", 0, 12),
    row<GdiManager, gdi32_GetWinMetaFileBits>("GetWinMetaFileBits", 0, 20),
    row<GdiManager, gdi32_SetWinMetaFileBits>("SetWinMetaFileBits", 0, 16),
};

// The Windows-format metafile close, ExtCreateRegion and GetROP2.
constexpr ExportRow<GdiManager> kWineStaplesGdiExports[] = {
    row<GdiManager, gdi32_CloseMetaFile>("CloseMetaFile", 0, 4),
    row<GdiManager, gdi32_ExtCreateRegion>("ExtCreateRegion", 0, 12),
    row<GdiManager, gdi32_GetROP2>("GetROP2", 0, 4),
};

// -- Enhanced metafiles. Recording needs a command journal; every entry
// point reports the documented failure so a caller falls back to drawing
// directly.
std::array<std::once_flag,std::size(kRecordingCreationAbi)> recording_reported;

/// The recording-creation export kRecordingCreationAbi[index].
template <usize index>
void gdi32_RecordingCreation(Marshaler& m) {
                std::call_once(recording_reported[index],[] {
                    std::fprintf(stderr,"[vitreo] UNIMPLEMENTED gdi32!%s: recording backend unavailable\n",kRecordingCreationAbi[index].name);
                });
                // Learn specifies NULL; LastError is unspecified. Error120 is
                // Vitreo's explicit unsupported-policy diagnostic, not a
                // claimed native failure mapping. Never fabricate a DC.
                set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);m.set_return(0u);
}

// The kRecordingCreationAbi loop written out, in its order: per entry the
// x64 ordinal row, then the x86 one.
constexpr ExportRow<void> kRecordingCreationExports[] = {
    row<void, gdi32_RecordingCreation<0>>(kRecordingCreationAbi[0].name, kRecordingCreationAbi[0].ordinal64, kRecordingCreationAbi[0].stdcall_bytes, Bits::X64),
    row<void, gdi32_RecordingCreation<0>>(kRecordingCreationAbi[0].name, kRecordingCreationAbi[0].ordinal32, kRecordingCreationAbi[0].stdcall_bytes, Bits::X86),
    row<void, gdi32_RecordingCreation<1>>(kRecordingCreationAbi[1].name, kRecordingCreationAbi[1].ordinal64, kRecordingCreationAbi[1].stdcall_bytes, Bits::X64),
    row<void, gdi32_RecordingCreation<1>>(kRecordingCreationAbi[1].name, kRecordingCreationAbi[1].ordinal32, kRecordingCreationAbi[1].stdcall_bytes, Bits::X86),
    row<void, gdi32_RecordingCreation<2>>(kRecordingCreationAbi[2].name, kRecordingCreationAbi[2].ordinal64, kRecordingCreationAbi[2].stdcall_bytes, Bits::X64),
    row<void, gdi32_RecordingCreation<2>>(kRecordingCreationAbi[2].name, kRecordingCreationAbi[2].ordinal32, kRecordingCreationAbi[2].stdcall_bytes, Bits::X86),
    row<void, gdi32_RecordingCreation<3>>(kRecordingCreationAbi[3].name, kRecordingCreationAbi[3].ordinal64, kRecordingCreationAbi[3].stdcall_bytes, Bits::X64),
    row<void, gdi32_RecordingCreation<3>>(kRecordingCreationAbi[3].name, kRecordingCreationAbi[3].ordinal32, kRecordingCreationAbi[3].stdcall_bytes, Bits::X86),
};
static_assert(std::size(kRecordingCreationAbi) == 4,
              "kRecordingCreationExports writes out every kRecordingCreationAbi entry");

}  // namespace

void add_gdi32_path_print_exports(DllExports& exports, GdiManager& mgr,bool guest_is_64bit) {
    // ======================================================================
    // Audit completions: paths, enhanced metafiles, printing, and the few
    // DC/region queries printing and UI code reaches for.
    //
    // Vitreo's GDI is a live-surface renderer with no path accumulator, no
    // metafile recorder and no print spooler. Each entry below is either the
    // real query or the documented failure -- never a success-shaped value for
    // drawing that did not happen.
    // ======================================================================
    constexpr u32 RGN_ERROR = 0u;           // GetClipRgn / EqualRgn failure

    append_rows(exports, kPathPenExports, mgr);

    // -- Regions.
    exports.entries.push_back({"EqualRgn", 0, [&mgr](Marshaler& m) {
        const auto a = static_cast<Handle>(m.arg(0));
        const auto b = static_cast<Handle>(m.arg(1));
        auto lhs = mgr.m_region_objects.find(a);
        auto rhs = mgr.m_region_objects.find(b);
        if (lhs == mgr.m_region_objects.end() ||
            rhs == mgr.m_region_objects.end()) {
            m.set_return(RGN_ERROR);
            return;
        }
        // Vitreo models regions as their bounding rectangle, so identical
        // bounds is identical region.
        const bool equal = ClipRect::combine(lhs->second, rhs->second, 3).is_empty();
        m.set_return(equal ? 1u : 0u);
    }, 8});
    append_rows(exports, kClipRgnExports, mgr);

    // -- Enhanced metafiles (kRecordingCreationExports).
    append_rows(exports, kRecordingCreationExports, guest_is_64bit);
    append_rows(exports, kMetafilePrintExports, mgr);
    append_rows(exports, kWineStaplesGdiExports, mgr);
}

}  // namespace vitreo::winapi::gdi32
