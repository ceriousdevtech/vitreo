// SPDX-License-Identifier: LGPL-2.1-only

/// @file shlwapi_path_staples.cpp
/// @brief PathCommonPrefix, PathIsFileSpec, PathIsUNCServerShare and
///        PathUnExpandEnvStrings (A and W).
///
/// Contract sources:
///   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-pathcommonprefixw
///   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-pathisfilespecw
///   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-pathisuncserversharew
///   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-pathunexpandenvstringsw
/// Every rule Learn leaves open was measured on Windows 11 by
/// tools/oracle_probe/wine_staples_batch2_probe.c (sections "--
/// PathCommonPrefixW" .. "-- PathUnExpandEnvStringsW";
/// tests/oracle_data/wine_staples_batch2_probe{32,64}.expected, identical on
/// both bitnesses apart from the WOW64 %ProgramFiles% value). None of these
/// functions touches the thread's last error.
///
/// The ANSI forms work on bytes (Vitreo's ANSI code page has no lead bytes,
/// see shlwapi_path_extras.cpp), except PathUnExpandEnvStringsA, which
/// converts through the ANSI code page because the environment is Unicode.

#include "winapi/system/shlwapi/shlwapi_path_staples.hpp"

#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/kernel32/environment/environment.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/user32/messages/user32_case.hpp"

#include <atomic>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline shlwapi {
namespace {

using Units = std::vector<u16>;
constexpr usize kReadLimit = 32768;
std::atomic<const EnvironmentManager*> g_environment{nullptr};

Units read_str(Marshaler& m, GuestAddr at, bool wide) {
    Units s;
    for (usize i = 0; i < kReadLimit; ++i) {
        const u16 c = wide ? m.read_u16(at + i * 2).value_or(0) : m.read_u8(at + i).value_or(0);
        if (c == 0) break;
        s.push_back(c);
    }
    return s;
}

bool write_str(Marshaler& m, GuestAddr at, const Units& s, bool wide) {
    for (usize i = 0; i <= s.size(); ++i) {
        const u16 c = i < s.size() ? s[i] : 0;
        if (wide ? m.write_u16(at + i * 2, c).is_err() : m.write_u8(at + i, static_cast<u8>(c)).is_err())
            return false;
    }
    return true;
}

u16 fold(u16 c, bool wide) {
    if (wide) return user32_case::upper(c);
    if (codepage::ansi_code_page() == 1252) return user32_case::upper_ansi(static_cast<u8>(c));
    return (c >= 'a' && c <= 'z') ? static_cast<u16>(c - 32) : c;
}

}  // namespace

/// PathCommonPrefix's count (measured): the two paths are compared without
/// regard to case, one '\\'-delimited component at a time; the count is the
/// length of the common run of whole components, without the backslash that
/// ends the last one ("C:\a\b"/"C:\a\c" -> 4, "a\b\c"/"a\b\d" -> 3,
/// "\\srv\sh\a"/"\\srv\sh\b" -> 8, "C:\a\\b"/"C:\a\\c" -> 5). A path that
/// ends where the other has a '\\' ends a component too ("C:\a"/"C:\a\b" ->
/// 4). A count of 2 becomes 3, so "X:" grows its root backslash (and, as
/// Windows does, so do "\a\" and "..\"): "C:\x"/"C:\y" -> 3, "C:"/"C:\a" ->
/// 3 with "C:" copied, "\a\b"/"\a\c" -> 3, "..\a"/"..\b" -> 3, ".\a"/".\b"
/// -> 1. '/' is not a separator ("C:/a/b"/"C:/a/c" -> 0).
usize common_prefix_count(const Units& a, const Units& b, bool wide) {
    usize count = 0;
    usize i = 0;
    for (;; ++i) {
        const u16 ca = i < a.size() ? a[i] : 0;
        const u16 cb = i < b.size() ? b[i] : 0;
        const bool end_a = ca == 0 || ca == '\\';
        const bool end_b = cb == 0 || cb == '\\';
        if (end_a && end_b) {
            if (i > 0 || (ca == '\\' && cb == '\\')) count = i;
            if (ca == 0 || cb == 0) break;
            continue;
        }
        if (end_a != end_b || fold(ca, wide) != fold(cb, wide)) break;
    }
    if (count == 2) count = 3;
    return count;
}

