// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file cmd_text.hpp
/// @brief Character classes and small string helpers of cmd.exe.

#include "winapi/system/sysprog/cmd/cmd_host.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::sysprog::cmd {

/// u"..." from ASCII text.
[[nodiscard]] Str S(std::string_view ascii);
/// ASCII / UTF-8 rendering for diagnostics.
[[nodiscard]] std::string narrow(const Str& text);

[[nodiscard]] char16_t lower(char16_t c);
[[nodiscard]] char16_t upper(char16_t c);
[[nodiscard]] Str to_lower(Str text);
[[nodiscard]] Str to_upper(Str text);
[[nodiscard]] bool iequals(const Str& a, const Str& b);
[[nodiscard]] bool istarts_with(const Str& text, const Str& prefix);
[[nodiscard]] bool iends_with(const Str& text, const Str& suffix);

/// The token delimiters of command parsing: space, tab, ';', ',', '=',
/// 0x0B, 0x0C and 0xFF ("Command shell overview"; measured).
[[nodiscard]] bool is_delim(char16_t c);
/// Space or tab.
[[nodiscard]] bool is_blank(char16_t c);

[[nodiscard]] Str trim_blanks(const Str& text);
[[nodiscard]] Str trim_delims_left(const Str& text);
[[nodiscard]] Str trim_right_blanks(const Str& text);

/// Remove every '"'.
[[nodiscard]] Str strip_quotes(const Str& text);
/// Remove one pair of surrounding quotes ("%~1" rule: a leading quote, and
/// a trailing one when present).
[[nodiscard]] Str unquote(const Str& text);

/// cmd's numeric literal (decimal, 0x hex, leading-0 octal, optional sign)
/// as IF and EXIT read it: the value when the whole text is a number.
[[nodiscard]] std::optional<i64> parse_number(const Str& text);
/// strtol(text, &end, 0)-like prefix parse used where cmd reads a leading
/// number and ignores the rest (EXIT /B n, SHIFT /n, ...): 0 when none.
[[nodiscard]] i32 leading_int(const Str& text);

[[nodiscard]] Str to_str(i64 value);
[[nodiscard]] Str to_str_u(u64 value);
/// Decimal with ',' grouping (DIR sizes).
[[nodiscard]] Str grouped(u64 value, char16_t sep = u',');
[[nodiscard]] Str pad_left(const Str& text, usize width, char16_t fill = u' ');
[[nodiscard]] Str pad_right(const Str& text, usize width, char16_t fill = u' ');
[[nodiscard]] Str two_digits(u32 value);

/// Split "a;b;;c" on @p sep, keeping empty items.
[[nodiscard]] std::vector<Str> split(const Str& text, char16_t sep);

/// Directory part of a path including its trailing backslash, and the leaf.
[[nodiscard]] Str dir_part(const Str& path);
[[nodiscard]] Str leaf_part(const Str& path);
/// Join a directory and a name with one backslash.
[[nodiscard]] Str join_path(const Str& dir, const Str& name);
/// '*' or '?' anywhere.
[[nodiscard]] bool has_wildcards(const Str& text);
/// Case-insensitive '*'/'?' match of a whole file name (FindFirstFile rules
/// for the long name: '*' any run, '?' one character).
[[nodiscard]] bool wild_match(const Str& pattern, const Str& name);

}  // namespace vitreo::winapi::sysprog::cmd
