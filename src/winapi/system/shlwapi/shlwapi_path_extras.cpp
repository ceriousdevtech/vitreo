/// @file shlwapi_path_extras.cpp
/// @brief SHLWAPI string/path helpers whose observable behaviour Learn leaves
///        open: StrPBrk, PathFindFileName, PathStripPath, PathGetDriveNumber,
///        PathCompactPathEx, PathRelativePathTo and PathRemoveArgs, PathCompactPath,
///        PathIsPrefix, PathMakePretty and PathAddExtension (A and W).
///
/// Contract sources:
///   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-strpbrkw
///   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-pathfindfilenamew
///   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-pathstrippathw
///   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-pathgetdrivenumberw
///   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-pathcompactpathexw
///   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-pathrelativepathtow
/// Every rule below that Learn does not state was measured on Windows 11 by
/// tools/oracle_probe/shlwapi_path_extras_probe.c (both bitnesses; the output
/// is tests/oracle_data/shlwapi_path_extras_probe{,.x86}.expected). None of
/// these functions touches the thread's last error.
///
/// The ANSI forms work on bytes. Vitreo's ANSI code page is 1252 or UTF-8
/// (codepage::ansi_code_page; DBCS pages are not implemented), so no ANSI
/// string has a lead byte and an ASCII separator byte is always a character.

#include "winapi/system/shlwapi/shlwapi_path_extras.hpp"
#include "vitreo/case_fold.hpp"