/// PathIsFileSpec (measured): FALSE when the string holds ':' or '\\' ('/'
/// is not a delimiter here); the empty string is TRUE; NULL is FALSE.
bool is_file_spec(const Units& s) {
    for (const u16 c : s)
        if (c == ':' || c == '\\') return false;
    return true;
}

/// PathIsUNCServerShare (measured): "\\\\" (or "\\\\?\\UNC\\") followed by text
/// holding exactly one '\\' ("\\\\s\\sh", "\\\\s\\", "\\\\\\sh" and "\\\\\\" are
/// TRUE; "\\\\s\\sh\\", "\\\\s", "\\\\s/sh" and "//s/sh" are FALSE).
bool is_unc_server_share(const Units& s) {
    auto at = [&](usize i) -> u16 { return i < s.size() ? s[i] : 0; };
    usize p;
    if (at(0) == '\\' && at(1) == '\\' && at(2) == '?' && at(3) == '\\' &&
        (at(4) | 0x20) == 'u' && (at(5) | 0x20) == 'n' && (at(6) | 0x20) == 'c' && at(7) == '\\') {
        p = 8;
    } else if (at(0) == '\\' && at(1) == '\\') {
        p = 2;
    } else {
        return false;
    }
    usize slashes = 0;
    for (; p < s.size(); ++p)
        if (s[p] == '\\') ++slashes;
    return slashes == 1;
}

/// PathUnExpandEnvStrings' replacement (measured): the input's longest
/// case-insensitive leading match among the values of ALLUSERSPROFILE,
/// APPDATA, USERPROFILE, ProgramFiles, SystemRoot and SystemDrive is
/// replaced by "%NAME%". The match is a plain string prefix, not a whole
/// component ("C:\Program Files (x86)" -> "%ProgramFiles% (x86)",
/// "C:\Windowsx" -> "%SystemRoot%x"). COMPUTERNAME, although Learn lists it,
/// is never replaced on Windows 11. nullopt when nothing matches.
std::optional<Units> unexpand(const Units& path, const EnvironmentManager* env) {
    static constexpr const char* kNames[] = {"ALLUSERSPROFILE", "APPDATA", "USERPROFILE",
                                             "ProgramFiles", "SystemRoot", "SystemDrive"};
    if (env == nullptr) return std::nullopt;
    const char* best_name = nullptr;
    usize best_len = 0;
    for (const char* name : kNames) {
        auto value = env->get_variable(name);
        if (value.is_err() || value.value().empty()) continue;
        const std::vector<u16> v = utf8_to_utf16(value.value());
        if (v.empty() || v.size() > path.size() || v.size() <= best_len) continue;
        bool match = true;
        for (usize i = 0; i < v.size() && match; ++i)
            match = user32_case::upper(v[i]) == user32_case::upper(path[i]);
        if (match) { best_name = name; best_len = v.size(); }
    }
    if (best_name == nullptr) return std::nullopt;
    Units out;
    out.push_back('%');
    for (const char* c = best_name; *c; ++c) out.push_back(static_cast<u8>(*c));
    out.push_back('%');
    out.insert(out.end(), path.begin() + static_cast<std::ptrdiff_t>(best_len), path.end());
    return out;
}

