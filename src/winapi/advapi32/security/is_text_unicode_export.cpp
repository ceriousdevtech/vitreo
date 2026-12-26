// SPDX-License-Identifier: LGPL-2.1-only

/// @file is_text_unicode_export.cpp
/// @brief advapi32!IsTextUnicode.
///
/// BOOL IsTextUnicode(const VOID* lpv, int iSize, LPINT lpiResult) -- 12.
/// Learn (winbase.h IsTextUnicode) defines the IS_TEXT_UNICODE_* tests and
/// the lpiResult in/out rule (the tests to apply on input, the ones that
/// passed on output; NULL applies all). It is ntdll's RtlIsTextUnicode with a
/// BOOL result: measured on Windows 11 (wine_staples_misc_probe,
/// "-- IsTextUnicode", x86 and x64) the two return the same value and the
/// same lpiResult for every buffer, and neither touches the last error. The
/// tests themselves are measured in rtl_is_text_unicode_probe (see
/// rtl_string_conversions.cpp).

#include "winapi/advapi32/security/security_exports.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/system/ntdll/rtl_strings_internal.hpp"

namespace vitreo::winapi::inline advapi32 {

namespace {

void advapi32_IsTextUnicode(Marshaler& m) { rtl_str::rtl_is_text_unicode(m); }

constexpr ExportRow<void> kIsTextUnicodeExport[] = {
    row<void, advapi32_IsTextUnicode>("IsTextUnicode", 0, 12),
};

}  // namespace

void add_is_text_unicode_export(DllExports& exports) {
    append_rows(exports, kIsTextUnicodeExport);
}

}  // namespace vitreo::winapi::advapi32