#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/user32/messages/user32_case.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include "winapi/system/ntdll/error/error.hpp"
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline shlwapi {
namespace {

using Units = std::vector<u16>;
#include "path_is_root_contract.inc"

constexpr usize kMaxPath = 260;
constexpr u32 kFileAttributeDirectory = 0x10;
constexpr usize kReadLimit = 32768;

bool is_slash(u16 c) { return c == '\\' || c == '/'; }

Units read_str(Marshaler& m, GuestAddr at, bool wide, usize limit = kReadLimit) {
    Units s;
    for (usize i = 0; i < limit; ++i) {
        const u16 c = wide ? m.read_u16(at + i * 2).value_or(0)
                           : m.read_u8(at + i).value_or(0);
        if (c == 0) break;
        s.push_back(c);
    }
    return s;
}

bool write_unit(Marshaler& m, GuestAddr at, usize index, u16 c, bool wide) {
    return wide ? m.write_u16(at + index * 2, c).is_ok()
                : m.write_u8(at + index, static_cast<u8>(c)).is_ok();
}

/// Writes @p s and its terminator.
bool write_str(Marshaler& m, GuestAddr at, const Units& s, bool wide) {
    for (usize i = 0; i < s.size(); ++i)
        if (!write_unit(m, at, i, s[i], wide)) return false;
    return write_unit(m, at, s.size(), 0, wide);
}

void append(Units& s, const char* text) {
    for (; *text; ++text) s.push_back(static_cast<u8>(*text));
}

/// Case-insensitive unit compare (shlwapi compares path components without
/// regard to case): USER's measured mapping for UTF-16; for ANSI, code page
/// 1252's when that is the ANSI page, otherwise ASCII.
u16 fold(u16 c, bool wide) {
    if (wide) return user32_case::upper(c);
    if (codepage::ansi_code_page() == 1252) return user32_case::upper_ansi(static_cast<u8>(c));
    return (c >= 'a' && c <= 'z') ? static_cast<u16>(c - 32) : c;
}

/// PathFindFileName's index (measured): the unit after the last '\\' or '/'
/// that is followed by something other than NUL, '\\' or '/'; then, inside
/// that component, after its ':' when it has exactly one and the ':' is
/// followed by a character ("C:file" -> "file", "a:b:c" -> "a:b:c",
/// "C:\\dir\\" -> "dir\\").
usize find_file_name(const Units& s) {
    usize base = 0;
    for (usize i = 0; i < s.size(); ++i)
        if (is_slash(s[i]) && i + 1 < s.size() && !is_slash(s[i + 1])) base = i + 1;
    usize end = base;
    usize colons = 0, colon = 0;
    for (; end < s.size() && !is_slash(s[end]); ++end)
        if (s[end] == ':') { ++colons; colon = end; }
    if (colons == 1 && colon + 1 < s.size() && !is_slash(s[colon + 1])) base = colon + 1;
    return base;
}

/// The resulting string of PathRemoveFileSpec (measured; the buffer residue
/// past the new terminator is not modelled because PathRelativePathTo only
/// works on its own copies). The root is "X:\\" / "X:", "\\\\" for UNC, "\\"
/// for a rooted path, and for the Unicode form also "\\\\?\\X:\\". The path is
/// cut at the start of its last run of backslashes, or after the root.
/// Returns whether anything was removed.
bool remove_file_spec(Units& s, bool wide) {
    const usize n = s.size();
    if (n == 0) return false;
    auto at = [&](usize i) -> u16 { return i < n ? s[i] : 0; };
    usize root_end = 0;
    usize p = 0;
    const bool long_prefix = wide && at(0) == '\\' && at(1) == '\\' && at(2) == '?' && at(3) == '\\';
    if (long_prefix) { p = 4; root_end = 4; }
    if (at(p) != 0 && at(p + 1) == ':') {
        root_end = p + 2;
        if (at(p + 2) == '\\') root_end = p + 3;
    } else if (!long_prefix && at(0) == '\\') {
        root_end = at(1) == '\\' ? 2 : 1;
    }
    usize last_run = n;
    for (usize i = 0; i < n; ++i)
        if (s[i] == '\\' && (i == 0 || s[i - 1] != '\\')) last_run = i;
    const usize cut = (last_run != n && last_run >= root_end) ? last_run : root_end;
    if (cut >= n) return false;
    s.resize(cut);
    return true;
}

/// PathCommonPrefix's length (measured): components separated by '\\' are
/// compared case-insensitively; "\\\\" never matches on its own and both or
/// neither path must be UNC; a two-unit result ("c:") reports 3 (its root).
/// The scan stops when either path runs out.
usize common_prefix(const Units& a, const Units& b, bool wide) {
    auto unc = [](const Units& s) { return s.size() >= 2 && s[0] == '\\' && s[1] == '\\'; };
    usize ia = 0, ib = 0;
    if (unc(a) != unc(b)) return 0;
    if (unc(a)) ia = ib = 2;
    bool any = false;
    usize common = 0;
    for (;;) {
        usize na = ia, nb = ib;
        while (na < a.size() && a[na] != '\\') ++na;
        while (nb < b.size() && b[nb] != '\\') ++nb;
        if (na - ia != nb - ib) break;
        bool same = true;
        for (usize k = 0; k < na - ia && same; ++k)
            same = fold(a[ia + k], wide) == fold(b[ib + k], wide);
        if (!same) break;
        any = true;
        common = na;
        if (na >= a.size() || nb >= b.size()) break;
        ia = na + 1;
        ib = nb + 1;
    }
    if (!any) return 0;
    return common == 2 ? 3 : common;
}

// ---------------------------------------------------------------------------

/// LPWSTR StrPBrkW(PCWSTR psz, PCWSTR pszSet) / PSTR StrPBrkA(PCSTR, PCSTR):
/// the first character of @p psz that occurs in @p pszSet, or NULL (also for
/// a NULL argument).
void str_pbrk(Marshaler& m, bool wide) {
    const GuestAddr str = m.arg_ptr(0);
    const GuestAddr set_ptr = m.arg_ptr(1);
    if (str == 0 || set_ptr == 0) { m.set_return(0); return; }
    const Units set = read_str(m, set_ptr, wide);
    const usize unit = wide ? 2 : 1;
    for (usize i = 0; i < kReadLimit; ++i) {
        const u16 c = wide ? m.read_u16(str + i * unit).value_or(0) : m.read_u8(str + i).value_or(0);
        if (c == 0) break;
        if (std::find(set.begin(), set.end(), c) != set.end()) {
            m.set_return(static_cast<u64>(str + i * unit));
            return;
        }
    }
    m.set_return(0);
}

/// PathFindFileName{A,W}: NULL -> NULL, else a pointer into the argument.
void path_find_file_name(Marshaler& m, bool wide) {
    const GuestAddr path = m.arg_ptr(0);
    if (path == 0) { m.set_return(0); return; }
    const Units s = read_str(m, path, wide);
    m.set_return(static_cast<u64>(path + find_file_name(s) * (wide ? 2 : 1)));
}

/// void PathStripPath{A,W}(LPTSTR): moves the PathFindFileName part and its
/// terminator to the start of the buffer; the old tail past it stays.
void path_strip_path(Marshaler& m, bool wide) {
    const GuestAddr path = m.arg_ptr(0);
    if (path == 0) return;
    const Units s = read_str(m, path, wide);
    const usize base = find_file_name(s);
    if (base == 0) return;
    (void)write_str(m, path, Units(s.begin() + static_cast<std::ptrdiff_t>(base), s.end()), wide);
}

// PathIsRoot is lexical. Its A/W drive classes and extended-W grammar
// differ; Windows captures override the inaccurate examples in Learn Remarks.
bool root_drive_character(u16 unit, bool wide) {
    if (wide) {
        for (auto range : root_contract::drive_W) if (unit >= range.first && unit <= range.last) return true;
    } else {
        for (auto range : root_contract::drive_A) if (unit >= range.first && unit <= range.last) return true;
    }
    return false;
}

bool root_grammar(std::basic_string_view<u16> path, bool wide) {
    const auto drive = [wide](std::basic_string_view<u16> value) {
        return value.size() == 3 && root_drive_character(value[0], wide) && value[1] == ':' && value[2] == '\\';
    };
    const auto unc = [](std::basic_string_view<u16> tail) {
        const auto first = tail.find('\\');
        return first == tail.npos || (first + 1 < tail.size() && tail.find('\\', first + 1) == tail.npos);
    };
    if (path.empty()) return false;
    if (path.size() >= 4 && path[0] == '\\' && path[1] == '\\' && path[2] == '?' && path[3] == '\\') {
        if (!wide) return false;
        const auto tail = path.substr(4);
        if (tail.size() >= 4 && ascii_lower(tail[0]) == 'u' && ascii_lower(tail[1]) == 'n' &&
            ascii_lower(tail[2]) == 'c' && tail[3] == '\\') return unc(tail.substr(4));
        if (drive(tail)) return true;
        // Canonical volume GUID root spelling, measured with valid/malformed
        // GUIDs rather than accepting every name followed by a backslash.
        constexpr std::u16string_view volume = u"Volume{00000000-0000-0000-0000-000000000000}\\";
        if (tail.size() != volume.size()) return false;
        for (usize i = 0; i < tail.size(); ++i) {
            const u16 expected = volume[i], actual = ascii_lower(tail[i]);
            if (expected == '0') {
                if (!((actual >= '0' && actual <= '9') || (actual >= 'a' && actual <= 'f'))) return false;
            } else if (ascii_lower(expected) != actual) return false;
        }
        return true;
    }
    if (path.size() >= 2 && path[0] == '\\' && path[1] == '\\') {
        if (path.size() >= 3 && path[2] == '?') return false;
        return unc(path.substr(2));
    }
    return path.size() == 1 && path[0] == '\\' ? true : drive(path);
}

void path_is_root(Marshaler& m, bool wide) {
    const GuestAddr pointer = m.arg_ptr(0);
    if (pointer == 0) { m.set_return(0); return; }
    Units units;
    for (usize i = 0;; ++i) {
        const GuestAddr address = pointer + i * (wide ? sizeof(u16) : sizeof(u8));
        u16 unit;
        if (wide) {
            const auto read = m.read_u16(address);
            if (read.is_err()) { (void)m.raise_access_violation(false, address); m.set_return(0); return; }
            unit = read.value();
        } else {
            const auto read = m.read_u8(address);
            if (read.is_err()) { (void)m.raise_access_violation(false, address); m.set_return(0); return; }
            unit = read.value();
        }
        if (unit == 0) break;
        units.push_back(unit);
    }
    if (!wide && !units.empty()) {
        if (!codepage::is_valid_code_page(codepage::ansi_code_page())) {
            static std::atomic_flag reported = ATOMIC_FLAG_INIT;
            if (!reported.test_and_set()) std::fprintf(stderr,
                "[vitreo] UNIMPLEMENTED shlwapi.dll!PathIsRootA: process ANSI code page conversion\n");
            set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED); m.set_return(0); return;
        }
        std::vector<u8> bytes; bytes.reserve(units.size());
        for (u16 unit : units) bytes.push_back(static_cast<u8>(unit));
        const auto decoded = codepage::multi_byte_to_wide(codepage::kCpAcp, 0,
            bytes.data(), bytes.size(), units.data(), units.size());
        if (!decoded.ok()) { set_last_error(decoded.error); m.set_return(0); return; }
        units.resize(decoded.count);
    }
    m.set_return(root_grammar({units.data(), units.size()}, wide) ? 1u : 0u);
}

/// int PathGetDriveNumber{A,W}: 0..25 for "a:".."z:" (either case), else -1.
/// The Unicode form also accepts the "\\\\?\\" prefix; the ANSI form does not.
void path_get_drive_number(Marshaler& m, bool wide) {
    const GuestAddr path = m.arg_ptr(0);
    i32 drive = -1;
    if (path != 0) {
        const Units s = read_str(m, path, wide, 8);
        usize p = 0;
        if (wide && s.size() >= 4 && s[0] == '\\' && s[1] == '\\' && s[2] == '?' && s[3] == '\\') p = 4;
        if (s.size() >= p + 2 && s[p + 1] == ':') {
            const u16 c = s[p];
            if (c >= 'a' && c <= 'z') drive = c - 'a';
            else if (c >= 'A' && c <= 'Z') drive = c - 'A';
        }
    }
    m.set_return(static_cast<u32>(drive));
}

/// BOOL PathCompactPathEx{A,W}(out, src, cchMax, dwFlags). dwFlags is
/// reserved and ignored. FALSE without writing for a NULL buffer, a NULL
/// source or cchMax 0. A source shorter than cchMax - 1 is copied and the
/// rest of the cchMax-unit buffer zero-filled. Otherwise exactly cchMax - 1
/// units are produced: "<head>...<sep><name>" when the file name and "...\\"
/// fit (head = the leading units that still fit, sep = '/' when the name
/// follows a '/'), else "...<sep><name start>...", and for a source with no
/// directory part "<name start>...", each cut to cchMax - 1.
void path_compact_path_ex(Marshaler& m, bool wide) {
    const GuestAddr out = m.arg_ptr(0);
    const GuestAddr src = m.arg_ptr(1);
    const usize max = m.arg32(2);
    if (out == 0 || src == 0 || max == 0) { m.set_return(0); return; }
    const Units s = read_str(m, src, wide);
    const usize len = s.size();
    if (len + 1 < max) {
        if (!write_str(m, out, s, wide)) { m.set_return(0); return; }
        for (usize i = len + 1; i < max; ++i)
            if (!write_unit(m, out, i, 0, wide)) break;
        m.set_return(1);
        return;
    }
    const usize avail = max - 1;
    const usize base = find_file_name(s);
    const Units name(s.begin() + static_cast<std::ptrdiff_t>(base), s.end());
    Units r;
    if (base == 0) {
        r.assign(name.begin(), name.begin() + static_cast<std::ptrdiff_t>(std::min(name.size(), max >= 4 ? max - 4 : 0)));
        append(r, "...");
    } else {
        const u16 sep = s[base - 1] == '/' ? '/' : '\\';
        // Measured: a one-unit name is kept whole only from cchMax 7 on
        // ("C:\\a\\b" at 6 gives "...\\."), as if it were two units long.
        if (4 + std::max<usize>(name.size(), 2) <= avail) {
            const usize head = avail - 4 - name.size();
            r.assign(s.begin(), s.begin() + static_cast<std::ptrdiff_t>(head));
            append(r, "...");
            r.push_back(sep);
            r.insert(r.end(), name.begin(), name.end());
        } else {
            append(r, "...");
            r.push_back(sep);
            r.insert(r.end(), name.begin(),
                     name.begin() + static_cast<std::ptrdiff_t>(std::min(name.size(), max >= 8 ? max - 8 : 0)));
            append(r, "...");
        }
    }
    if (r.size() > avail) r.resize(avail);
    m.set_return(write_str(m, out, r, wide) ? 1u : 0u);
}

/// BOOL PathRelativePathTo{A,W}(out, from, attrFrom, to, attrTo), measured:
///  * NULL out: FALSE, nothing written. NULL from/to: out[0] = 0, FALSE.
///  * from and to are compared up to MAX_PATH - 1 units. A path whose attribute
///    lacks FILE_ATTRIBUTE_DIRECTORY loses its file spec (PathRemoveFileSpec)
///    for the comparison; no other attribute bit matters.
///  * No common prefix (common_prefix == 0): out[0] = 0, FALSE.
///  * The rest of from after the prefix (one leading '\\' skipped) gives one
///    ".." per component (a run of '\\' separates once); none gives ".".
///    The rest of the caller's whole to after the prefix is appended, behind a
///    '\\' unless it starts with one.
///  * A result over MAX_PATH - 1 units is stored cut to MAX_PATH - 1 units,
///    then out[0] = 0 and FALSE.
/// Where Windows reads past a terminator (a prefix longer than from or to,
/// e.g. from "c:" against "c:\\x"), the results differ between runs and
/// bitnesses; Vitreo stops at the terminator.
void path_relative_path_to(Marshaler& m, bool wide) {
    const GuestAddr out = m.arg_ptr(0);
    const GuestAddr from_ptr = m.arg_ptr(1);
    const u32 attr_from = m.arg32(2);
    const GuestAddr to_ptr = m.arg_ptr(3);
    const u32 attr_to = m.arg32(4);
    if (out == 0) { m.set_return(0); return; }
    auto fail = [&] {
        (void)write_unit(m, out, 0, 0, wide);
        m.set_return(0);
    };
    if (from_ptr == 0 || to_ptr == 0) { fail(); return; }
    // The comparison works on MAX_PATH - 1 unit copies; the appended tail is
    // read from the caller's whole pszTo (measured: a 257-unit tail fails).
    const Units to = read_str(m, to_ptr, wide);
    Units from_dir = read_str(m, from_ptr, wide, kMaxPath - 1);
    Units to_dir(to.begin(), to.begin() + static_cast<std::ptrdiff_t>(std::min(to.size(), kMaxPath - 1)));
    if (!(attr_from & kFileAttributeDirectory)) (void)remove_file_spec(from_dir, wide);
    if (!(attr_to & kFileAttributeDirectory)) (void)remove_file_spec(to_dir, wide);
    const usize prefix = common_prefix(from_dir, to_dir, wide);
    if (prefix == 0) { fail(); return; }

    usize p = std::min(prefix, from_dir.size());
    if (p < from_dir.size() && from_dir[p] == '\\') ++p;
    usize ups = 0;
    while (p < from_dir.size()) {
        while (p < from_dir.size() && from_dir[p] != '\\') ++p;
        while (p < from_dir.size() && from_dir[p] == '\\') ++p;
        ++ups;
    }
    Units r;
    if (ups == 0) append(r, ".");
    for (usize i = 0; i < ups; ++i) append(r, i == 0 ? ".." : "\\..");
    const usize q = std::min(prefix, to.size());
    if (q < to.size()) {
        if (to[q] != '\\') r.push_back('\\');
        r.insert(r.end(), to.begin() + static_cast<std::ptrdiff_t>(q), to.end());
    }
    if (r.size() > kMaxPath - 1) {
        r.resize(kMaxPath - 1);
        (void)write_str(m, out, r, wide);
        fail();
        return;
    }
    m.set_return(write_str(m, out, r, wide) ? 1u : 0u);
}

// ---------------------------------------------------------------------------
// PathCompactPath, PathIsPrefix, PathMakePretty, PathAddExtension (A and W).
// Learn:
//   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-pathcompactpathw
//   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-pathisprefixw
//   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-pathmakeprettyw
//   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-pathaddextensionw
// Every rule Learn leaves open was measured on Windows 11 by
// tools/oracle_probe/shlwapi_format_path_probe.c (PCP / PIP / PMP / PAE
// lines of tests/oracle_data/shlwapi_format_path_probe{32,64}.expected; x86
// and x64 agree) and, for which strings PathCompactPath measures, by
// tools/oracle_probe/shlwapi_compact_trace_probe.c.

std::atomic<GdiManager*> g_gdi{nullptr};

Units ascii_units(const char* text) {
    Units s;
    append(s, text);
    return s;
}

/// Writes @p s and a terminator into @p buffer at @p at (growing it).
usize put_units(Units& buffer, usize at, const Units& s) {
    if (buffer.size() < at + s.size() + 1) buffer.resize(at + s.size() + 1, 0);
    std::copy(s.begin(), s.end(), buffer.begin() + static_cast<std::ptrdiff_t>(at));
    buffer[at + s.size()] = 0;
    return at + s.size() + 1;
}

} // namespace

