#pragma once
/// @file lcmap.hpp
/// @brief LCMapString(A/W/Ex) and the guest-argument helpers every NLS sort
///        export shares (locale / sort handle / NLSVERSIONINFO resolution,
///        string reading).

#include <vitreo/common.hpp>
#include "winapi/fwd.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo {
class GuestMemory;
}

namespace vitreo::winapi::inline kernel32 {

struct NlsSort;

/// The sort of the user default locale (a NULL locale name, LOCALE_USER_DEFAULT).
[[nodiscard]] const NlsSort& nls_user_sort();
/// The sort of an LCID as the LCID exports read it; nullptr when Windows
/// rejects the LCID (ERROR_INVALID_PARAMETER).
[[nodiscard]] const NlsSort* nls_lcid_sort(u32 lcid);
/// The sort the (lpLocaleName, sortHandle) pair of an *Ex export selects: a
/// NULL name with a handle selects the handle's sort, a NULL name without one
/// the user default; a name together with a handle, a bogus handle or a
/// malformed name fail with *error = ERROR_INVALID_PARAMETER.
[[nodiscard]] const NlsSort* nls_ex_sort(Marshaler& m, GuestAddr locale_name, u64 sort_handle, u32* error);
/// lpVersionInformation of an *Ex export: NULL, or a structure of
/// dwNLSVersionInfoSize 12 or 32 (else ERROR_INSUFFICIENT_BUFFER) whose
/// dwNLSVersion is 0 or the current NLS version (else ERROR_INVALID_PARAMETER).
[[nodiscard]] bool nls_version_ok(Marshaler& m, GuestAddr info, u32* error);

/// A UTF-16 argument: @p cch < 0 reads to the NUL. Nullopt when unreadable.
[[nodiscard]] std::optional<std::u16string> nls_read_w(Marshaler& m, GuestAddr p, i32 cch);
/// A code-page argument (@p cch bytes, < 0 to the NUL) converted with @p cp.
[[nodiscard]] std::optional<std::u16string> nls_read_a(Marshaler& m, GuestAddr p, i32 cch, u32 cp);

/// LCMapStringEx / LCMapStringW after the locale is resolved. Returns the
/// API result (0 = failure with the last error set; LCMAP_HASH returns the
/// hash, LCMAP_SORTHANDLE the handle).
[[nodiscard]] i64 lcmap_wide(Marshaler& m, const NlsSort& sort, u32 flags, GuestAddr src, i32 cch_src,
                             GuestAddr dst, i32 cch_dest);
/// LCMapStringA after the locale is resolved; @p cp converts both strings.
[[nodiscard]] i64 lcmap_ansi(Marshaler& m, const NlsSort& sort, u32 cp, u32 flags, GuestAddr src, i32 cch_src,
                             GuestAddr dst, i32 cch_dest);

/// Host-buffer case/width/kana mapping (no sort key) for in-process callers
/// (VBScript LCase/UCase): the user default sort, LCMapStringEx flag rules.
/// Returns the mapped length (plus the NUL when @p cch_src_was_minus_one),
/// 0 with the last error on failure. @p sort_key must be null.
[[nodiscard]] i32 lcmap_units(u32 flags, const u16* src, usize src_len, bool cch_src_was_minus_one,
                              std::vector<u16>* mapped, std::vector<u8>* sort_key);

/// The LCMapString flag rules: 0 when @p flags is a valid combination (for
/// the A export when @p ansi), else ERROR_INVALID_FLAGS. LCMAP_HASH and
/// LCMAP_SORTHANDLE buffer rules are checked by lcmap_wide.
[[nodiscard]] u32 lcmap_flags_error(u32 flags, bool ansi);

}  // namespace vitreo::winapi::kernel32