namespace {

// int PathCommonPrefix(LPCTSTR pszFile1, LPCTSTR pszFile2, LPTSTR achPath):
// achPath, when given, receives the first count characters of pszFile1 (no
// more than it has) and a terminator; a NULL path is 0 with achPath
// untouched.
void path_common_prefix(Marshaler& m, bool wide) {
    const GuestAddr a = m.arg_ptr(0), b = m.arg_ptr(1), out = m.arg_ptr(2);
    if (a == 0 || b == 0) { m.set_return(0u); return; }
    const Units sa = read_str(m, a, wide), sb = read_str(m, b, wide);
    const usize count = common_prefix_count(sa, sb, wide);
    if (out != 0) {
        Units copy(sa.begin(), sa.begin() + static_cast<std::ptrdiff_t>(std::min(count, sa.size())));
        (void)write_str(m, out, copy, wide);
    }
    m.set_return(static_cast<u32>(count));
}

void path_is_file_spec(Marshaler& m, bool wide) {
    const GuestAddr p = m.arg_ptr(0);
    m.set_return(p != 0 && is_file_spec(read_str(m, p, wide)) ? 1u : 0u);
}

void path_is_unc_server_share(Marshaler& m, bool wide) {
    const GuestAddr p = m.arg_ptr(0);
    m.set_return(p != 0 && is_unc_server_share(read_str(m, p, wide)) ? 1u : 0u);
}

// BOOL PathUnExpandEnvStrings(LPCTSTR pszPath, LPTSTR pszBuf, UINT cchBuf):
// FALSE with pszBuf untouched when nothing is replaced or the result and its
// terminator do not fit in cchBuf; a NULL pszPath stores an empty string in
// a non-empty pszBuf (measured "null_path out0=0").
void path_unexpand_env_strings(Marshaler& m, bool wide) {
    const GuestAddr path = m.arg_ptr(0), buf = m.arg_ptr(1);
    const u32 cch = m.arg32(2);
    if (buf == 0) { m.set_return(0u); return; }
    if (path == 0) {
        if (cch != 0) (void)(wide ? m.write_u16(buf, 0) : m.write_u8(buf, 0));
        m.set_return(0u);
        return;
    }
    Units in = read_str(m, path, wide);
    if (!wide) {
        std::vector<u8> bytes(in.begin(), in.end());
        Units w(bytes.size() + 1);
        const auto r = codepage::multi_byte_to_wide(codepage::ansi_code_page(), 0, bytes.data(),
                                                    bytes.size(), w.data(), w.size());
        if (!r.ok()) { m.set_return(0u); return; }
        w.resize(r.count);
        in = std::move(w);
    }
    auto result = unexpand(in, g_environment.load());
    if (!result) { m.set_return(0u); return; }
    if (!wide) {
        std::vector<u8> bytes(result->size() * 4 + 1);
        const auto r = codepage::wide_to_multi_byte(codepage::ansi_code_page(), 0, result->data(),
                                                    result->size(), bytes.data(), bytes.size(),
                                                    nullptr, false);
        if (!r.ok()) { m.set_return(0u); return; }
        result = Units(bytes.begin(), bytes.begin() + r.count);
    }
    if (result->size() + 1 > cch) { m.set_return(0u); return; }
    m.set_return(write_str(m, buf, *result, wide) ? 1u : 0u);
}

template <void (*F)(Marshaler&, bool), bool Wide>
void by_width(Marshaler& m) { F(m, Wide); }

constexpr ExportRow<void> kPathStaplesExports[] = {
    row<void, by_width<path_common_prefix, true>>("PathCommonPrefixW", 0, 12),
    row<void, by_width<path_common_prefix, false>>("PathCommonPrefixA", 0, 12),
    row<void, by_width<path_is_file_spec, true>>("PathIsFileSpecW", 0, 4),
    row<void, by_width<path_is_file_spec, false>>("PathIsFileSpecA", 0, 4),
    row<void, by_width<path_is_unc_server_share, true>>("PathIsUNCServerShareW", 0, 4),
    row<void, by_width<path_is_unc_server_share, false>>("PathIsUNCServerShareA", 0, 4),
    row<void, by_width<path_unexpand_env_strings, true>>("PathUnExpandEnvStringsW", 0, 12),
    row<void, by_width<path_unexpand_env_strings, false>>("PathUnExpandEnvStringsA", 0, 12),
};

}  // namespace

void set_shlwapi_environment(const EnvironmentManager* env) { g_environment.store(env); }

void add_shlwapi_path_staples(DllExports& exports) { append_rows(exports, kPathStaplesExports); }

}  // namespace vitreo::winapi::shlwapi