/// PathCompactPath's algorithm (shlwapi_compact_trace_probe: it measures the
/// path, "...", the file name and "...\\" with GetTextExtentPoint, and fits
/// runs with GetTextExtentExPointI):
///  * a path whose extent is at most dx is left alone;
///  * with no directory part (PathFindFileName is the whole path) the first
///    fit(path, dx - ext("...")) units stay and "..." + NUL follow them;
///  * when "...\\" + name is wider than dx, "...\\" + name + NUL is written
///    at the start, then "..." + NUL after the first
///    fit(name, dx - ext("...\\") - ext("...")) units of the name;
///  * otherwise the first fit(directory part, dx - ext("...\\") - ext(name))
///    units stay and "...\\" + name + NUL follow them.
/// The separator written is always '\\' (also for "C:/a/b"). A negative
/// budget fits every unit ("...\\mpc-hc64.exe..." at dx 0). Units past the
/// last write keep what the caller's buffer held (PCP out= residue).
usize compact_path_in_place(Units& buffer, usize length, i32 dx, const CompactPathMeasure& measure) {
    const Units path(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(length));
    if (measure.extent(path) <= dx) return 0;
    const Units dots = ascii_units("...");
    const Units dots_sep = ascii_units("...\\");
    const i32 dots_width = measure.extent(dots);
    const usize base = find_file_name(path);
    const Units name(path.begin() + static_cast<std::ptrdiff_t>(base), path.end());
    if (base == 0) {
        const usize keep = std::min(measure.fit(name, dx - dots_width), name.size());
        return put_units(buffer, keep, dots);
    }
    const i32 name_width = measure.extent(name);
    const i32 dots_sep_width = measure.extent(dots_sep);
    if (dots_sep_width + name_width > dx) {
        const usize keep = std::min(measure.fit(name, dx - dots_sep_width - dots_width), name.size());
        Units lead = dots_sep;
        lead.insert(lead.end(), name.begin(), name.end());
        const usize first = put_units(buffer, 0, lead);
        return std::max(first, put_units(buffer, dots_sep.size() + keep, dots));
    }
    const Units dir(path.begin(), path.begin() + static_cast<std::ptrdiff_t>(base));
    const usize keep = std::min(measure.fit(dir, dx - dots_sep_width - name_width), dir.size());
    Units tail = dots_sep;
    tail.insert(tail.end(), name.begin(), name.end());
    return put_units(buffer, keep, tail);
}

