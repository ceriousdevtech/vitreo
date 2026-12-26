#pragma once

/// @file name_expression.hpp
/// @brief File-name expression matching: FsRtlIsNameInExpression semantics
///        and FindFirstFileEx's Win32-to-NT pattern translation.
///
/// Wildcards (Learn archive, J. Kuhne, "Wildcards in Windows"): '*' is zero or
/// more characters and '?' exactly one; DOS_STAR '<' is zero or more but never
/// the name's last '.'; DOS_QM '>' is one character, or nothing at a '.' or
/// the end of the name; DOS_DOT '"' is a '.' or nothing at the end of the name.
/// Names compare through rtl_upcase. NtQueryDirectoryFile applies the
/// expression as given (ntquerydir_expr_probe: "*.*" does not match "noext").
/// PathMatchSpec is a different matcher (path_match_spec_probe) and does not
/// use this one.

#include <string>
#include <string_view>

namespace vitreo::winapi::inline ntdll {

inline constexpr char16_t kDosStar = u'<';
inline constexpr char16_t kDosQm = u'>';
inline constexpr char16_t kDosDot = u'"';

/// FsRtlIsNameInExpression(IgnoreCase=TRUE): both sides fold through
/// rtl_upcase, so the expression need not be upcased by the caller.
[[nodiscard]] bool is_name_in_expression(std::u16string_view expression, std::u16string_view name);

/// One directory entry against a query expression. "." and ".." also match
/// when the expression matches the empty name (ntquerydir_expr_probe: "<" and
/// ">>>>>" return both, "?????" and "a*" return neither).
[[nodiscard]] bool directory_entry_in_expression(std::u16string_view expression, std::u16string_view name);

/// FindFirstFileEx's translation of a Win32 pattern: "*.*" is "*"; a '.'
/// right after '*' at the very end makes that '*' a DOS_STAR ("*." = names
/// without an extension); a '.' followed by '?' or '*' is DOS_DOT; every '?'
/// is DOS_QM (files_meta_probe star_dot, noext_dot_star, qqqqq,
/// star_dot_tx_q).
[[nodiscard]] std::u16string win32_to_nt_expression(std::u16string_view pattern);

}  // namespace vitreo::winapi::ntdll
