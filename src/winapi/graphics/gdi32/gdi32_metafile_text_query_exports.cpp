// SPDX-License-Identifier: LGPL-2.1-only

/// @file gdi32_metafile_text_query_exports.cpp
/// @brief Metafile, text-extent and pixel-format-query exports.
///
/// CopyMetaFileW .. GetStretchBltMode: metafile calls, GetTextExtent*
/// variants, CreateDCW, DescribePixelFormat, escapes and bitmap bits.
///
/// One of the section registrars split out of make_gdi32_exports
/// (gdi32_registration.cpp); see gdi32_registration_internal.hpp. The entries
/// are pushed in their original order.

#include "winapi/graphics/gdi32/gdi32_registration_internal.hpp"
#include "winapi/graphics/gdi32/gdi32_internal.hpp"
#include "winapi/graphics/gdi32/pixel_format_api.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <algorithm>
#include <vector>

namespace vitreo::winapi::inline gdi32 {

namespace {

// ---- CopyMetaFileW(hmfSrc, lpFileName) ----
void gdi32_CopyMetaFileW(Marshaler& m) {
    (void)m.arg(0); (void)m.arg(1);
    m.set_return(0); // not supported
}

// ---- SetMetaFileBitsEx(cbBuffer, lpData) ----
void gdi32_SetMetaFileBitsEx(Marshaler& m, GdiManager& mgr) {
    const auto size = static_cast<usize>(m.arg(0));
    const GuestAddr data = m.arg_ptr(1);
    if (size == 0 || data == 0) {
        m.set_return(0);
        return;
    }
    std::vector<u8> bytes(size);
    if (!m.memory().read_bytes(
            data, reinterpret_cast<Byte*>(bytes.data()), size).is_ok()) {
        m.set_return(0);
        return;
    }
    const Handle hmf = mgr.set_metafile_bits(bytes);
    VITREO_TRACE(
        "[gdi] SetMetaFileBitsEx(size=%zu, data=0x%llx) -> 0x%x\n",
        size, static_cast<unsigned long long>(data), hmf);
    m.set_return(hmf);
}

// ---- GetMetaFileBitsEx(hmf, nSize, lpData) ----
// Learn: a NULL buffer returns the bytes needed; otherwise the bytes
// copied; zero on failure (an unknown handle, a buffer too small).
void gdi32_GetMetaFileBitsEx(Marshaler& m, GdiManager& mgr) {
    const auto hmf = static_cast<Handle>(m.arg(0));
    const u32 size = m.arg32(1);
    const GuestAddr data = m.arg_ptr(2);
    const auto bits = mgr.metafile_bits(hmf);
    if (!bits.has_value()) {
        m.set_return(0);
        return;
    }
    if (data == 0) {
        m.set_return(static_cast<u32>(bits->size()));
        return;
    }
    if (size < bits->size() ||
        !m.memory().write_bytes(data, reinterpret_cast<const Byte*>(bits->data()), bits->size()).is_ok()) {
        m.set_return(0);
        return;
    }
    m.set_return(static_cast<u32>(bits->size()));
}

// ---- DeleteMetaFile(hmf) ----
void gdi32_DeleteMetaFile(Marshaler& m, GdiManager& mgr) {
    const auto hmf = static_cast<Handle>(m.arg(0));
    const bool deleted = mgr.delete_metafile(hmf);
    VITREO_TRACE(
        "[gdi] DeleteMetaFile(hmf=0x%x) -> %s\n",
        hmf, deleted ? "TRUE" : "FALSE");
    m.set_return(deleted ? 1 : 0);
}

// ---- PlayMetaFile(hdc, hmf) ----
void gdi32_PlayMetaFile(Marshaler& m, GdiManager& mgr) {
    const auto hdc = static_cast<Handle>(m.arg(0));
    const auto hmf = static_cast<Handle>(m.arg(1));
    VITREO_TRACE(
        "[gdi] PlayMetaFile(hdc=0x%x, hmf=0x%x) -> FALSE "
        "(%s)\n",
        hdc, hmf,
        mgr.has_metafile(hmf)
            ? "record playback unsupported"
            : "invalid metafile handle");
    m.set_return(0);
}

// ---- GetTextExtentPoint32A(hdc, lpString, c, lpSize) ----
// Measures with the DC's selected font. Callers size a dialog font by
// measuring candidates.
void gdi32_GetTextExtentPoint32A(Marshaler& m, GdiManager& mgr) {
    gdi_text_exports::get_text_extent_point(mgr, m, false);
}

// ---- GetTextExtentExPointA/W(hdc, str, c, maxExtent, lpnFit, lpnDx, lpSize)
void gdi32_GetTextExtentExPointA(Marshaler& m, GdiManager& mgr) {
    gdi_text_exports::get_text_extent_ex_point(mgr, m, false);
}
void gdi32_GetTextExtentExPointW(Marshaler& m, GdiManager& mgr) {
    gdi_text_exports::get_text_extent_ex_point(mgr, m, true);
}
void gdi32_GetTextExtentPointW(Marshaler& m, GdiManager& mgr) {
    gdi_text_exports::get_text_extent_point(mgr, m, true);
}

// ---- CreateDCW(lpszDriver, lpszDevice, lpszOutput, lpInitData) ----
void gdi32_CreateDCW(Marshaler& m, GdiManager& mgr) {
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

// ---- GetICMProfileW(hdc, pBufSize, pszFilename) ----
void gdi32_GetICMProfileW(Marshaler& m) {
    // pBufSize is IN/OUT: the caller passes its buffer size in CHARACTERS
    // and Windows writes back the size it needs. Leaving it untouched
    // hands the caller back whatever it initialised the variable with,
    // and leaving pszFilename untouched hands back an unterminated
    // buffer. Callers poison both with 0xaa before the call, which is
    // how a path read out of one becomes a wild pointer.
    (void)m.arg(0);
    const GuestAddr buf_size_ptr = m.arg_ptr(1);
    const GuestAddr filename_ptr = m.arg_ptr(2);
    if (buf_size_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    const u32 in_chars = m.memory().read_u32(buf_size_ptr).value_or(0);
    // Vitreo reports no colour profile for its displays, so the required
    // size is zero and the name is the empty string.
    (void)m.write_u32(buf_size_ptr, 0u);
    if (filename_ptr != 0 && in_chars >= 1) {
        (void)m.write_u16(filename_ptr, 0u);
    }
    set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
    m.set_return(0);
}

// ---- ExtEscape(hdc, iEscape, cjInput, lpInData, cjOutput, lpOutData) ----
void gdi32_ExtEscape(Marshaler& m) {
    (void)m.arg(0); (void)m.arg(1); (void)m.arg(2);
    (void)m.arg_ptr(3); (void)m.arg(4); (void)m.arg_ptr(5);
    m.set_return(0); // unsupported escape
}

// ---- DrawEscape(hdc, iEscape, cjIn, lpIn) ----
// Learn DrawEscape: > 0 success, 0 when the escape is not implemented, < 0
// on error. The display "driver" here implements no drawing escapes (and so
// answers QUERYESCSUPPORT with 0 too), as ExtEscape does.
void gdi32_DrawEscape(Marshaler& m) {
    (void)m.arg(0); (void)m.arg(1); (void)m.arg(2); (void)m.arg_ptr(3);
    m.set_return(0);
}

// ---- GetBitmapBits(hbm, cb, lpvBits) ----
void gdi32_GetBitmapBits(Marshaler& m, GdiManager& mgr) {
    const auto hbm = static_cast<Handle>(m.arg(0));
    const i32 n = mgr.get_bitmap_bits(hbm, static_cast<i32>(m.arg32(1)), m.arg_ptr(2));
    // A non-bitmap sets ERROR_INVALID_HANDLE on x64 and leaves the last
    // error on x86 (s3gdi_bitmap_probe "gbb not-bitmap").
    if (n == 0 && m.cpu_is_64bit() && mgr.object_type(hbm) != OBJ_BITMAP_TYPE) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
    }
    m.set_return(static_cast<u64>(static_cast<u32>(n)));
}
void gdi32_SetBitmapBits(Marshaler& m, GdiManager& mgr) {
    const i32 n = mgr.set_bitmap_bits(static_cast<Handle>(m.arg(0)), m.arg32(1), m.arg_ptr(2));
    m.set_return(static_cast<u64>(static_cast<u32>(n)));
}

// ---- SetStretchBltMode(hdc, mode) -- returns previous (= current) mode ----
void gdi32_SetStretchBltMode(Marshaler& m, GdiManager& mgr) {
    m.set_return(static_cast<u32>(mgr.set_stretch_blt_mode(static_cast<Handle>(m.arg(0)),
                                                           static_cast<i32>(m.arg32(1)))));
}
void gdi32_GetStretchBltMode(Marshaler& m, GdiManager& mgr) {
    m.set_return(static_cast<u32>(mgr.get_stretch_blt_mode(static_cast<Handle>(m.arg(0)))));
}

constexpr ExportRow<GdiManager> kGdi32MetafileTextQueryExports[] = {
    row<GdiManager, gdi32_CopyMetaFileW>("CopyMetaFileW", 0, 8),
    row<GdiManager, gdi32_SetMetaFileBitsEx>("SetMetaFileBitsEx", 0, 8),
    row<GdiManager, gdi32_GetMetaFileBitsEx>("GetMetaFileBitsEx", 0, 12),
    row<GdiManager, gdi32_DeleteMetaFile>("DeleteMetaFile", 0, 4),
    row<GdiManager, gdi32_PlayMetaFile>("PlayMetaFile", 0, 8),
    row<GdiManager, gdi32_GetTextExtentPoint32A>("GetTextExtentPoint32A", 0, 16),
    row<GdiManager, gdi32_GetTextExtentExPointA>("GetTextExtentExPointA", 0, 28),
    row<GdiManager, gdi32_GetTextExtentExPointW>("GetTextExtentExPointW", 0, 28),
    row<GdiManager, gdi32_GetTextExtentPointW>("GetTextExtentPointW", 0, 16),
    row<GdiManager, gdi_text_exports::set_text_character_extra>("SetTextCharacterExtra", 0, 8),
    row<GdiManager, gdi_text_exports::get_text_character_extra>("GetTextCharacterExtra", 0, 4),
    row<GdiManager, gdi_text_exports::get_text_align>("GetTextAlign", 0, 4),
    // BOOL GetTextExtentPointI(HDC, LPWORD pgiIn, int cgi, LPSIZE psize)
    row<GdiManager, gdi_text_exports::get_text_extent_point_i>("GetTextExtentPointI", 0, 16),
    row<GdiManager, gdi32_CreateDCW>("CreateDCW", 0, 16),
    // ---- DescribePixelFormat(hdc, iPixelFormat, nBytes, ppfd) ----
    // https://learn.microsoft.com/en-us/windows/win32/api/wingdi/nf-wingdi-describepixelformat
    row<GdiManager, pixel_format_describe>("DescribePixelFormat", 0, 16),
    // ---- GetPixelFormat(hdc) ----
    row<GdiManager, pixel_format_get>("GetPixelFormat", 0, 4),
    row<GdiManager, gdi32_GetICMProfileW>("GetICMProfileW", 0, 12),
    row<GdiManager, gdi32_ExtEscape>("ExtEscape", 0, 24),
    row<GdiManager, gdi32_DrawEscape>("DrawEscape", 0, 16),
    row<GdiManager, gdi32_GetBitmapBits>("GetBitmapBits", 0, 12),
    row<GdiManager, gdi32_SetBitmapBits>("SetBitmapBits", 0, 12),
    row<GdiManager, gdi32_SetStretchBltMode>("SetStretchBltMode", 0, 8),
    row<GdiManager, gdi32_GetStretchBltMode>("GetStretchBltMode", 0, 4),
};

}  // namespace

void add_gdi32_metafile_text_query_exports(DllExports& exports, GdiManager& mgr) {
    append_rows(exports, kGdi32MetafileTextQueryExports, mgr);
}

}  // namespace vitreo::winapi::gdi32