namespace {

/// BOOL PathCompactPath{W,A}(HDC hDC, LPTSTR pszPath, UINT dx). TRUE in every
/// measured case (a NULL path included, which is left alone). A non-empty
/// path leaves the last error 0 (the measuring sets it); an empty one
/// leaves it untouched. A NULL hDC measures with the screen DC's font
/// (PCPNULL lines: the same results as a new memory DC). The ANSI form
/// measures the path's characters in the process ANSI code page.
void path_compact_path(Marshaler& m, bool wide) {
    const Handle hdc_arg = static_cast<Handle>(m.arg32(0));
    const GuestAddr path_ptr = m.arg_ptr(1);
    const i32 dx = static_cast<i32>(m.arg32(2));
    if (path_ptr == 0) { m.set_return(1); return; }
    GdiManager* gdi = g_gdi.load();
    if (gdi == nullptr) {
        static std::atomic_flag reported = ATOMIC_FLAG_INIT;
        if (!reported.test_and_set())
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED shlwapi.dll!PathCompactPath%c: no GDI in this process\n",
                         wide ? 'W' : 'A');
        m.set_return(0);
        return;
    }
    // The caller's buffer is MAX_PATH units (Learn); the residue past the
    // path's terminator is part of what Windows leaves there.
    Units buffer = read_str(m, path_ptr, wide);
    const usize length = buffer.size();
    if (length == 0) { m.set_return(1); return; }
    buffer.push_back(0);
    for (usize i = buffer.size(); i < kMaxPath; ++i) {
        const u16 c = wide ? m.read_u16(path_ptr + i * 2).value_or(0)
                           : static_cast<u16>(m.read_u8(path_ptr + i).value_or(0));
        buffer.push_back(c);
    }
    const Handle hdc = hdc_arg != 0 ? hdc_arg : gdi->get_dc(0);
    auto to_text = [wide](const Units& s) {
        if (wide) return std::u16string(s.begin(), s.end());
        std::vector<u8> bytes(s.begin(), s.end());
        std::vector<u16> out(bytes.size() * 2 + 1);
        const auto r = codepage::multi_byte_to_wide(codepage::kCpAcp, 0, bytes.data(), bytes.size(), out.data(), out.size());
        return std::u16string(out.begin(), out.begin() + (r.ok() ? r.count : 0));
    };
    CompactPathMeasure measure;
    measure.extent = [&](const Units& s) {
        i32 w = 0, h = 0;
        return gdi->text_extent(hdc, to_text(s), w, h) ? w : 0;
    };
    measure.fit = [&](const Units& s, i32 max) -> usize {
        if (max < 0) return s.size();
        const std::u16string text = to_text(s);
        std::vector<i32> running;
        i32 w = 0, h = 0;
        if (text.size() == s.size() && gdi->text_extent(hdc, text, w, h, &running) && running.size() == s.size()) {
            usize n = 0;
            while (n < running.size() && running[n] <= max) ++n;
            return n;
        }
        // A multi-byte ANSI string: measure each leading run of bytes.
        usize n = 0;
        while (n < s.size() && measure.extent(Units(s.begin(), s.begin() + static_cast<std::ptrdiff_t>(n + 1))) <= max) ++n;
        return n;
    };
    const usize written = compact_path_in_place(buffer, length, dx, measure);
    if (hdc_arg == 0) (void)gdi->release_dc(0, hdc);
    for (usize i = 0; i < written; ++i)
        if (!write_unit(m, path_ptr, i, buffer[i], wide)) break;
    set_last_error(0);
    m.set_return(1);
}

/// BOOL PathIsPrefix{W,A}(pszPrefix, pszPath): PathCommonPrefix(prefix,
/// path) equals the prefix's length (PIP lines: "C:\\" of "C:\\dir" is a
/// prefix, "C:" and "C:\\dir\\" of "C:\\dir\\file" are not, "\\x" of
/// "\\x\\y" is not because a two-unit common prefix counts as 3). FALSE for
/// a NULL argument; the last error is untouched.
void path_is_prefix(Marshaler& m, bool wide) {
    const GuestAddr prefix_ptr = m.arg_ptr(0), path_ptr = m.arg_ptr(1);
    if (prefix_ptr == 0 || path_ptr == 0) { m.set_return(0); return; }
    const Units prefix = read_str(m, prefix_ptr, wide);
    const Units path = read_str(m, path_ptr, wide);
    m.set_return(common_prefix(prefix, path, wide) == prefix.size() ? 1u : 0u);
}

/// BOOL PathMakePretty{W,A}(LPTSTR): a path with no 'a'..'z' unit has every
/// unit after the first lowered (CharLower: "ABC.TXT" -> "Abc.txt",
/// "\u00c4\u00d6" -> "\u00c4\u00f6") and returns TRUE; a non-ASCII lower
/// case letter does not count as lower case ("ABC\u00e4" -> TRUE). Any
/// 'a'..'z' leaves the path alone with FALSE. "" is TRUE with the last error
/// ERROR_INVALID_PARAMETER; NULL is FALSE.
void path_make_pretty(Marshaler& m, bool wide) {
    const GuestAddr p = m.arg_ptr(0);
    if (p == 0) { m.set_return(0); return; }
    const Units s = read_str(m, p, wide);
    for (u16 c : s)
        if (c >= 'a' && c <= 'z') { m.set_return(0); return; }
    if (s.empty()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(1);
        return;
    }
    for (usize i = 1; i < s.size(); ++i) {
        u16 c = s[i];
        if (wide) c = user32_case::lower(c);
        else if (codepage::ansi_code_page() == 1252) c = user32_case::lower_ansi(static_cast<u8>(c));
        else if (c >= 'A' && c <= 'Z') c = static_cast<u16>(c + 32);
        if (c != s[i]) (void)write_unit(m, p, i, c, wide);
    }
    m.set_return(1);
}

/// BOOL PathAddExtension{W,A}(LPTSTR pszPath, LPCTSTR pszExt): FALSE and no
/// change when the path already has an extension (PathFindExtension's: the
/// last '.' with no '\\' or ' ' after it -- "file." has one, "a.b c" has
/// none) or when path + extension would exceed MAX_PATH - 1 units;
/// otherwise the extension (".exe" for NULL, appended as given: "txt" ->
/// "filetxt", "" -> unchanged) is appended and TRUE returned. NULL path:
/// FALSE. The last error is untouched.
void path_add_extension(Marshaler& m, bool wide) {
    const GuestAddr p = m.arg_ptr(0), ext_ptr = m.arg_ptr(1);
    if (p == 0) { m.set_return(0); return; }
    Units s = read_str(m, p, wide);
    for (usize i = s.size(); i-- > 0;) {
        if (s[i] == '\\' || s[i] == ' ') break;
        if (s[i] == '.') { m.set_return(0); return; }
    }
    const Units ext = ext_ptr != 0 ? read_str(m, ext_ptr, wide) : ascii_units(".exe");
    if (s.size() + ext.size() > kMaxPath - 1) { m.set_return(0); return; }
    const usize at = s.size();
    for (usize i = 0; i < ext.size(); ++i)
        if (!write_unit(m, p, at + i, ext[i], wide)) { m.set_return(0); return; }
    m.set_return(write_unit(m, p, at + ext.size(), 0, wide) ? 1u : 0u);
}

// ---------------------------------------------------------------------------
// StrToInt, StrRChr, StrStr, PathRemoveBackslash, PathRemoveExtension,
// PathSkipRoot. Behaviour Learn leaves open was measured by
// tools/oracle_probe/shlwapi_str_extras_probe.c (both bitnesses). The ANSI
// forms behave like the Unicode ones on the same text.

/// The value StrToIntEx / StrToInt64Ex parse, or nullopt for FALSE
/// (measured): leading ' ', '\t' and '\n' are skipped (not '\v', '\f',
/// '\r'); one '+' or '-'; with STIF_SUPPORT_HEX a "0x"/"0X" prefix and at
/// least one hex digit (the sign is then ignored), otherwise at least one
/// decimal digit; parsing stops at the first other character. The digits
/// accumulate modulo 2^64 and the caller truncates.
std::optional<u64> parse_int(const Units& s, bool hex_allowed) {
    usize i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n')) ++i;
    bool negative = false;
    if (i < s.size() && (s[i] == '+' || s[i] == '-')) negative = s[i++] == '-';
    auto digit = [](u16 c, u32 base) -> int {
        int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 99;
        return d < static_cast<int>(base) ? d : -1;
    };
    if (hex_allowed && i + 1 < s.size() && s[i] == '0' && (s[i + 1] == 'x' || s[i + 1] == 'X')) {
        i += 2;
        if (i >= s.size() || digit(s[i], 16) < 0) return std::nullopt;
        u64 v = 0;
        for (; i < s.size() && digit(s[i], 16) >= 0; ++i) v = v * 16 + static_cast<u64>(digit(s[i], 16));
        return v;
    }
    if (i >= s.size() || digit(s[i], 10) < 0) return std::nullopt;
    u64 v = 0;
    for (; i < s.size() && digit(s[i], 10) >= 0; ++i) v = v * 10 + static_cast<u64>(digit(s[i], 10));
    return negative ? (~v + 1) : v;
}

/// int StrToInt{A,W}(PCTSTR): an optional '-' and decimal digits only (no
/// whitespace, no '+'); 0 otherwise or for NULL. Wraps modulo 2^32.
void str_to_int(Marshaler& m, bool wide) {
    const GuestAddr p = m.arg_ptr(0);
    if (p == 0) { m.set_return(0); return; }
    const Units s = read_str(m, p, wide);
    usize i = 0;
    const bool negative = !s.empty() && s[0] == '-';
    if (negative) ++i;
    u32 v = 0;
    for (; i < s.size() && s[i] >= '0' && s[i] <= '9'; ++i) v = v * 10 + (s[i] - '0');
    m.set_return(negative ? (~v + 1) : v);
}

/// BOOL StrToIntEx{A,W}(PCTSTR, STIF_FLAGS, int*) and StrToInt64Ex{A,W}(...,
/// LONGLONG*): *pRet is 0 when parsing fails; for a NULL string StrToIntEx
/// stores 0 and StrToInt64Ex leaves *pllRet alone (measured). Only
/// STIF_SUPPORT_HEX changes anything.
void str_to_int_ex(Marshaler& m, bool wide, bool is64) {
    const GuestAddr p = m.arg_ptr(0);
    const u32 flags = m.arg32(1);
    const GuestAddr out = m.arg_ptr(2);
    auto store = [&](u64 v) {
        if (is64) (void)m.write_u64(out, v);
        else (void)m.write_u32(out, static_cast<u32>(v));
    };
    if (p == 0) {
        if (!is64) store(0);
        m.set_return(0);
        return;
    }
    const auto v = parse_int(read_str(m, p, wide), (flags & 1u) != 0);
    store(v ? *v : 0);
    m.set_return(v ? 1u : 0u);
}

/// PCTSTR StrRChr{,I}{A,W}(PCTSTR start, PCTSTR end, WORD match): the last
/// occurrence before @p end (NULL: the terminator). The ANSI forms compare
/// the low byte of wMatch (code pages 1252/UTF-8 have no lead bytes).
void str_rchr(Marshaler& m, bool wide, bool fold_case) {
    const GuestAddr start = m.arg_ptr(0), end = m.arg_ptr(1);
    u16 match = static_cast<u16>(m.arg32(2));
    if (!wide) match &= 0xFF;
    if (start == 0 || match == 0) { m.set_return(0); return; }
    const usize unit = wide ? 2 : 1;
    const usize limit = end == 0 ? kReadLimit : (end > start ? (end - start) / unit : 0);
    const u16 want = fold_case ? fold(match, wide) : match;
    GuestAddr found = 0;
    for (usize i = 0; i < limit; ++i) {
        const u16 c = wide ? m.read_u16(start + i * unit).value_or(0) : m.read_u8(start + i).value_or(0);
        if (c == 0) break;
        if ((fold_case ? fold(c, wide) : c) == want) found = start + i * unit;
    }
    m.set_return(static_cast<u64>(found));
}

/// PCTSTR StrStr{,I}{A,W}(PCTSTR, PCTSTR) and StrStrN{,I}W(..., UINT cchMax):
/// the first occurrence of a non-empty needle (an empty needle or a NULL
/// argument gives NULL); the N forms only match inside the first cchMax
/// characters (the match has to end within them -- Learn's reading, and what
/// StrStrNW does; StrStrNIW was measured to also accept a match that starts
/// inside them but ends past them in one case, "HELLO"/"llo"/3 -> +2, which
/// is not modelled).
void str_str(Marshaler& m, bool wide, bool fold_case, bool bounded) {
    const GuestAddr hay = m.arg_ptr(0), needle_ptr = m.arg_ptr(1);
    const usize max = bounded ? m.arg32(2) : kReadLimit;
    if (hay == 0 || needle_ptr == 0) { m.set_return(0); return; }
    const Units needle = read_str(m, needle_ptr, wide);
    if (needle.empty()) { m.set_return(0); return; }
    const Units h = read_str(m, hay, wide, std::min<usize>(max, kReadLimit));
    for (usize i = 0; i + needle.size() <= h.size(); ++i) {
        bool same = true;
        for (usize k = 0; k < needle.size() && same; ++k)
            same = fold_case ? fold(h[i + k], wide) == fold(needle[k], wide) : h[i + k] == needle[k];
        if (same) { m.set_return(static_cast<u64>(hay + i * (wide ? 2 : 1))); return; }
    }
    m.set_return(0);
}

/// A root PathRemoveBackslash keeps its backslash: "X:\\", "\\", "\\\\", and
/// for the Unicode form also "\\\\?\\X:\\" (measured).
bool is_backslash_root(const Units& s, bool wide) {
    if (s.size() == 1 && s[0] == '\\') return true;
    if (s.size() == 2 && s[0] == '\\' && s[1] == '\\') return true;
    auto drive_root = [&](usize p) {
        return s.size() == p + 3 && ((s[p] | 0x20) >= 'a' && (s[p] | 0x20) <= 'z') && s[p + 1] == ':' && s[p + 2] == '\\';
    };
    if (drive_root(0)) return true;
    return wide && s.size() >= 4 && s[0] == '\\' && s[1] == '\\' && s[2] == '?' && s[3] == '\\' && drive_root(4);
}

/// LPTSTR PathRemoveBackslash{A,W}(LPTSTR): removes one trailing '\\'
/// unless the path is a root; returns the address of the new terminator, or
/// of the last character when nothing was removed (the string itself when
/// empty); NULL for NULL.
void path_remove_backslash(Marshaler& m, bool wide) {
    const GuestAddr p = m.arg_ptr(0);
    if (p == 0) { m.set_return(0); return; }
    const Units s = read_str(m, p, wide);
    const usize unit = wide ? 2 : 1;
    if (s.empty()) { m.set_return(static_cast<u64>(p)); return; }
    const usize last = s.size() - 1;
    if (s[last] == '\\' && !is_backslash_root(s, wide)) {
        (void)write_unit(m, p, last, 0, wide);
    }
    m.set_return(static_cast<u64>(p + last * unit));
}

/// void PathRemoveExtension{A,W}(LPTSTR): cuts at PathFindExtension's '.':
/// the last '.' with no '\\' or ' ' after it ('/' does not end the search).
void path_remove_extension(Marshaler& m, bool wide) {
    const GuestAddr p = m.arg_ptr(0);
    if (p == 0) return;
    const Units s = read_str(m, p, wide);
    usize dot = s.size();
    for (usize i = 0; i < s.size(); ++i) {
        if (s[i] == '.') dot = i;
        else if (s[i] == '\\' || s[i] == ' ') dot = s.size();
    }
    if (dot < s.size()) (void)write_unit(m, p, dot, 0, wide);
}

/// LPCTSTR PathSkipRoot{A,W}(LPCTSTR): past "X:\\", a leading '\\', or
/// "\\\\server\\share\\"; the Unicode form also skips "\\\\?\\X:\\" and
/// "\\\\?\\UNC\\server\\share\\" (the ANSI form returns NULL for any "\\\\?\\"
/// path). NULL when there is no root ("C:", "C:x", "C:/x", "/x", "dir").
void path_skip_root(Marshaler& m, bool wide) {
    const GuestAddr p = m.arg_ptr(0);
    if (p == 0) { m.set_return(0); return; }
    const Units s = read_str(m, p, wide);
    auto at = [&](usize i) -> u16 { return i < s.size() ? s[i] : 0; };
    auto drive = [&](usize i) {
        const u16 c = static_cast<u16>(at(i) | 0x20);
        return c >= 'a' && c <= 'z' && at(i + 1) == ':' && at(i + 2) == '\\';
    };
    auto unc = [&](usize i) {
        while (at(i) && at(i) != '\\') ++i;  // server
        if (at(i) == '\\') ++i;
        if (at(i) && at(i) != '\\') {
            while (at(i) && at(i) != '\\') ++i;  // share
            if (at(i) == '\\') ++i;
        }
        return i;
    };
    std::optional<usize> skip;
    const bool long_prefix = at(0) == '\\' && at(1) == '\\' && at(2) == '?' && at(3) == '\\';
    if (long_prefix) {
        if (wide) {
            if (drive(4)) skip = 7;
            else if (at(4) == 'U' && at(5) == 'N' && at(6) == 'C' && at(7) == '\\') skip = unc(8);
        }
    } else if (at(0) == '\\' && at(1) == '\\') {
        skip = unc(2);
    } else if (at(0) == '\\') {
        skip = 1;
    } else if (drive(0)) {
        skip = 3;
    }
    m.set_return(skip ? static_cast<u64>(p + *skip * (wide ? 2 : 1)) : 0u);
}

/// void PathRemoveArgs{A,W}(LPTSTR) (measured by
/// tools/oracle_probe/comdlg_dialogs_probe.c "-- PathRemoveArgs"; A and W
/// alike, both bitnesses, last error untouched, NULL ignored). The arguments
/// start after the first ' ' outside double quotes (a '"' toggles quoting;
/// tabs do not separate) and the run of spaces that follows it. When there
/// are arguments, the unit before them becomes the terminator; then the
/// trailing spaces of what is left are cut by one terminator at the start
/// of their run ("a   b" -> "a\0 \0b", "c:\\x.exe " -> "c:\\x.exe\0\0",
/// " lead" -> "\0lead").
void path_remove_args(Marshaler& m, bool wide) {
    const GuestAddr p = m.arg_ptr(0);
    if (p == 0) return;
    const Units s = read_str(m, p, wide);
    usize len = s.size();
    bool quoted = false;
    for (usize i = 0; i < s.size(); ++i) {
        if (s[i] == '"') {
            quoted = !quoted;
        } else if (s[i] == ' ' && !quoted) {
            usize args = i + 1;
            while (args < s.size() && s[args] == ' ') ++args;
            if (args < s.size()) {
                (void)write_unit(m, p, args - 1, 0, wide);
                len = args - 1;
            }
            break;
        }
    }
    usize end = len;
    while (end > 0 && s[end - 1] == ' ') --end;
    if (end < len) (void)write_unit(m, p, end, 0, wide);
}

/// The export of a (Marshaler&, bool wide) helper for one width.
template <void (*F)(Marshaler&, bool), bool Wide>
void shlwapi_by_width(Marshaler& m) { F(m, Wide); }

template <bool W> void shlwapi_StrToInt(Marshaler& m) { str_to_int(m, W); }
template <bool W> void shlwapi_PathCompactPath(Marshaler& m) { path_compact_path(m, W); }
template <bool W> void shlwapi_PathIsPrefix(Marshaler& m) { path_is_prefix(m, W); }
template <bool W> void shlwapi_PathMakePretty(Marshaler& m) { path_make_pretty(m, W); }
template <bool W> void shlwapi_PathAddExtension(Marshaler& m) { path_add_extension(m, W); }
template <bool W> void shlwapi_StrToIntEx(Marshaler& m) { str_to_int_ex(m, W, false); }
template <bool W> void shlwapi_StrToInt64Ex(Marshaler& m) { str_to_int_ex(m, W, true); }
template <bool W> void shlwapi_StrRChr(Marshaler& m) { str_rchr(m, W, false); }
template <bool W> void shlwapi_StrRChrI(Marshaler& m) { str_rchr(m, W, true); }
template <bool W> void shlwapi_StrStr(Marshaler& m) { str_str(m, W, false, false); }
template <bool W> void shlwapi_StrStrI(Marshaler& m) { str_str(m, W, true, false); }
template <bool W> void shlwapi_PathRemoveBackslash(Marshaler& m) { path_remove_backslash(m, W); }
template <bool W> void shlwapi_PathRemoveExtension(Marshaler& m) { path_remove_extension(m, W); }
template <bool W> void shlwapi_PathSkipRoot(Marshaler& m) { path_skip_root(m, W); }
template <bool W> void shlwapi_PathRemoveArgs(Marshaler& m) { path_remove_args(m, W); }
void shlwapi_StrStrNW(Marshaler& m) { str_str(m, true, false, true); }
void shlwapi_StrStrNIW(Marshaler& m) { str_str(m, true, true, true); }

constexpr ExportRow<void> kShlwapiPathExtrasExports[] = {
    row<void, shlwapi_by_width<str_pbrk, true>>("StrPBrkW", 0, 8),
    row<void, shlwapi_by_width<str_pbrk, false>>("StrPBrkA", 0, 8),
    row<void, shlwapi_by_width<path_find_file_name, true>>("PathFindFileNameW", 0, 4),
    row<void, shlwapi_by_width<path_find_file_name, false>>("PathFindFileNameA", 0, 4),
    row<void, shlwapi_by_width<path_strip_path, true>>("PathStripPathW", 0, 4),
    row<void, shlwapi_by_width<path_strip_path, false>>("PathStripPathA", 0, 4),
    row<void, shlwapi_by_width<path_is_root, false>>(root_contract::name_A, 0, root_contract::argument_bytes),
    row<void, shlwapi_by_width<path_is_root, true>>(root_contract::name_W, 0, root_contract::argument_bytes),
    row<void, shlwapi_by_width<path_get_drive_number, true>>("PathGetDriveNumberW", 0, 4),
    row<void, shlwapi_by_width<path_get_drive_number, false>>("PathGetDriveNumberA", 0, 4),
    row<void, shlwapi_by_width<path_compact_path_ex, true>>("PathCompactPathExW", 0, 16),
    row<void, shlwapi_by_width<path_compact_path_ex, false>>("PathCompactPathExA", 0, 16),
    row<void, shlwapi_by_width<path_relative_path_to, true>>("PathRelativePathToW", 0, 20),
    row<void, shlwapi_by_width<path_relative_path_to, false>>("PathRelativePathToA", 0, 20),
    // Was a loop over {true, false}: the W names, then the A names.
    row<void, shlwapi_StrToInt<true>>("StrToIntW", 0, 4),
    row<void, shlwapi_StrToIntEx<true>>("StrToIntExW", 0, 12),
    row<void, shlwapi_StrToInt64Ex<true>>("StrToInt64ExW", 0, 12),
    row<void, shlwapi_StrRChr<true>>("StrRChrW", 0, 12),
    row<void, shlwapi_StrRChrI<true>>("StrRChrIW", 0, 12),
    row<void, shlwapi_StrStr<true>>("StrStrW", 0, 8),
    row<void, shlwapi_StrStrI<true>>("StrStrIW", 0, 8),
    row<void, shlwapi_PathRemoveBackslash<true>>("PathRemoveBackslashW", 0, 4),
    row<void, shlwapi_PathRemoveExtension<true>>("PathRemoveExtensionW", 0, 4),
    row<void, shlwapi_PathSkipRoot<true>>("PathSkipRootW", 0, 4),
    row<void, shlwapi_PathRemoveArgs<true>>("PathRemoveArgsW", 0, 4),
    row<void, shlwapi_StrToInt<false>>("StrToIntA", 0, 4),
    row<void, shlwapi_StrToIntEx<false>>("StrToIntExA", 0, 12),
    row<void, shlwapi_StrToInt64Ex<false>>("StrToInt64ExA", 0, 12),
    row<void, shlwapi_StrRChr<false>>("StrRChrA", 0, 12),
    row<void, shlwapi_StrRChrI<false>>("StrRChrIA", 0, 12),
    row<void, shlwapi_StrStr<false>>("StrStrA", 0, 8),
    row<void, shlwapi_StrStrI<false>>("StrStrIA", 0, 8),
    row<void, shlwapi_PathRemoveBackslash<false>>("PathRemoveBackslashA", 0, 4),
    row<void, shlwapi_PathRemoveExtension<false>>("PathRemoveExtensionA", 0, 4),
    row<void, shlwapi_PathSkipRoot<false>>("PathSkipRootA", 0, 4),
    row<void, shlwapi_PathRemoveArgs<false>>("PathRemoveArgsA", 0, 4),
    row<void, shlwapi_StrStrNW>("StrStrNW", 0, 12),
    row<void, shlwapi_StrStrNIW>("StrStrNIW", 0, 12),
    // Decorations from the SDK's x86 shlwapi.lib (_PathCompactPathW@12 ...).
    row<void, shlwapi_PathCompactPath<true>>("PathCompactPathW", 0, 12),
    row<void, shlwapi_PathCompactPath<false>>("PathCompactPathA", 0, 12),
    row<void, shlwapi_PathIsPrefix<true>>("PathIsPrefixW", 0, 8),
    row<void, shlwapi_PathIsPrefix<false>>("PathIsPrefixA", 0, 8),
    row<void, shlwapi_PathMakePretty<true>>("PathMakePrettyW", 0, 4),
    row<void, shlwapi_PathMakePretty<false>>("PathMakePrettyA", 0, 4),
    row<void, shlwapi_PathAddExtension<true>>("PathAddExtensionW", 0, 8),
    row<void, shlwapi_PathAddExtension<false>>("PathAddExtensionA", 0, 8),
};

} // namespace

void set_shlwapi_gdi(GdiManager* gdi) { g_gdi.store(gdi); }

void add_shlwapi_path_extras(DllExports& exports) {
    append_rows(exports, kShlwapiPathExtrasExports);
}

} // namespace vitreo::winapi::shlwapi
