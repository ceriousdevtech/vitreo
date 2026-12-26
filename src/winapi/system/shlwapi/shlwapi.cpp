#include "shlwapi.hpp"
#include "shlwapi_path_extras.hpp"
#include "winapi/system/shlwapi/indirect_string.hpp"
#include "shlwapi_url.hpp"
#include "shlwapi_file_stream.hpp"
#include "shlwapi_path_staples.hpp"
#include "shlwapi_format.hpp"

#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/guest_text.hpp"
#include "winapi/com/ole32/com_core.hpp"
#include "winapi/advapi32/registry/registry.hpp"
#include "capsule/vfs/vfs.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "winapi/system/ntdll/nls/codepage_convert.hpp"

#include "winapi/system/ntdll/io/file.hpp"

#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/kernel32/locale/locale_string.hpp"
#include "vitreo/case_fold.hpp"

#include <atomic>
#include <vitreo/winapi/hresult.hpp>
#include <vitreo/com_iids.hpp>

namespace vitreo::winapi::inline shlwapi {
namespace {

using hresult::S_OK;
#include "directory_empty_contract.inc"


static bool is_os(u32 feature) {
    // Vitreo currently exposes a modern NT workstation environment. Keep the
    // feature checks aligned with that model rather than the macOS host.
    switch (feature) {
        case 1:  // OS_NT
        case 7:  // OS_WIN2000ORGREATER
        case 20: // OS_PROFESSIONAL
        case 25: // OS_PERSONALTERMINALSERVER
            return true;
        default:
            return false;
    }
}

static std::vector<u16> read_utf16_z(const Marshaler& m, GuestAddr ptr, usize max_chars = 0) {
    std::vector<u16> out;
    if (ptr == 0) {
        return out;
    }

    usize limit = max_chars == 0 ? 65536 : max_chars;
    out.reserve(std::min<usize>(limit, 256));
    for (usize i = 0; i < limit; i++) {
        auto ch = m.read_u16(ptr + i * 2);
        if (ch.is_err()) {
            break;
        }
        if (ch.value() == 0) {
            break;
        }
        out.push_back(ch.value());
    }
    return out;
}

static GuestAddr str_chr_w(const Marshaler& m, GuestAddr str_ptr, u16 needle) {
    if (str_ptr == 0) {
        return 0;
    }

    for (usize i = 0; i < 65536; i++) {
        auto ch = m.read_u16(str_ptr + i * 2);
        if (ch.is_err()) {
            return 0;
        }
        if (ch.value() == 0) {
            return 0;
        }
        if (ch.value() == needle) {
            return str_ptr + i * 2;
        }
    }
    return 0;
}

std::atomic<LocaleStringManager*> g_locale_strings{nullptr};

/// Characters of the string at @p p before its terminator, at most @p limit
/// (Learn StrCmpN*: nChar characters "from the beginning of each string").
i32 bounded_length(Marshaler& m, GuestAddr p, i32 limit, bool wide) {
    i32 n = 0;
    while (n < limit) {
        const bool end = wide ? m.read_u16(p + static_cast<GuestAddr>(n) * 2).value_or(0) == 0
                              : m.read_u8(p + static_cast<GuestAddr>(n)).value_or(0) == 0;
        if (end) break;
        ++n;
    }
    return n;
}

/// StrCmp{I,N,NI}{A,W}: CompareString in the user's locale, NORM_IGNORECASE
/// for the I forms; the CSTR_* result less CSTR_EQUAL is the documented
/// sign (Learn: zero when identical, negative when psz1 sorts first).
i32 shlwapi_compare(Marshaler& m, bool wide, bool ignore_case, GuestAddr a, GuestAddr b, std::optional<i32> chars) {
    constexpr u32 kLocaleUserDefault = 0x0400;  // LOCALE_USER_DEFAULT
    constexpr u32 kNormIgnoreCase = 0x00000001;  // NORM_IGNORECASE
    constexpr i32 kCstrEqual = 2;               // CSTR_EQUAL
    LocaleStringManager* strings = g_locale_strings.load();
    if (strings == nullptr) return -kCstrEqual;
    i32 la = -1, lb = -1;
    if (chars) {
        if (*chars <= 0) return 0;  // no characters to compare
        if (a == 0 || b == 0) return -kCstrEqual;
        la = bounded_length(m, a, *chars, wide);
        lb = bounded_length(m, b, *chars, wide);
    }
    const u32 flags = ignore_case ? kNormIgnoreCase : 0u;
    const i32 r = wide ? strings->compare_string_w(m, kLocaleUserDefault, flags, a, la, b, lb)
                       : strings->compare_string_a(m, kLocaleUserDefault, flags, a, la, b, lb);
    return r - kCstrEqual;
}


static bool is_path_sep(char c) {
    return c == '\\' || c == '/';
}

static std::string normalize_seps(std::string s) {
    std::replace(s.begin(), s.end(), '/', '\\');
    return s;
}

static std::string strip_trailing_seps(std::string s) {
    while (!s.empty() && is_path_sep(s.back())) {
        s.pop_back();
    }
    return s;
}

static bool is_relative_ascii_path(std::string_view p) {
    if (p.empty()) {
        return true;
    }
    // Drive absolute: C:\...
    if (p.size() >= 3 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':' && is_path_sep(p[2])) {
        return false;
    }
    // UNC: \\server\share\...
    if (p.size() >= 2 && is_path_sep(p[0]) && is_path_sep(p[1])) {
        return false;
    }
    // Rooted: \...
    if (is_path_sep(p[0])) {
        return false;
    }
    return true;
}


static std::string path_combine_ascii(std::string a, std::string b) {
    a = normalize_seps(std::move(a));
    b = normalize_seps(std::move(b));

    if (b.empty()) {
        return a;
    }
    if (!is_relative_ascii_path(b)) {
        return b;
    }
    if (a.empty()) {
        return b;
    }

    a = strip_trailing_seps(std::move(a));
    if (!a.empty()) {
        a.push_back('\\');
    }
    a += b;
    return a;
}

/// PathCanonicalizeW over UTF-16 units, following the rules measured on
/// Windows 11 (tools/oracle_probe/s7_shlwapi_probe.expected):
///  - only '\\' separates; '/' and doubled separators are kept verbatim;
///  - "." segments vanish; ".." removes the previous segment but never the
///    root ("C:\\", "\\\\", "\\"); a leading "." / ".." of a relative
///    path is dropped with the separator after it ("..\\x" -> "x"), while a
///    "\\.." with nothing left to remove is dropped ("a\\..\\..\\b" ->
///    "\\b");
///  - one trailing '.' on the last segment is removed ("z." -> "z");
///  - "C:" becomes "C:\\" and an empty result becomes "\\".
/// Returns false when the input is MAX_PATH (260) units or longer.
bool path_canonicalize_units(const std::vector<u16>& src, std::vector<u16>& out) {
    constexpr usize kMaxPath = 260;
    out.clear();
    if (src.size() >= kMaxPath) return false;
    auto is_alpha = [](u16 c) { return (c | 0x20) >= 'a' && (c | 0x20) <= 'z'; };
    usize root = 0;
    if (src.size() >= 2 && is_alpha(src[0]) && src[1] == ':') {
        root = (src.size() >= 3 && src[2] == '\\') ? 3 : 2;
    } else if (src.size() >= 2 && src[0] == '\\' && src[1] == '\\') {
        root = 2;
    } else if (!src.empty() && src[0] == '\\') {
        root = 1;
    }
    out.assign(src.begin(), src.begin() + static_cast<std::ptrdiff_t>(root));
    const usize base = out.size();
    std::vector<usize> starts;  // where each emitted segment begins in `out`
    usize pos = root;
    bool first = true;
    bool at_start = true;       // relative path: next segment has no '\\'
    while (pos <= src.size()) {
        usize end = pos;
        while (end < src.size() && src[end] != '\\') ++end;
        const bool dot = end - pos == 1 && src[pos] == '.';
        const bool dotdot = end - pos == 2 && src[pos] == '.' && src[pos + 1] == '.';
        const bool has_sep = end < src.size();
        if (pos == src.size() && !first) break;
        if (dot || dotdot) {
            if (dotdot && !starts.empty()) {
                out.resize(starts.back());
                starts.pop_back();
            }
            if (first && root == 0 && has_sep) {
                // A leading "." / ".." of a relative path goes with its '\\'.
                pos = end + 1;
                first = false;
                continue;
            }
            if (dotdot) at_start = false;
        } else {
            const bool sep = root > 0 ? out.size() > base : !at_start;
            starts.push_back(out.size());
            if (sep) out.push_back('\\');
            out.insert(out.end(), src.begin() + static_cast<std::ptrdiff_t>(pos),
                       src.begin() + static_cast<std::ptrdiff_t>(end));
            at_start = false;
        }
        first = false;
        if (!has_sep) break;
        pos = end + 1;
        if (pos == src.size()) {
            // A trailing separator is kept as an empty final segment.
            starts.push_back(out.size());
            out.push_back('\\');
            break;
        }
    }
    if (!out.empty() && out.back() == '.' && out.size() > base &&
        !(out.size() >= 2 && out[out.size() - 2] == '\\')) {
        out.pop_back();
    }
    if (root == 2 && src[1] == ':' && out.size() == 2) out.push_back('\\');
    if (out.empty()) out.push_back('\\');
    return true;
}

/// PathAppend (= PathCombine(path, path, more)), measured: a leading '\\' of
/// pszMore is dropped; a drive-absolute or UNC pszMore replaces the path;
/// the join is canonicalized. A result of MAX_PATH or more fails with the
/// path buffer emptied.
bool path_append_units(const std::vector<u16>& path, std::vector<u16> more,
                       std::vector<u16>& out) {
    auto is_alpha = [](u16 c) { return (c | 0x20) >= 'a' && (c | 0x20) <= 'z'; };
    const bool unc = more.size() >= 2 && more[0] == '\\' && more[1] == '\\';
    const bool drive = more.size() >= 3 && is_alpha(more[0]) && more[1] == ':' && more[2] == '\\';
    std::vector<u16> joined;
    if (unc || drive) {
        joined = std::move(more);
    } else {
        if (!more.empty() && more[0] == '\\') more.erase(more.begin());
        joined = path;
        if (!more.empty()) {
            if (!joined.empty() && joined.back() != '\\') joined.push_back('\\');
            joined.insert(joined.end(), more.begin(), more.end());
        }
    }
    if (joined.empty()) {
        out.clear();
        return true;
    }
    return path_canonicalize_units(joined, out);
}

bool path_match_spec_one(const std::vector<u16>& path,
                         const std::vector<u16>& spec);

std::vector<u16> read_units(Marshaler& m, GuestAddr at, usize limit = 32768) {
    const std::u16string text = guest_text::read_u16z(m.memory(), at, limit, guest_text::OnFault::Truncate, guest_text::OnCap::Truncate).value_or(u"");
    return std::vector<u16>(text.begin(), text.end());
}

std::vector<u16> read_ansi_units(Marshaler& m, GuestAddr at, usize* byte_len = nullptr) {
    std::string bytes = at != 0 ? m.read_ansi_string(at, 32768).value_or("") : std::string{};
    if (byte_len) *byte_len = bytes.size();
    std::vector<u16> wide(bytes.size() + 1, 0);
    const auto r = codepage::multi_byte_to_wide(codepage::kCpAcp, 0,
        reinterpret_cast<const u8*>(bytes.data()), bytes.size(), wide.data(), wide.size());
    wide.resize(r.count);
    return wide;
}

bool write_units(Marshaler& m, GuestAddr at, const std::vector<u16>& units) {
    for (usize i = 0; i < units.size(); ++i) {
        if (m.write_u16(at + i * 2, units[i]).is_err()) return false;
    }
    return m.write_u16(at + units.size() * 2, 0).is_ok();
}

bool write_ansi_units(Marshaler& m, GuestAddr at, const std::vector<u16>& units) {
    std::vector<u8> bytes(units.size() * 2 + 1, 0);
    const auto r = codepage::wide_to_multi_byte(codepage::kCpAcp, 0, units.data(), units.size(),
                                                bytes.data(), bytes.size(), nullptr, false);
    for (u32 i = 0; i < r.count; ++i) {
        if (m.write_u8(at + i, bytes[i]).is_err()) return false;
    }
    return m.write_u8(at + r.count, 0).is_ok();
}

/// PathMatchSpecW: a ';'-separated list, each entry trimmed of leading
/// spaces; "*.*" matches every name and an empty entry matches (measured).
bool path_match_spec_list(const std::vector<u16>& path,
                          const std::vector<u16>& spec) {
    usize pos = 0;
    while (true) {
        usize end = pos;
        while (end < spec.size() && spec[end] != ';') ++end;
        usize start = pos;
        while (start < end && spec[start] == ' ') ++start;
        std::vector<u16> one(spec.begin() + static_cast<std::ptrdiff_t>(start),
                             spec.begin() + static_cast<std::ptrdiff_t>(end));
        const bool star_dot_star = one.size() == 3 && one[0] == '*' && one[1] == '.' && one[2] == '*';
        if (one.empty() || star_dot_star || path_match_spec_one(path, one)) return true;
        if (end >= spec.size()) return false;
        pos = end + 1;
    }
}

bool path_match_spec_one(const std::vector<u16>& path,
                         const std::vector<u16>& spec) {
    // PathMatchSpec uses DOS-style '*' and '?' wildcards and compares path
    // text case-insensitively. Keep the matching iterative so a guest can
    // supply a long pattern without consuming the host stack.
    usize path_pos = 0;
    usize spec_pos = 0;
    usize star_pos = std::string::npos;
    usize retry_path_pos = 0;

    while (path_pos < path.size()) {
        if (spec_pos < spec.size() &&
            (spec[spec_pos] == static_cast<u16>('?') ||
             ascii_lower(spec[spec_pos]) ==
                 ascii_lower(path[path_pos]))) {
            ++path_pos;
            ++spec_pos;
            continue;
        }

        if (spec_pos < spec.size() &&
            spec[spec_pos] == static_cast<u16>('*')) {
            star_pos = spec_pos++;
            retry_path_pos = path_pos;
            continue;
        }

        if (star_pos != std::string::npos) {
            spec_pos = star_pos + 1;
            path_pos = ++retry_path_pos;
            continue;
        }

        return false;
    }

    while (spec_pos < spec.size() &&
           spec[spec_pos] == static_cast<u16>('*')) {
        ++spec_pos;
    }
    return spec_pos == spec.size();
}

/// Everything the shlwapi handlers reach: the three objects the
/// registration lambdas captured by value.
struct ShlwapiCtx {
    capsule::Vfs* vfs;
    ComCoreManager* com;
    RegistryThunks* registry;
};

// shlwapi.h: void ColorRGBToHLS(COLORREF, WORD*, WORD*, WORD*).
// Rounding and achromatic hue measured by color_rgb_hls_probe.c.
void rgb_to_hls(u32 color, i32& hue_out, i32& lum_out, i32& sat_out) {
    const i32 r = color & 255u, g = (color >> 8) & 255u,
              b = (color >> 16) & 255u;
    const i32 hi = std::max({r, g, b}), lo = std::min({r, g, b});
    const i32 sum = hi + lo, delta = hi - lo;
    const i32 luminance = (sum * 240 + 255) / 510;
    i32 hue = 160, saturation = 0;
    if (delta != 0) {
        const i32 divisor = luminance <= 120 ? sum : 510 - sum;
        saturation = (delta * 240 + divisor / 2) / divisor;
        const i32 rd = ((hi - r) * 40 + delta / 2) / delta;
        const i32 gd = ((hi - g) * 40 + delta / 2) / delta;
        const i32 bd = ((hi - b) * 40 + delta / 2) / delta;
        hue = hi == r ? bd - gd : hi == g ? 80 + rd - bd : 160 + gd - rd;
        if (hue < 0) hue += 240;
        if (hue > 240) hue -= 240;
    }
    hue_out = hue;
    lum_out = luminance;
    sat_out = saturation;
}

void shlwapi_ColorRGBToHLS(Marshaler& m) {
    i32 hue = 0, luminance = 0, saturation = 0;
    rgb_to_hls(m.arg32(0), hue, luminance, saturation);
    (void)m.memory().write_u16(m.arg_ptr(1), static_cast<u16>(hue));
    (void)m.memory().write_u16(m.arg_ptr(2), static_cast<u16>(luminance));
    (void)m.memory().write_u16(m.arg_ptr(3), static_cast<u16>(saturation));
}

u32 hls_to_rgb(i32 h, i32 l, i32 s) {
    if (s == 0) {
        // Windows requires the achromatic hue sentinel (oracle).
        const u32 gray = h == 160 ? static_cast<u32>(l * 255 / 240) : 0;
        return gray | (gray << 8) | (gray << 16);
    }
    const i32 upper = l <= 120 ? (l * (240 + s) + 120) / 240
                               : l + s - (l * s + 120) / 240;
    const i32 lower = 2 * l - upper;
    const auto channel = [&](i32 hue) -> u32 {
        if (hue < 0) hue += 240;
        if (hue > 240) hue -= 240;
        const i32 value = hue < 40 ? lower + ((upper - lower) * hue + 20) / 40
            : hue < 120 ? upper
            : hue < 160 ? lower + ((upper - lower) * (160 - hue) + 20) / 40
            : lower;
        return static_cast<u32>((value * 255 + 120) / 240);
    };
    return channel(h + 80) | (channel(h) << 8) | (channel(h - 80) << 16);
}

void shlwapi_ColorHLSToRGB(Marshaler& m) {
    m.set_return(hls_to_rgb(static_cast<u16>(m.arg32(0)), static_cast<u16>(m.arg32(1)),
                            static_cast<u16>(m.arg32(2))));
}

// COLORREF ColorAdjustLuma(COLORREF clrRGB, int n, BOOL fScale).
// Learn: n is in tenths of a percent of the luminance range; with fScale
// the change scales the current luminance. Measured on Windows 11
// (wine_staples_lib_probe coloradjustluma, x86 = x64), on the
// ColorRGBToHLS luminance L (0..240):
//  * n == 0 returns clrRGB unchanged, its high byte included; any other n
//    returns ColorHLSToRGB of the adjusted value, high byte 0;
//  * fScale FALSE moves L by n * 240 / 1000 (truncated), clamped to 0..240
//    (0x808080: n=100 -> 999999, n=333 -> d3d3d3, n=-1 -> 7f7f7f);
//  * fScale (any nonzero BOOL) moves L by (240 - L) * n / 1000 rounded for
//    n > 0, and by L * n / 1000 rounded down for n < 0 (0x808080: n=333 ->
//    aaaaaa, n=-1 -> 7e7e7e; 0xffffff n=-1 -> fdfdfd).
// Brightening with fScale matches Windows within one rounding step (9 of the
// 110 probe values differ by 1-2 per channel). Beyond the documented range
// (|n| >= 1000 with fScale) Windows' arithmetic wraps (0x808080 n=1000 ->
// 000000, n=-1500 -> c0c0c0); here L is clamped to 0..240 instead.
void shlwapi_ColorAdjustLuma(Marshaler& m) {
    const u32 color = m.arg32(0);
    const i32 n = static_cast<i32>(m.arg32(1));
    const bool scale = m.arg32(2) != 0;
    if (n == 0) {
        m.set_return(color);
        return;
    }
    i32 hue = 0, lum = 0, sat = 0;
    rgb_to_hls(color, hue, lum, sat);
    i64 next = lum;
    if (!scale) {
        next += static_cast<i64>(n) * 240 / 1000;
    } else if (n > 0) {
        next += ((240 - static_cast<i64>(lum)) * n + 500) / 1000;
    } else {
        const i64 product = static_cast<i64>(lum) * n;  // <= 0
        next += -((-product + 999) / 1000);
    }
    next = std::clamp<i64>(next, 0, 240);
    m.set_return(hls_to_rgb(hue, static_cast<i32>(next), sat));
}

// BOOL IsOS(DWORD dwOS). Windows Vista and later export this by name;
// older callers resolve the same contract through SHLWAPI ordinal 437.
void shlwapi_IsOS(Marshaler& m) {
    // OS_WOW6432 (30): a 32-bit process on 64-bit Windows, the view
    // IsWow64Process gives (measured: 1 for x86, 0 for x64).
    constexpr u32 OS_WOW6432 = 30;
    const u32 feature = m.arg32(0);
    if (feature == OS_WOW6432) {
        m.set_return(m.cpu_is_64bit() ? 0u : 1u);
        return;
    }
    m.set_return(is_os(feature) ? 1u : 0u);
}

// IStream* SHCreateMemStream(const BYTE* pInit, UINT cbInit)
//
// This API is exported by ordinal 12 on every supported Windows version
// (and by name on Vista and later). The returned pointer is a real
// guest-visible COM IStream owned by the process COM manager.
void shlwapi_SHCreateMemStream(Marshaler& m, ShlwapiCtx& c) {
    if (c.com == nullptr) {
        m.set_return(0);
        return;
    }
    const GuestAddr initial = m.arg_ptr(0);
    const u32 size = static_cast<u32>(m.arg(1));
    m.set_return(c.com->create_memory_stream(m, initial, size));
}

// LPWSTR StrChrW(LPCWSTR pszStart, WCHAR wMatch)
void shlwapi_StrChrW(Marshaler& m) {
    GuestAddr start = m.arg_ptr(0);
    u16 match = static_cast<u16>(m.arg(1) & 0xFFFF);
    GuestAddr found = str_chr_w(m, start, match);
    m.set_return(static_cast<u64>(found));
}

// int StrCmpW(LPCWSTR psz1, LPCWSTR psz2)
// https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-strcmpw
// Compared over raw UTF-16 code units: narrowing to the host string type
// first would fold distinct characters together and report equality for
// strings the guest expects to differ.
void shlwapi_StrCmpW(Marshaler& m) {
    const GuestAddr a = m.arg_ptr(0);
    const GuestAddr b = m.arg_ptr(1);
    if (a == 0 || b == 0) {
        // Learn does not define NULL inputs; order them consistently
        // rather than dereferencing.
        m.set_return(static_cast<u64>(static_cast<i64>(
            (a == b) ? 0 : (a == 0 ? -1 : 1))));
        return;
    }
    i32 result = 0;
    for (usize i = 0; i < 0x8000; ++i) {
        const auto ca = m.read_u16(a + static_cast<GuestAddr>(i * 2));
        const auto cb = m.read_u16(b + static_cast<GuestAddr>(i * 2));
        if (ca.is_err() || cb.is_err()) break;
        const u16 va = ca.value();
        const u16 vb = cb.value();
        if (va != vb) {
            result = (va < vb) ? -1 : 1;
            break;
        }
        if (va == 0) break;
    }
    m.set_return(static_cast<u64>(static_cast<i64>(result)));
}

// int StrCmpIW(PCWSTR psz1, PCWSTR psz2); int StrCmpN{,I}{A,W}(psz1, psz2,
// int nChar). https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-strcmpiw,
// -strcmpnw, -strcmpniw: zero when equal, negative when psz1 is less,
// positive when greater; the I forms ignore case; the N forms compare at
// most nChar characters from the beginning.
void shlwapi_StrCmpIW(Marshaler& m) {
    m.set_return(static_cast<u64>(static_cast<i64>(
        shlwapi_compare(m, true, true, m.arg_ptr(0), m.arg_ptr(1), std::nullopt))));
}

/// StrCmpN{,I}{W,A}: the registration loop's (wide, ignore_case) as
/// template arguments.
template <bool Wide, bool IgnoreCase>
void shlwapi_StrCmpN(Marshaler& m) {
    m.set_return(static_cast<u64>(static_cast<i64>(shlwapi_compare(
        m, Wide, IgnoreCase, m.arg_ptr(0), m.arg_ptr(1), static_cast<i32>(m.arg32(2))))));
}

// BOOL PathCanonicalizeW(LPWSTR pszDst, LPCWSTR pszSrc)
// https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-pathcanonicalizew
// BOOL PathCanonicalize{W,A}(LPTSTR pszBuf, LPCTSTR pszPath)
// https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-pathcanonicalizew
// Measured (s7_shlwapi_probe.expected): a NULL argument is FALSE /
// ERROR_INVALID_PARAMETER; a source of MAX_PATH or more (units for W,
// bytes for A) is FALSE / ERROR_FILENAME_EXCED_RANGE with pszBuf emptied;
// success leaves the last error alone.
void shlwapi_path_canonicalize(Marshaler& m, bool wide) {
    const GuestAddr dst = m.arg_ptr(0);
    const GuestAddr src = m.arg_ptr(1);
    if (dst == 0 || src == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    usize byte_len = 0;
    const std::vector<u16> in = wide ? read_units(m, src) : read_ansi_units(m, src, &byte_len);
    std::vector<u16> out;
    const bool too_long = !wide && byte_len >= 260;
    if (too_long || !path_canonicalize_units(in, out)) {
        if (wide) (void)m.write_u16(dst, 0);
        else (void)m.write_u8(dst, 0);
        set_last_error(206u);  // ERROR_FILENAME_EXCED_RANGE
        m.set_return(0);
        return;
    }
    m.set_return((wide ? write_units(m, dst, out) : write_ansi_units(m, dst, out)) ? 1 : 0);
}

void shlwapi_PathCanonicalizeW(Marshaler& m) {
    shlwapi_path_canonicalize(m, true);
}

void shlwapi_PathCanonicalizeA(Marshaler& m) {
    shlwapi_path_canonicalize(m, false);
}

// BOOL PathIsRelativeW(LPCWSTR pszPath)
void shlwapi_PathIsRelativeW(Marshaler& m) {
    GuestAddr path_ptr = m.arg_ptr(0);
    auto s = m.read_wide_string(path_ptr, 4096);
    if (s.is_err()) {
        m.set_return(1);
        return;
    }
    bool rel = is_relative_ascii_path(s.value());
    m.set_return(rel ? 1 : 0);
}

// BOOL PathIsRelativeA(LPCSTR pszPath)
// https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-pathisrelativea
void shlwapi_PathIsRelativeA(Marshaler& m) {
    GuestAddr path_ptr = m.arg_ptr(0);
    if (path_ptr == 0) {
        m.set_return(1);
        return;
    }
    auto s = m.read_ansi_string(path_ptr, 4096);
    if (s.is_err()) {
        m.set_return(1);
        return;
    }
    m.set_return(is_relative_ascii_path(s.value()) ? 1 : 0);
}

// LPWSTR PathCombineW(LPWSTR pszDest, LPCWSTR pszDir, LPCWSTR pszFile)
void shlwapi_PathCombineW(Marshaler& m) {
    GuestAddr dest_ptr = m.arg_ptr(0);
    GuestAddr dir_ptr = m.arg_ptr(1);
    GuestAddr file_ptr = m.arg_ptr(2);

    auto dir = m.read_wide_string(dir_ptr, 4096);
    auto file = m.read_wide_string(file_ptr, 4096);
    if (dir.is_err() || file.is_err() || dest_ptr == 0) {
        m.set_return(0);
        return;
    }
    std::string combined = path_combine_ascii(dir.value(), file.value());
    (void)m.write_wide_string(dest_ptr, combined);
    m.set_return(static_cast<u64>(dest_ptr));
}

// LPSTR PathCombineA(LPSTR pszDest, LPCSTR pszDir, LPCSTR pszFile)
// https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-pathcombinea
void shlwapi_PathCombineA(Marshaler& m) {
    GuestAddr dest_ptr = m.arg_ptr(0);
    GuestAddr dir_ptr = m.arg_ptr(1);
    GuestAddr file_ptr = m.arg_ptr(2);
    if (dest_ptr == 0 || (dir_ptr == 0 && file_ptr == 0)) {
        m.set_return(0);
        return;
    }
    std::string dir;
    std::string file;
    if (dir_ptr != 0) {
        auto r = m.read_ansi_string(dir_ptr, 4096);
        if (r.is_err()) {
            m.set_return(0);
            return;
        }
        dir = std::move(r.value());
    }
    if (file_ptr != 0) {
        auto r = m.read_ansi_string(file_ptr, 4096);
        if (r.is_err()) {
            m.set_return(0);
            return;
        }
        file = std::move(r.value());
    }
    std::string combined = path_combine_ascii(dir, file);
    if (m.write_ansi_string(dest_ptr, combined).is_err()) {
        m.set_return(0);
        return;
    }
    m.set_return(static_cast<u64>(dest_ptr));
}

// BOOL PathAppend{W,A}(LPTSTR pszPath, LPCTSTR pszMore)
// https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-pathappendw
// Measured rules in path_append_units; on overflow pszPath is emptied
// and FALSE returned with the last error untouched.
void shlwapi_path_append(Marshaler& m, bool wide) {
    const GuestAddr path_ptr = m.arg_ptr(0);
    const GuestAddr more_ptr = m.arg_ptr(1);
    if (path_ptr == 0 || more_ptr == 0) {
        m.set_return(0);
        return;
    }
    const std::vector<u16> path = wide ? read_units(m, path_ptr) : read_ansi_units(m, path_ptr);
    const std::vector<u16> more = wide ? read_units(m, more_ptr) : read_ansi_units(m, more_ptr);
    std::vector<u16> out;
    if (!path_append_units(path, more, out)) {
        if (wide) (void)m.write_u16(path_ptr, 0);
        else (void)m.write_u8(path_ptr, 0);
        m.set_return(0);
        return;
    }
    m.set_return((wide ? write_units(m, path_ptr, out) : write_ansi_units(m, path_ptr, out)) ? 1 : 0);
}

void shlwapi_PathAppendW(Marshaler& m) {
    shlwapi_path_append(m, true);
}

void shlwapi_PathAppendA(Marshaler& m) {
    shlwapi_path_append(m, false);
}

// BOOL PathRemoveFileSpecW(LPWSTR pszPath)
void shlwapi_PathRemoveFileSpecW(Marshaler& m) {
    GuestAddr path_ptr = m.arg_ptr(0);
    if (path_ptr == 0) {
        m.set_return(0);
        return;
    }
    auto path = m.read_wide_string(path_ptr, 4096);
    if (path.is_err()) {
        m.set_return(0);
        return;
    }
    std::string s = normalize_seps(path.value());
    s = strip_trailing_seps(std::move(s));
    auto pos = s.find_last_of('\\');
    if (pos == std::string::npos) {
        m.set_return(0);
        return;
    }
    s.resize(pos);
    (void)m.write_wide_string(path_ptr, s);
    m.set_return(1);
}

// BOOL PathRemoveFileSpecA(LPSTR pszPath)
// https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-pathremovefilespeca
void shlwapi_PathRemoveFileSpecA(Marshaler& m) {
    GuestAddr path_ptr = m.arg_ptr(0);
    if (path_ptr == 0) {
        m.set_return(0);
        return;
    }
    auto path = m.read_ansi_string(path_ptr, 4096);
    if (path.is_err()) {
        m.set_return(0);
        return;
    }
    std::string s = normalize_seps(path.value());
    s = strip_trailing_seps(std::move(s));
    auto pos = s.find_last_of('\\');
    if (pos == std::string::npos) {
        m.set_return(0);
        return;
    }
    s.resize(pos);
    if (m.write_ansi_string(path_ptr, s).is_err()) {
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

// LPWSTR PathAddBackslashW(LPWSTR pszPath)
void shlwapi_PathAddBackslashW(Marshaler& m) {
    GuestAddr path_ptr = m.arg_ptr(0);
    if (path_ptr == 0) {
        m.set_return(0);
        return;
    }
    auto path = m.read_wide_string(path_ptr, 4096);
    if (path.is_err()) {
        m.set_return(0);
        return;
    }
    std::string s = normalize_seps(path.value());
    if (s.empty() || !is_path_sep(s.back())) {
        s.push_back('\\');
        (void)m.write_wide_string(path_ptr, s);
    }
    // Return pointer to the null terminator after the (possibly appended) backslash.
    // String length in UTF-16 code units = s.size(), so null terminator is at s.size()*2.
    m.set_return(static_cast<u64>(path_ptr + s.size() * 2));
}

// HRESULT DllGetVersion(DLLVERSIONINFO* pdvi)
void shlwapi_DllGetVersion(Marshaler& m) {
    GuestAddr pdvi = m.arg_ptr(0);
    if (pdvi != 0) {
        // DLLVERSIONINFO:
        // DWORD cbSize;
        // DWORD dwMajorVersion;
        // DWORD dwMinorVersion;
        // DWORD dwBuildNumber;
        // DWORD dwPlatformID;
        // We'll write a plausible version.
        (void)m.write_u32(pdvi + 4, 6);  // major
        (void)m.write_u32(pdvi + 8, 0);  // minor
        (void)m.write_u32(pdvi + 12, 0); // build
        (void)m.write_u32(pdvi + 16, 2); // VER_PLATFORM_WIN32_NT
    }
    m.set_return(S_OK);
}

// HRESULT SHAutoComplete(HWND hwndEdit, DWORD dwFlags)
// Used to enable shell-style autocomplete in edit controls. Safe to stub.
void shlwapi_SHAutoComplete(Marshaler& m) {
    if (m.arg(0) == 0) { m.set_return(0x80070057u /* E_INVALIDARG */); return; }
    (void)m;
    m.set_return(S_OK);
}

// BOOL PathFileExistsW(LPCWSTR pszPath)
void shlwapi_PathFileExistsW(Marshaler& m, ShlwapiCtx& c) {
    GuestAddr path_ptr = m.arg_ptr(0);
    if (path_ptr == 0 || c.vfs == nullptr) {
        m.set_return(0);
        return;
    }
    auto path = m.read_wide_string(path_ptr, 4096);
    if (path.is_err()) {
        m.set_return(0);
        return;
    }
    const std::string& s = path.value();
    if (s.empty()) {
        m.set_return(0);
        return;
    }
    // Normalize forward slashes to backslashes for VFS
    std::string win_path = s;
    std::replace(win_path.begin(), win_path.end(), '/', '\\');
    auto info = c.vfs->stat(win_path);
    const bool exists = info.is_ok();
    VITREO_TRACE("[shlwapi] PathFileExistsW('%s') -> %s\n",
                 s.c_str(), exists ? "TRUE" : "FALSE");
    // Learn: "If the file does not exist, GetLastError will return
    // ERROR_FILE_NOT_FOUND"; measured: ERROR_PATH_NOT_FOUND when a
    // directory on the way is missing.
    if (!exists) set_last_error(vfs_error_to_win32(info.error()));
    m.set_return(exists ? 1 : 0);
}

/// One function for both forms, as the registration loop's single lambda
/// was: its two `reported` flags stay shared by A and W.
// Learn PathIsDirectoryEmptyA/W; Windows oracle captures define BOOL,
// LastError, search-buffer bounds and bare-drive behavior.
void shlwapi_path_is_directory_empty(Marshaler& m, capsule::Vfs* vfs, bool wide) {
    const GuestAddr pointer = m.arg_ptr(0);
    if (pointer == 0) { m.set_return(0); return; }
    std::vector<u16> units;
    std::vector<u8> bytes;
    bool terminated = false;
    for (usize i = 0; i < directory_empty_sdk::MAX_PATH; ++i) {
        const GuestAddr address = pointer + i * (wide ? sizeof(u16) : sizeof(u8));
        u16 value;
        if (wide) {
            auto read = m.read_u16(address);
            if (read.is_err()) { (void)m.raise_access_violation(false, address); m.set_return(0); return; }
            value = read.value();
        } else {
            auto read = m.read_u8(address);
            if (read.is_err()) { (void)m.raise_access_violation(false, address); m.set_return(0); return; }
            value = read.value();
        }
        if (value == 0) { terminated = true; break; }
        if (wide) units.push_back(value); else bytes.push_back(static_cast<u8>(value));
    }
    if (!terminated) { m.set_return(0); return; }
    if (!wide && !bytes.empty()) {
        units.resize(bytes.size());
        const auto decoded = codepage::multi_byte_to_wide(codepage::kCpAcp, 0,
            bytes.data(), bytes.size(), units.data(), units.size());
        if (!decoded.ok()) { set_last_error(decoded.error); m.set_return(0); return; }
        units.resize(decoded.count);
    }
    if (units.empty()) { m.set_return(0); return; }
    const bool separator = units.back() == '\\' || units.back() == '/';
    // The measured search appends "\\*.*" (or "*.*" after a separator).
    const usize search_length = wide ? units.size() : bytes.size();
    if (search_length + (separator ? 3u : 4u) >= directory_empty_sdk::MAX_PATH) {
        m.set_return(0); return;
    }
    const bool extended = units.size() >= 4 && units[0] == '\\' &&
        units[1] == '\\' && units[2] == '?' && units[3] == '\\';
    const auto name_begin = units.begin() + (extended ? 4 : 0);
    if (std::find(name_begin, units.end(), static_cast<u16>('*')) != units.end() ||
        std::find(name_begin, units.end(), static_cast<u16>('?')) != units.end()) {
        set_last_error(directory_empty_sdk::ERROR_INVALID_NAME); m.set_return(0); return;
    }
    std::vector<u8> utf8(units.size() * 3);
    const auto encoded = codepage::wide_to_multi_byte(codepage::kCpUtf8, 0,
        units.data(), units.size(), utf8.data(), utf8.size(), nullptr, false);
    if (!encoded.ok()) { set_last_error(encoded.error); m.set_return(0); return; }
    std::string path(reinterpret_cast<const char*>(utf8.data()), encoded.count);
    std::replace(path.begin(), path.end(), '/', '\\');
    // The VFS has drive mounts, not network-share/device mounts. Do
    // not reinterpret these namespaces as a default-drive directory.
    if (path.starts_with("\\\\")) {
        const bool drive_namespace = path.size() >= 7 &&
            (path[2] == '?' || path[2] == '.') && path[3] == '\\' &&
            ((path[4] >= 'A' && path[4] <= 'Z') || (path[4] >= 'a' && path[4] <= 'z')) &&
            path[5] == ':' && path[6] == '\\';
        if (!drive_namespace) {
            static std::atomic_flag reported = ATOMIC_FLAG_INIT;
            if (!reported.test_and_set()) std::fprintf(stderr,
                "[vitreo] UNIMPLEMENTED shlwapi.dll!%s: UNC or device namespace has no capsule mount\n",
                wide ? directory_empty_sdk::name_W : directory_empty_sdk::name_A);
            set_last_error(directory_empty_sdk::ERROR_CALL_NOT_IMPLEMENTED);
            m.set_return(0); return;
        }
    }
    // Unlike C:., this API searches the root for the bare C: form.
    if (path.size() == 2 && path[1] == ':') path.push_back('\\');
    // Search treats trailing spaces as part of the directory component;
    // keep them interior so VFS's final-component trimming cannot erase them.
    if (path.back() == ' ') path.push_back('\\');
    if (vfs == nullptr) {
        static std::atomic_flag reported = ATOMIC_FLAG_INIT;
        if (!reported.test_and_set()) std::fprintf(stderr,
            "[vitreo] UNIMPLEMENTED shlwapi.dll!%s: capsule VFS unavailable\n",
            wide ? directory_empty_sdk::name_W : directory_empty_sdk::name_A);
        set_last_error(directory_empty_sdk::ERROR_CALL_NOT_IMPLEMENTED); m.set_return(0); return;
    }
    const auto entries = vfs->list_dir(path);
    if (entries.is_err()) {
        const auto error = entries.error();
        set_last_error(error == capsule::VfsError::FileNotFound || error == capsule::VfsError::PathNotFound ||
            error == capsule::VfsError::DriveNotMounted
            ? directory_empty_sdk::ERROR_PATH_NOT_FOUND
            : error == capsule::VfsError::NotADirectory ? directory_empty_sdk::ERROR_DIRECTORY
            : vfs_error_to_win32(error));
        m.set_return(0); return;
    }
    const bool empty = std::none_of(entries.value().begin(), entries.value().end(),
        [](const capsule::DirectoryEntry& entry) { return entry.name != "." && entry.name != ".."; });
    if (empty) set_last_error(directory_empty_sdk::ERROR_NO_MORE_FILES);
    m.set_return(empty ? 1 : 0);
}

void shlwapi_PathIsDirectoryEmptyA(Marshaler& m, ShlwapiCtx& c) {
    shlwapi_path_is_directory_empty(m, c.vfs, false);
}

void shlwapi_PathIsDirectoryEmptyW(Marshaler& m, ShlwapiCtx& c) {
    shlwapi_path_is_directory_empty(m, c.vfs, true);
}

// BOOL PathIsDirectoryW(LPCWSTR pszPath)
// Learn: returns (BOOL)FILE_ATTRIBUTE_DIRECTORY (0x10) when the path is a
// directory; otherwise FALSE.
void shlwapi_PathIsDirectoryW(Marshaler& m, ShlwapiCtx& c) {
    GuestAddr path_ptr = m.arg_ptr(0);
    if (path_ptr == 0 || c.vfs == nullptr) {
        m.set_return(0);
        return;
    }
    auto path = m.read_wide_string(path_ptr, 4096);
    if (path.is_err()) {
        m.set_return(0);
        return;
    }
    std::string win_path = path.value();
    if (win_path.empty()) {
        m.set_return(0);
        return;
    }
    std::replace(win_path.begin(), win_path.end(), '/', '\\');
    constexpr u32 FILE_ATTRIBUTE_DIRECTORY = 0x10;
    u32 result = 0;
    if (auto st = c.vfs->stat(win_path); st.is_ok() &&
        capsule::has_attribute(st.value().attributes,
                               capsule::FileAttributes::Directory)) {
        result = FILE_ATTRIBUTE_DIRECTORY;
    }
    VITREO_TRACE("[shlwapi] PathIsDirectoryW('%s') -> %s\n",
                 win_path.c_str(), result ? "TRUE" : "FALSE");
    m.set_return(result);
}

// BOOL PathFileExistsA(LPCSTR pszPath)
// https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-pathfileexistsa
void shlwapi_PathFileExistsA(Marshaler& m, ShlwapiCtx& c) {
    GuestAddr path_ptr = m.arg_ptr(0);
    if (path_ptr == 0 || c.vfs == nullptr) {
        m.set_return(0);
        return;
    }
    auto path = m.read_ansi_string(path_ptr, 4096);
    if (path.is_err()) {
        m.set_return(0);
        return;
    }
    std::string win_path = path.value();
    std::replace(win_path.begin(), win_path.end(), '/', '\\');
    auto info = c.vfs->stat(win_path);
    const bool exists = info.is_ok();
    if (!exists) set_last_error(vfs_error_to_win32(info.error()));
    VITREO_TRACE("[shlwapi] PathFileExistsA('%s') -> %s\n",
                 win_path.c_str(), exists ? "TRUE" : "FALSE");
    m.set_return(exists ? 1 : 0);
}

// BOOL PathMatchSpecW(LPCWSTR pszFile, LPCWSTR pszSpec)
void shlwapi_PathMatchSpecW(Marshaler& m) {
    const GuestAddr path_ptr = m.arg_ptr(0);
    const GuestAddr spec_ptr = m.arg_ptr(1);
    if (path_ptr == 0 || spec_ptr == 0) {
        m.set_return(0);
        return;
    }

    const auto path = read_utf16_z(m, path_ptr, 4096);
    const auto spec = read_utf16_z(m, spec_ptr, 4096);
    const bool matches = path_match_spec_list(path, spec);
    VITREO_TRACE("[shlwapi] PathMatchSpecW(path_len=%zu, spec_len=%zu) -> %s\n",
                 path.size(), spec.size(), matches ? "TRUE" : "FALSE");
    m.set_return(matches ? 1u : 0u);
}

// WCHAR SHStripMneumonicW(LPWSTR pszMenu) -- ordinal 225
// CHAR  SHStripMneumonicA(LPSTR  pszMenu) -- ordinal 203
//
// Removes the mnemonic marker from a menu string in place and returns the
// mnemonic character, or 0 if there was none. Documented behavior:
//
//   "Str&ing"     -> "String"  mnemonic 'i'
//   "String (&S)" -> "String"  mnemonic 'S'   (Unicode only, XP or later)
//
// Imported by ordinal through the Visual C++ delay-load helper. A missing
// export makes GetProcAddress return NULL, the helper raise 0xC06D007F
// (ERROR_PROC_NOT_FOUND), and the caller then call the address the helper
// never filled in.
//
// "&&" is the established escape for a literal ampersand, so it collapses
// to one '&' and is never treated as the mnemonic. Only the first mnemonic
// marker is consumed; any later lone '&' is left as written, matching the
// singular "the mnemonic marker" the documentation describes.
void shlwapi_strip_mneumonic(Marshaler& m, bool wide) {
    const GuestAddr text = m.arg_ptr(0);
    if (text == 0) {
        m.set_return(0);
        return;
    }
    constexpr u32 MAX_UNITS = 4096;
    const u32 unit = wide ? 2u : 1u;

    std::vector<u32> in;
    in.reserve(64);
    for (u32 i = 0; i < MAX_UNITS; ++i) {
        const GuestAddr at = text + i * unit;
        u32 value = 0;
        if (wide) {
            auto r = m.read_u16(at);
            if (r.is_err()) { m.set_return(0); return; }
            value = r.value();
        } else {
            auto r = m.read_u8(at);
            if (r.is_err()) { m.set_return(0); return; }
            value = r.value();
        }
        if (value == 0) break;
        in.push_back(value);
    }

    std::vector<u32> out;
    out.reserve(in.size());
    u32 mneumonic = 0;
    for (usize i = 0; i < in.size();) {
        // "(&X)" is the parenthesized form; it takes a preceding space too.
        if (mneumonic == 0 && wide && in[i] == '(' && i + 3 < in.size() &&
            in[i + 1] == '&' && in[i + 2] != ')' && in[i + 3] == ')') {
            mneumonic = in[i + 2];
            if (!out.empty() && out.back() == ' ') out.pop_back();
            i += 4;
            continue;
        }
        if (in[i] == '&' && i + 1 < in.size() && in[i + 1] == '&') {
            out.push_back('&');   // escaped literal ampersand
            i += 2;
            continue;
        }
        if (mneumonic == 0 && in[i] == '&' && i + 1 < in.size()) {
            mneumonic = in[i + 1];
            ++i;                  // drop the marker, keep the character
            continue;
        }
        out.push_back(in[i]);
        ++i;
    }

    for (usize i = 0; i < out.size(); ++i) {
        const GuestAddr at = text + static_cast<u32>(i) * unit;
        if (wide) (void)m.write_u16(at, static_cast<u16>(out[i]));
        else (void)m.write_u8(at, static_cast<u8>(out[i]));
    }
    const GuestAddr terminator =
        text + static_cast<u32>(out.size()) * unit;
    if (wide) (void)m.write_u16(terminator, 0);
    else (void)m.write_u8(terminator, 0);

    m.set_return(mneumonic);
}

// HRESULT IUnknown_QueryService(IUnknown* punk, REFGUID guidService,
//     REFIID riid, void** ppvOut) -- shlwapi ordinal 176 (Learn; dumpbin
// shlwapi.dll). Learn: QueryInterface punk for IServiceProvider and
// propagate its QueryService result; *ppvOut is NULL on failure.
// Measured (iunknown_queryservice_probe, x86 = x64): *ppvOut is cleared
// first; a NULL punk, or one without IServiceProvider, returns E_NOTIMPL
// (Learn says E_FAIL; Windows 11 returns 0x80004001); the provider's
// QueryService is called once with the caller's ppvOut and its HRESULT
// returned; the provider reference from QueryInterface is released.
void shlwapi_IUnknown_QueryService(Marshaler& m, ShlwapiCtx& c) {
    constexpr u32 kE_NOTIMPL = 0x80004001u;
    static constexpr Guid kIID_IServiceProvider{
        0x6D5140C1u, 0x7436u, 0x11CEu, {0x80, 0x34, 0x00, 0xAA, 0x00, 0x60, 0x09, 0xFA}};
    const GuestAddr punk = m.arg_ptr(0);
    const GuestAddr service = m.arg_ptr(1);
    const GuestAddr riid = m.arg_ptr(2);
    const GuestAddr ppv = m.arg_ptr(3);
    if (ppv != 0) (void)m.write_ptr(ppv, 0);
    if (punk == 0 || ppv == 0) {
        m.set_return(kE_NOTIMPL);
        return;
    }
    if (c.com == nullptr || !c.com->guest_call()) {
        static std::atomic<bool> once{false};
        if (!once.exchange(true)) {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED shlwapi!IUnknown_QueryService: "
                                 "no guest COM caller\n");
        }
        m.set_return(hresult::E_FAIL);
        return;
    }
    // The IID lives in this thread's COM scratch (its last 16 bytes); the
    // provider pointer is received in the caller's own ppvOut, then cleared.
    const GuestAddr scratch = c.com->wait_run_scratch(m);
    if (scratch == 0) {
        m.set_return(hresult::E_OUTOFMEMORY);
        return;
    }
    const GuestAddr iid = scratch + 80;
    const auto iid_bytes = guid_to_le_bytes(kIID_IServiceProvider);
    (void)m.memory().write_bytes(iid, reinterpret_cast<const Byte*>(iid_bytes.data()),
                                 iid_bytes.size());
    const u64 qi_args[3] = {punk, iid, ppv};
    const u32 qi = c.com->call_guest_slot(m, punk, 0, qi_args, 3);
    const GuestAddr provider = qi == S_OK ? static_cast<GuestAddr>(m.read_ptr(ppv).value_or(0)) : 0;
    (void)m.write_ptr(ppv, 0);
    if (provider == 0) {
        m.set_return(kE_NOTIMPL);
        return;
    }
    const u64 qs_args[4] = {provider, service, riid, ppv};
    const u32 hr = c.com->call_guest_slot(m, provider, 3, qs_args, 4);
    c.com->guest_iunknown_release(m, provider);
    m.set_return(hr);
}

// HRESULT QISearch(void* that, LPCQITAB pqit, REFIID riid, void** ppv)
// shlwapi ordinal 219 (dumpbin shlwapi.dll). Learn:
// https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-qisearch
// QITAB is { const IID* piid; int dwOffset; } with the pointer's
// alignment, so the stride is 8 on x86 and 16 on x64. The table ends
// at piid == NULL. IUnknown selects the first entry. A match writes
// (BYTE*)that + dwOffset and AddRefs that interface.
void shlwapi_QISearch(Marshaler& m, ShlwapiCtx& c) {
    using hresult::E_NOINTERFACE;
    using hresult::E_POINTER;
    using hresult::E_INVALIDARG;
    const GuestAddr that = m.arg_ptr(0);
    const GuestAddr pqit = m.arg_ptr(1);
    const GuestAddr riid = m.arg_ptr(2);
    const GuestAddr ppv = m.arg_ptr(3);
    if (ppv == 0) {
        m.set_return(E_POINTER);
        return;
    }
    const auto clear_out = [&] { (void)m.write_ptr(ppv, 0); };
    if (that == 0 || pqit == 0 || riid == 0) {
        clear_out();
        m.set_return(E_INVALIDARG);
        return;
    }
    std::array<u8, 16> want{};
    if (m.memory().read_bytes(riid, reinterpret_cast<Byte*>(want.data()), 16)
            .is_err()) {
        clear_out();
        m.set_return(E_INVALIDARG);
        return;
    }
    const bool want_unknown = want == guid_to_le_bytes(kIID_IUnknown);
    const u32 stride = m.cpu_is_64bit() ? 16u : 8u;
    const u32 offset_at = m.cpu_is_64bit() ? 8u : 4u;
    GuestAddr first_iface = 0;
    bool have_first = false;
    for (u32 i = 0; i < 64; ++i) {
        const GuestAddr entry = pqit + i * stride;
        const auto piid_r = m.read_ptr(entry);
        const auto off_r = m.read_u32(entry + offset_at);
        if (piid_r.is_err() || off_r.is_err()) {
            clear_out();
            m.set_return(E_INVALIDARG);
            return;
        }
        const GuestAddr piid = static_cast<GuestAddr>(piid_r.value());
        if (piid == 0) break;
        const i32 dw_offset = static_cast<i32>(off_r.value());
        const GuestAddr iface = static_cast<GuestAddr>(
            static_cast<i64>(static_cast<u64>(that)) + dw_offset);
        if (!have_first) {
            first_iface = iface;
            have_first = true;
        }
        std::array<u8, 16> got{};
        if (m.memory().read_bytes(piid, reinterpret_cast<Byte*>(got.data()), 16)
                .is_err()) {
            clear_out();
            m.set_return(E_INVALIDARG);
            return;
        }
        if (want == got || (want_unknown && i == 0)) {
            (void)m.write_ptr(ppv, iface);
            if (c.com != nullptr) (void)c.com->guest_iunknown_addref(m, iface);
            m.set_return(S_OK);
            return;
        }
    }
    if (want_unknown && have_first) {
        (void)m.write_ptr(ppv, first_iface);
        if (c.com != nullptr) (void)c.com->guest_iunknown_addref(m, first_iface);
        m.set_return(S_OK);
        return;
    }
    clear_out();
    m.set_return(E_NOINTERFACE);
}

void shlwapi_SHStripMneumonicW(Marshaler& m) {
    shlwapi_strip_mneumonic(m, true);
}

void shlwapi_SHStripMneumonicA(Marshaler& m) {
    shlwapi_strip_mneumonic(m, false);
}

// LPWSTR PathFindExtensionW(LPCWSTR pszPath)
void shlwapi_PathFindExtensionW(Marshaler& m) {
    GuestAddr path_ptr = m.arg_ptr(0);
    if (path_ptr == 0) {
        m.set_return(0);
        return;
    }
    GuestAddr last_dot = 0;
    GuestAddr null_term = path_ptr;
    for (usize i = 0; i < 65536; i++) {
        auto ch = m.read_u16(path_ptr + i * 2);
        if (ch.is_err() || ch.value() == 0) {
            null_term = path_ptr + i * 2;
            break;
        }
        if (ch.value() == static_cast<u16>('.')) {
            last_dot = path_ptr + i * 2;
        }
        // Measured: '\\' and ' ' end an extension ("a.b c" has
        // none); '/' does not ("a.b/c" -> ".b/c").
        if (ch.value() == static_cast<u16>('\\') || ch.value() == static_cast<u16>(' ')) {
            last_dot = 0;
        }
    }
    m.set_return(static_cast<u64>(last_dot ? last_dot : null_term));
}

// LPCSTR PathFindExtensionA(LPCSTR pszPath)
// Returns address of '.' before the extension, or of the terminating NUL.
void shlwapi_PathFindExtensionA(Marshaler& m) {
    GuestAddr path_ptr = m.arg_ptr(0);
    if (path_ptr == 0) {
        m.set_return(0);
        return;
    }
    GuestAddr last_dot = 0;
    GuestAddr null_term = path_ptr;
    for (usize i = 0; i < 65536; i++) {
        auto ch = m.read_u8(path_ptr + i);
        if (ch.is_err() || ch.value() == 0) {
            null_term = path_ptr + i;
            break;
        }
        if (ch.value() == static_cast<u8>('.')) {
            last_dot = path_ptr + i;
        }
        // Same rule as PathFindExtensionW (measured there).
        if (ch.value() == static_cast<u8>('\\') ||
            ch.value() == static_cast<u8>(' ')) {
            last_dot = 0;
        }
    }
    m.set_return(static_cast<u64>(last_dot ? last_dot : null_term));
}

// BOOL PathRenameExtensionA/W(LPTSTR pszPath, LPCTSTR pszExt)
// https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-pathrenameextensiona
void shlwapi_path_rename_extension(Marshaler& m, bool wide) {
    constexpr usize kMaxPath = 260;
    const GuestAddr path_ptr = m.arg_ptr(0);
    const GuestAddr ext_ptr = m.arg_ptr(1);
    if (path_ptr == 0 || ext_ptr == 0) {
        m.set_return(0);
        return;
    }
    const auto path = wide
        ? m.read_wide_string(path_ptr, kMaxPath)
        : m.read_ansi_string(path_ptr, kMaxPath);
    const auto ext = wide
        ? m.read_wide_string(ext_ptr, kMaxPath)
        : m.read_ansi_string(ext_ptr, kMaxPath);
    if (path.is_err() || ext.is_err()) {
        m.set_return(0);
        return;
    }
    std::string result = path.value();
    usize cut = result.size();
    for (usize i = 0; i < result.size(); ++i) {
        const char c = result[i];
        if (c == '.') cut = i;
        if (c == '\\' || c == '/') cut = result.size();
    }
    result.resize(cut);
    result += ext.value();
    if (result.size() >= kMaxPath) {
        m.set_return(0);
        return;
    }
    const auto written = wide
        ? m.write_wide_string(path_ptr, result)
        : m.write_ansi_string(path_ptr, result);
    m.set_return(written.is_ok() ? 1u : 0u);
}

void shlwapi_PathRenameExtensionA(Marshaler& m) {
    shlwapi_path_rename_extension(m, false);
}

void shlwapi_PathRenameExtensionW(Marshaler& m) {
    shlwapi_path_rename_extension(m, true);
}

// BOOL PathStripToRootW(LPWSTR pszPath)
void shlwapi_PathStripToRootW(Marshaler& m) {
    GuestAddr path_ptr = m.arg_ptr(0);
    if (path_ptr == 0) {
        m.set_return(0);
        return;
    }
    auto path = m.read_wide_string(path_ptr, 4096);
    if (path.is_err()) {
        m.set_return(0);
        return;
    }
    std::string s = path.value();
    if (s.size() >= 3 && std::isalpha(static_cast<unsigned char>(s[0])) &&
        s[1] == ':' && (s[2] == '\\' || s[2] == '/')) {
        std::string root = s.substr(0, 3);
        root[2] = '\\';
        (void)m.write_wide_string(path_ptr, root);
        m.set_return(1);
    } else {
        m.set_return(0);
    }
}

// BOOL PathStripToRootA(LPSTR pszPath)
void shlwapi_PathStripToRootA(Marshaler& m) {
    GuestAddr path_ptr = m.arg_ptr(0);
    if (path_ptr == 0) {
        m.set_return(0);
        return;
    }
    auto path = m.read_ansi_string(path_ptr, 4096);
    if (path.is_err()) {
        m.set_return(0);
        return;
    }
    std::string s = path.value();
    if (s.size() >= 3 && std::isalpha(static_cast<unsigned char>(s[0])) &&
        s[1] == ':' && (s[2] == '\\' || s[2] == '/')) {
        std::string root = s.substr(0, 3);
        root[2] = '\\';
        (void)m.write_ansi_string(path_ptr, root);
        m.set_return(1);
    } else {
        m.set_return(0);
    }
}

// BOOL PathIsUNCA(LPCSTR pszPath)
void shlwapi_PathIsUNCA(Marshaler& m) {
    GuestAddr path_ptr = m.arg_ptr(0);
    if (path_ptr == 0) {
        m.set_return(0);
        return;
    }
    auto ch0 = m.read_u8(path_ptr);
    auto ch1 = m.read_u8(path_ptr + 1);
    bool is_unc = ch0.is_ok() && ch1.is_ok() &&
                  ch0.value() == static_cast<u8>('\\') &&
                  ch1.value() == static_cast<u8>('\\');
    m.set_return(is_unc ? 1 : 0);
}

// BOOL PathIsUNCW(LPCWSTR pszPath)
void shlwapi_PathIsUNCW(Marshaler& m) {
    GuestAddr path_ptr = m.arg_ptr(0);
    if (path_ptr == 0) {
        m.set_return(0);
        return;
    }
    auto ch0 = m.read_u16(path_ptr);
    auto ch1 = m.read_u16(path_ptr + 2);
    bool is_unc = ch0.is_ok() && ch1.is_ok() &&
                  ch0.value() == static_cast<u16>('\\') &&
                  ch1.value() == static_cast<u16>('\\');
    m.set_return(is_unc ? 1 : 0);
}

// BOOL PathQuoteSpaces{A,W}(LPSTR/LPWSTR lpsz)       (MAX_PATH buffer)
// BOOL PathUnquoteSpaces{A,W}(LPSTR/LPWSTR lpsz)
//
// Learn PathQuoteSpacesW / PathUnquoteSpacesW; the behaviour is
// tools/oracle_probe/shlwapi_quote_spaces_probe{,.x86}.expected
// (shlwapi.dll and kernelbase.dll agree, both bitnesses, A and W alike,
// the code units compared raw: DBCS trail bytes are never ' ' or '"'):
//  - Quote: TRUE when the string contains a space (U+0020 only: not a
//    tab, not U+00A0) and its length is at most MAX_PATH-3, so the quoted
//    string and its NUL fit MAX_PATH; it is wrapped in quotes even when
//    already quoted. Otherwise FALSE and the buffer is untouched.
//  - Unquote: TRUE when the first and the last unit are '"' (a lone '"'
//    counts; no length limit). The last unit becomes NUL and the string
//    and both NULs move down one unit: the units at [len-2] and [len-1]
//    end NUL, the original NUL at [len] stays. Otherwise FALSE, untouched.
//  - NULL is FALSE. Neither function changes the last error.
void shlwapi_path_quote_spaces(Marshaler& m, bool wide, bool quote) {
    const GuestAddr at = m.arg_ptr(0);
    const u32 unit = wide ? 2u : 1u;
    if (at == 0) {
        m.set_return(0);
        return;
    }
    auto read = [&](usize i) -> std::optional<u16> {
        const GuestAddr a = at + static_cast<GuestAddr>(i * unit);
        if (wide) {
            auto v = m.read_u16(a);
            return v.is_ok() ? std::optional<u16>(v.value()) : std::nullopt;
        }
        auto v = m.read_u8(a);
        return v.is_ok() ? std::optional<u16>(v.value()) : std::nullopt;
    };
    auto write = [&](usize i, u16 v) {
        const GuestAddr a = at + static_cast<GuestAddr>(i * unit);
        return wide ? m.write_u16(a, v).is_ok() : m.write_u8(a, static_cast<u8>(v)).is_ok();
    };
    std::vector<u16> text;
    for (;;) {
        const auto c = read(text.size());
        if (!c) {
            m.set_return(0);
            return;
        }
        if (*c == 0) break;
        text.push_back(*c);
    }
    const usize len = text.size();
    constexpr usize kMaxPath = 260;
    bool ok = true;
    if (quote) {
        if (std::find(text.begin(), text.end(), u16{' '}) == text.end() || len + 3 > kMaxPath) {
            m.set_return(0);
            return;
        }
        ok = write(0, '"');
        for (usize i = 0; ok && i < len; ++i) ok = write(i + 1, text[i]);
        ok = ok && write(len + 1, '"') && write(len + 2, 0);
    } else {
        if (len == 0 || text.front() != '"' || text.back() != '"') {
            m.set_return(0);
            return;
        }
        for (usize i = 0; ok && i + 2 < len; ++i) ok = write(i, text[i + 1]);
        if (ok && len >= 2) ok = write(len - 2, 0);
        ok = ok && write(len - 1, 0);
    }
    m.set_return(ok ? 1 : 0);
}

void shlwapi_PathQuoteSpacesA(Marshaler& m) {
    shlwapi_path_quote_spaces(m, false, true);
}

void shlwapi_PathQuoteSpacesW(Marshaler& m) {
    shlwapi_path_quote_spaces(m, true, true);
}

void shlwapi_PathUnquoteSpacesA(Marshaler& m) {
    shlwapi_path_quote_spaces(m, false, false);
}

void shlwapi_PathUnquoteSpacesW(Marshaler& m) {
    shlwapi_path_quote_spaces(m, true, false);
}

// LSTATUS SHDeleteKeyW(HKEY hkey, LPCWSTR pszSubKey)
// LSTATUS SHDeleteKeyA(HKEY hkey, LPCSTR  pszSubKey)
//
// Learn: "Deletes a subkey and all its descendants." That recursion is the
// whole reason the wrapper exists -- RegDeleteKey on NT refuses a key that
// still has subkeys -- so this forwards to the registry's delete-tree core,
// which removes every descendant and then the named subkey itself. A NULL
// or empty pszSubKey clears hkey in place (its values and subkeys); the key
// the caller holds open cannot delete itself.
//
// Returns a system error code (ERROR_SUCCESS on success), not a BOOL.
// Deleting a key that is not there is ERROR_FILE_NOT_FOUND, which is what
// the registry core already reports; without a registry the correct answer
// is ERROR_INVALID_HANDLE rather than a fabricated success or a blanket
// "not found" that hides an unwired runtime.
void shlwapi_delete_key_tree(Marshaler& m, RegistryThunks* registry, bool wide) {
    const u64 hkey = m.arg(0);
    const GuestAddr subkey_ptr = m.arg_ptr(1);
    if (registry == nullptr) {
        m.set_return(6u); // ERROR_INVALID_HANDLE
        return;
    }
    std::wstring subkey;
    if (subkey_ptr != 0) {
        if (wide) {
            for (u16 ch : read_utf16_z(m, subkey_ptr, 4096)) {
                subkey.push_back(static_cast<wchar_t>(ch));
            }
        } else {
            auto ansi = m.read_ansi_string(subkey_ptr, 4096);
            if (ansi.is_ok()) {
                for (char c : ansi.value()) {
                    subkey.push_back(
                        static_cast<wchar_t>(static_cast<unsigned char>(c)));
                }
            }
        }
    }
    m.set_return(registry->reg_delete_tree(hkey, subkey));
}

void shlwapi_SHDeleteKeyW(Marshaler& m, ShlwapiCtx& c) {
    shlwapi_delete_key_tree(m, c.registry, true);
}

void shlwapi_SHDeleteKeyA(Marshaler& m, ShlwapiCtx& c) {
    shlwapi_delete_key_tree(m, c.registry, false);
}

// ======================================================================
// SHGetValue / SHSetValue / SHDeleteValue / SHDeleteEmptyKey (A and W).
//
// Learn (shlwapi.h) gives only the signatures and "returns a Win32 error
// code"; every size and output rule below was measured on Windows 11 by
// tools/oracle_probe/shlwapi_regsec_shell_probe.c (identical on x86 and x64):
//  * SHGetValue reports REG_EXPAND_SZ as REG_SZ with the environment
//    expanded; its size is max(raw, expanded) whether the call succeeds or
//    not (get_expand*, get_grow*). The ANSI form takes the expanded size
//    from ExpandEnvironmentStringsA, one byte larger, for the required
//    size (geta_grow_sizeonly 14 for a 13-byte result).
//  * A size query or a too-small buffer reports one character of slack
//    for REG_SZ and two for REG_MULTI_SZ (get_sz_sizeonly 10 for an 8-byte
//    value, get_multi_sizeonly 14 for 10); a successful read reports the
//    exact size. An unterminated string is returned terminated
//    (get_raw_noterm, get_raw_odd, get_raw_empty).
//  * ERROR_MORE_DATA leaves pvData untouched; a missing value stores
//    REG_NONE in *pdwType, a missing subkey leaves it alone; pvData without
//    pcbData is ERROR_INVALID_PARAMETER.
//  * SHDeleteEmptyKey refuses a key holding any value (the default one
//    included) or subkey with ERROR_DIR_NOT_EMPTY; a NULL pszSubKey is
//    ERROR_INVALID_PARAMETER, while "" deletes hkey's own key.
// ======================================================================
struct ShRegName {
    bool present{false};
    std::wstring text;
};

ShRegName sh_reg_read_name(Marshaler& m, GuestAddr ptr, bool wide) {
    ShRegName out;
    if (ptr == 0) return out;
    out.present = true;
    if (wide) {
        for (u16 ch : read_utf16_z(m, ptr, 32768)) {
            out.text.push_back(static_cast<wchar_t>(ch));
        }
        return out;
    }
    auto ansi = m.read_ansi_string(ptr, 32768);
    if (ansi.is_err() || ansi.value().empty()) return out;
    const std::string& bytes = ansi.value();
    std::vector<u16> units(bytes.size() * 2 + 1);
    const auto r = codepage::multi_byte_to_wide(
        codepage::ansi_code_page(), 0,
        reinterpret_cast<const u8*>(bytes.data()), bytes.size(),
        units.data(), units.size());
    for (u32 i = 0; r.ok() && i < r.count; ++i) {
        out.text.push_back(static_cast<wchar_t>(units[i]));
    }
    return out;
}

// Open hkey\pszSubKey (NULL or "" is hkey itself). Returns the key to use
// and whether it must be closed.
u32 sh_reg_open_sub(RegistryThunks* registry, u64 hkey, const ShRegName& sub, bool create,
                    u64& key, bool& opened) {
    key = hkey;
    opened = false;
    if (!registry->is_valid_key(hkey)) return 6u;  // ERROR_INVALID_HANDLE
    if (sub.text.empty()) return 0u;
    u32 err = create ? registry->reg_create_key_ex_w(hkey, sub.text, &key, nullptr)
                     : registry->reg_open_key_ex_w(hkey, sub.text, 0, 0x02000000u /* MAXIMUM_ALLOWED */, &key);
    if (err != 0u) return err;
    opened = true;
    return 0u;
}

std::vector<u8> sh_reg_to_ansi(const u8* bytes, u32 size) {
    std::vector<u8> out;
    const u32 units = size / 2;
    if (units == 0) return out;
    std::vector<u16> wide(units);
    std::memcpy(wide.data(), bytes, static_cast<usize>(units) * 2);
    out.resize(static_cast<usize>(units) * 4);
    const auto r = codepage::wide_to_multi_byte(
        codepage::ansi_code_page(), 0, wide.data(), wide.size(),
        out.data(), out.size(), nullptr, false);
    out.resize(r.ok() ? r.count : 0);
    return out;
}

/// SHGetValue's body on explicit arguments (SHRegGetUSValue reads HKCU and
/// HKLM through it); returns the LSTATUS.
u32 sh_get_value_core(Marshaler& m, RegistryThunks* registry, bool wide, u64 hkey,
                      GuestAddr sub_ptr, GuestAddr name_ptr, GuestAddr type_ptr,
                      GuestAddr data_ptr, GuestAddr size_ptr) {
    constexpr u32 kRegSz = 1, kRegExpandSz = 2, kRegMultiSz = 7;
    constexpr u32 kRrfAny = 0x0000FFFFu, kRrfNoExpand = 0x10000000u;
    const ShRegName sub = sh_reg_read_name(m, sub_ptr, wide);
    const ShRegName name = sh_reg_read_name(m, name_ptr, wide);
    if (registry == nullptr) return 6u;
    u64 key = 0;
    bool opened = false;
    u32 err = sh_reg_open_sub(registry, hkey, sub, false, key, opened);
    if (err != 0u) {
        return err;
    }
    auto close = [&] { if (opened) (void)registry->reg_close_key(key); };

    // The stored bytes, unexpanded.
    u32 type = 0, raw_size = 0;
    err = registry->reg_get_value_w(key, L"", name.text, kRrfAny | kRrfNoExpand,
                                    &type, nullptr, &raw_size);
    if (err != 0u) {
        close();
        if (type_ptr != 0) (void)m.write_u32(type_ptr, 0u);  // REG_NONE
        return err;
    }
    std::vector<u8> raw(raw_size);
    err = registry->reg_get_value_w(key, L"", name.text, kRrfAny | kRrfNoExpand,
                                    &type, raw.data(), &raw_size);
    std::vector<u8> expanded;
    if (err == 0u && type == kRegExpandSz) {
        u32 exp_size = 0, exp_type = 0;
        err = registry->reg_get_value_w(key, L"", name.text, kRrfAny, &exp_type,
                                        nullptr, &exp_size);
        if (err == 0u) {
            expanded.resize(exp_size);
            err = registry->reg_get_value_w(key, L"", name.text, kRrfAny, &exp_type,
                                            expanded.data(), &exp_size);
        }
    }
    close();
    if (err != 0u) {
        return err;
    }

    // What a successful read stores (`content`, reported as `success`)
    // and what a size query or short buffer reports (`required`).
    std::vector<u8> content;
    std::vector<u8> underlay;  // REG_EXPAND_SZ: the stored form, read first
    u32 success = 0, required = 0, need = 0;
    const u32 unit = wide ? 2u : 1u;
    auto terminate = [unit](std::vector<u8> bytes) {
        // Drop a trailing partial unit; append a terminator unless the
        // last whole unit already is one (get_raw_odd / get_raw_noterm).
        bytes.resize(bytes.size() / unit * unit);
        bool terminated = bytes.size() >= unit;
        for (u32 i = 0; terminated && i < unit; ++i) {
            terminated = bytes[bytes.size() - unit + i] == 0;
        }
        if (!terminated) bytes.insert(bytes.end(), unit, 0);
        return bytes;
    };
    if (type == kRegExpandSz) {
        std::vector<u8> raw_form = wide ? raw : sh_reg_to_ansi(raw.data(), raw_size);
        std::vector<u8> exp_form = wide ? expanded
                                        : sh_reg_to_ansi(expanded.data(),
                                                  static_cast<u32>(expanded.size()));
        exp_form = terminate(std::move(exp_form));
        const u32 raw_len = static_cast<u32>(raw_form.size());
        const u32 exp_len = static_cast<u32>(exp_form.size());
        success = std::max(raw_len, exp_len);
        required = std::max(raw_len, wide ? exp_len : exp_len + 1u);
        // The ANSI expansion needs room for ExpandEnvironmentStringsA's
        // extra byte before it succeeds.
        need = wide ? success : required;
        content = std::move(exp_form);
        underlay = std::move(raw_form);
        type = kRegSz;
    } else if (type == kRegSz || type == kRegMultiSz) {
        std::vector<u8> form = wide ? raw : sh_reg_to_ansi(raw.data(), raw_size);
        const u32 stored = static_cast<u32>(form.size());
        form = terminate(std::move(form));
        success = static_cast<u32>(form.size());
        if (type == kRegMultiSz) {
            required = success + 2u * unit;  // get_multi*_sizeonly
        } else {
            // One unit of slack, plus the terminator a whole-unit
            // unterminated string lacks: 8 -> 10 terminated, 8 -> 12
            // unterminated, odd 7 -> 9, empty 0 -> 2 (get_*_sizeonly).
            const bool appended = success != stored;
            const bool whole_units = stored != 0 && stored % unit == 0;
            required = stored + unit + (appended && whole_units ? unit : 0u);
        }
        content = std::move(form);
        need = success;
    } else {
        content = std::move(raw);
        success = required = need = static_cast<u32>(content.size());
    }

    if (data_ptr != 0 && size_ptr == 0) {
        return 87u;  // ERROR_INVALID_PARAMETER (get_data_nocb)
    }
    if (type_ptr != 0) (void)m.write_u32(type_ptr, type);
    if (size_ptr == 0) {
        return 0u;
    }
    if (data_ptr == 0) {
        (void)m.write_u32(size_ptr, required);
        return 0u;
    }
    const u32 capacity = m.read_u32(size_ptr).value_or(0);
    // A REG_EXPAND_SZ whose stored form fits but whose expansion does not:
    // Windows leaves a partial expansion in pvData; Vitreo leaves the buffer
    // untouched.
    if (capacity < need) {
        (void)m.write_u32(size_ptr, required);
        return 234u;  // ERROR_MORE_DATA
    }
    // The expansion lands over the stored string, so bytes past the
    // expanded terminator still hold the unexpanded tail (get_expand).
    for (const std::vector<u8>* bytes : {&underlay, &content}) {
        if (!bytes->empty() &&
            m.memory().write_bytes(data_ptr,
                                   reinterpret_cast<const Byte*>(bytes->data()),
                                   bytes->size()).is_err()) {
            return 998u;  // ERROR_NOACCESS
        }
    }
    (void)m.write_u32(size_ptr, success);
    return 0u;
}

void shlwapi_get_value(Marshaler& m, RegistryThunks* registry, bool wide) {
    m.set_return(sh_get_value_core(m, registry, wide, m.arg(0), m.arg_ptr(1), m.arg_ptr(2),
                                   m.arg_ptr(3), m.arg_ptr(4), m.arg_ptr(5)));
}

void shlwapi_SHGetValueW(Marshaler& m, ShlwapiCtx& c) {
    shlwapi_get_value(m, c.registry, true);
}

void shlwapi_SHGetValueA(Marshaler& m, ShlwapiCtx& c) {
    shlwapi_get_value(m, c.registry, false);
}

// LSTATUS SHSetValue(HKEY, LPCTSTR pszSubKey, LPCTSTR pszValue, DWORD
// dwType, LPCVOID pvData, DWORD cbData): RegCreateKeyEx on the subkey,
// then RegSetValueEx. Any dwType is stored despite Learn's "must be
// REG_SZ" (set_badtype, set_dword); NULL pvData with a nonzero cbData is
// RegSetValueEx's ERROR_NOACCESS (set_null_data_cb).
void shlwapi_set_value(Marshaler& m, RegistryThunks* registry, bool wide) {
    const u64 hkey = m.arg(0);
    const ShRegName sub = sh_reg_read_name(m, m.arg_ptr(1), wide);
    const ShRegName name = sh_reg_read_name(m, m.arg_ptr(2), wide);
    const u32 type = m.arg32(3);
    const GuestAddr data_ptr = m.arg_ptr(4);
    const u32 size = m.arg32(5);
    if (registry == nullptr) {
        m.set_return(6u);
        return;
    }
    std::vector<u8> data(size);
    if (size != 0) {
        if (data_ptr == 0 ||
            m.memory().read_bytes(data_ptr, reinterpret_cast<Byte*>(data.data()),
                                  size).is_err()) {
            m.set_return(998u);  // ERROR_NOACCESS
            return;
        }
    }
    u64 key = 0;
    bool opened = false;
    u32 err = sh_reg_open_sub(registry, hkey, sub, true, key, opened);
    if (err != 0u) {
        m.set_return(err);
        return;
    }
    if (wide) {
        err = registry->reg_set_value_ex_w(key, name.text, type, data.data(), size);
    } else {
        // RegSetValueExA's own conversion of string data; the name is
        // already wide (CP_ACP).
        constexpr u32 kRegSz = 1, kRegExpandSz = 2, kRegMultiSz = 7;
        if (type == kRegSz || type == kRegExpandSz || type == kRegMultiSz) {
            std::vector<u16> units(static_cast<usize>(size) + 1);
            const auto r = codepage::multi_byte_to_wide(
                codepage::ansi_code_page(), 0, data.data(), data.size(),
                units.data(), units.size());
            std::vector<u8> bytes(static_cast<usize>(r.ok() ? r.count : 0) * 2);
            if (!bytes.empty()) std::memcpy(bytes.data(), units.data(), bytes.size());
            err = registry->reg_set_value_ex_w(key, name.text, type, bytes.data(),
                                               static_cast<u32>(bytes.size()));
        } else {
            err = registry->reg_set_value_ex_w(key, name.text, type, data.data(), size);
        }
    }
    if (opened) (void)registry->reg_close_key(key);
    m.set_return(err);
}

void shlwapi_SHSetValueW(Marshaler& m, ShlwapiCtx& c) {
    shlwapi_set_value(m, c.registry, true);
}

void shlwapi_SHSetValueA(Marshaler& m, ShlwapiCtx& c) {
    shlwapi_set_value(m, c.registry, false);
}

// LSTATUS SHDeleteValue(HKEY, LPCTSTR pszSubKey, LPCTSTR pszValue). A
// NULL pszValue names the default value (delval_default).
void shlwapi_delete_value(Marshaler& m, RegistryThunks* registry, bool wide) {
    const u64 hkey = m.arg(0);
    const ShRegName sub = sh_reg_read_name(m, m.arg_ptr(1), wide);
    const ShRegName name = sh_reg_read_name(m, m.arg_ptr(2), wide);
    if (registry == nullptr) {
        m.set_return(6u);
        return;
    }
    u64 key = 0;
    bool opened = false;
    u32 err = sh_reg_open_sub(registry, hkey, sub, false, key, opened);
    if (err == 0u) {
        err = registry->reg_delete_value_w(key, name.text);
        if (opened) (void)registry->reg_close_key(key);
    }
    m.set_return(err);
}

void shlwapi_SHDeleteValueW(Marshaler& m, ShlwapiCtx& c) {
    shlwapi_delete_value(m, c.registry, true);
}

void shlwapi_SHDeleteValueA(Marshaler& m, ShlwapiCtx& c) {
    shlwapi_delete_value(m, c.registry, false);
}

// LSTATUS SHDeleteEmptyKey(HKEY, LPCTSTR pszSubKey): delete the key only
// when it holds no value and no subkey.
void shlwapi_delete_empty_key(Marshaler& m, RegistryThunks* registry, bool wide) {
    const u64 hkey = m.arg(0);
    const ShRegName sub = sh_reg_read_name(m, m.arg_ptr(1), wide);
    if (registry == nullptr) {
        m.set_return(6u);
        return;
    }
    if (!registry->is_valid_key(hkey)) {
        m.set_return(6u);
        return;
    }
    if (!sub.present) {
        m.set_return(87u);  // delempty_null_sub
        return;
    }
    u64 key = hkey;
    bool opened = false;
    if (!sub.text.empty()) {
        const u32 err = registry->reg_open_key_ex_w(hkey, sub.text, 0, 0x02000000u /* MAXIMUM_ALLOWED */, &key);
        if (err != 0u) {
            m.set_return(err);
            return;
        }
        opened = true;
    }
    u32 subkeys = 0, values = 0, max_sub = 0, max_name = 0, max_data = 0;
    u32 err = registry->reg_query_info_key_a(key, &subkeys, &max_sub, &values,
                                             &max_name, &max_data);
    if (opened) (void)registry->reg_close_key(key);
    if (err == 0u && (subkeys != 0 || values != 0)) err = 145u;  // ERROR_DIR_NOT_EMPTY
    if (err == 0u) err = registry->reg_delete_key(hkey, sub.text);
    m.set_return(err);
}

void shlwapi_SHDeleteEmptyKeyW(Marshaler& m, ShlwapiCtx& c) {
    shlwapi_delete_empty_key(m, c.registry, true);
}

void shlwapi_SHDeleteEmptyKeyA(Marshaler& m, ShlwapiCtx& c) {
    shlwapi_delete_empty_key(m, c.registry, false);
}

// int StrCmpLogicalW(PCWSTR psz1, PCWSTR psz2). Learn: case-insensitive,
// digit runs compared by their numeric value, -1 / 0 / 1. Windows orders the
// rest of the text as CompareString's word sort does (punctuation before
// digits before letters, hyphen and apostrophe ignored first and then
// sorting after: "co-op" > "coop", "_a" < "a", soft hyphen ignored), and a
// NULL pointer on either side answers -2 (wine_staples_lib_probe
// strcmplogicalw logical_null_*). That is CompareString(NORM_IGNORECASE |
// SORT_DIGITSASNUMBERS) - CSTR_EQUAL, with Windows' tie-break for digit runs
// of equal value: the longer run (more leading zeros) sorts first
// ("file010" < "file10", "file0" > "file00", "IMG_0001" < "IMG_001").
void shlwapi_StrCmpLogicalW(Marshaler& m) {
    constexpr u32 kNormIgnoreCase = 0x00000001, kSortDigitsAsNumbers = 0x00000008;
    constexpr i32 kCstrEqual = 2;
    const GuestAddr a = m.arg_ptr(0), b = m.arg_ptr(1);
    LocaleStringManager* strings = g_locale_strings.load();
    if (a == 0 || b == 0 || strings == nullptr) {
        m.set_return(static_cast<u32>(-2));
        return;
    }
    const std::vector<u16> sa = read_utf16_z(m, a, 32768), sb = read_utf16_z(m, b, 32768);
    i32 r = LocaleStringManager::compare_units(sa, sb, kNormIgnoreCase | kSortDigitsAsNumbers);
    if (r == 0) {  // CompareString failed
        m.set_return(static_cast<u32>(-2));
        return;
    }
    r -= kCstrEqual;
    if (r == 0) {
        // Equal under numeric comparison: digit runs that differ only in
        // leading zeros decide, the longer run first.
        const auto is_digit = [](u16 c) { return c >= u'0' && c <= u'9'; };
        usize i = 0, j = 0;
        while (i < sa.size() && j < sb.size()) {
            if (is_digit(sa[i]) && is_digit(sb[j])) {
                usize ei = i, ej = j;
                while (ei < sa.size() && is_digit(sa[ei])) ++ei;
                while (ej < sb.size() && is_digit(sb[ej])) ++ej;
                if (ei - i != ej - j) {
                    r = (ei - i) > (ej - j) ? -1 : 1;
                    break;
                }
                i = ei;
                j = ej;
                continue;
            }
            ++i;
            ++j;
        }
    }
    m.set_return(static_cast<u32>(r < 0 ? -1 : r > 0 ? 1 : 0));
}

// HRESULT SHStrDupW(LPCWSTR psz, LPWSTR* ppwsz). Learn: a CoTaskMemAlloc copy
// in *ppwsz, NULL there on failure. NULL psz: E_INVALIDARG with *ppwsz NULL
// (wine_staples_lib_probe dup_null); the last error is never touched.
void shlwapi_SHStrDupW(Marshaler& m, ShlwapiCtx& c) {
    constexpr u32 kEInvalidArg = 0x80070057u, kEOutOfMemory = 0x8007000Eu;
    const GuestAddr src = m.arg_ptr(0), out = m.arg_ptr(1);
    if (out == 0) {
        m.set_return(kEInvalidArg);
        return;
    }
    if (src == 0) {
        (void)m.write_ptr(out, 0);
        m.set_return(kEInvalidArg);
        return;
    }
    std::vector<u16> text = read_utf16_z(m, src, 0);
    text.push_back(0);
    const GuestAddr copy = c.com != nullptr ? c.com->co_task_mem_alloc_guest(text.size() * 2) : 0;
    if (copy == 0 || m.memory().write_bytes(copy, reinterpret_cast<const u8*>(text.data()),
                                            text.size() * 2).is_err()) {
        (void)m.write_ptr(out, 0);
        m.set_return(kEOutOfMemory);
        return;
    }
    (void)m.write_ptr(out, copy);
    m.set_return(0u);
}

// LSTATUS SHRegGetUSValueW(LPCWSTR pszSubKey, LPCWSTR pszValue, DWORD* pdwType,
// void* pvData, DWORD* pcbData, BOOL fIgnoreHKCU, void* pvDefaultData,
// DWORD dwDefaultDataSize). Learn: HKCU\pszSubKey first unless fIgnoreHKCU,
// then HKLM; when neither answers and a default is given, the default is
// copied and ERROR_SUCCESS returned. Each read is SHGetValue's (REG_EXPAND_SZ
// expanded to REG_SZ, sizes with its slack). Measured on Windows 11
// (wine_staples_lib_probe shreggetusvaluew, x86 = x64):
//  * any HKCU failure falls through to HKLM -- a missing value under an
//    existing key (only_lm), and ERROR_MORE_DATA too (sz_small: 2, from the
//    HKLM read), with *pcbData back to the caller's value;
//  * the default applies only when pvDefaultData, dwDefaultDataSize and
//    pvData are given and it fits *pcbData; then *pcbData becomes its size
//    and *pdwType keeps the caller's value (missing_default); a default with
//    NULL pvData sets *pcbData to 0 (missing_default_nodata); otherwise the
//    last read's error is returned;
//  * a NULL pszSubKey crashes inside Windows' shlwapi; here it reads the
//    root keys themselves.
void shlwapi_SHRegGetUSValueW(Marshaler& m, ShlwapiCtx& c) {
    constexpr u64 kHkeyCurrentUser = 0x80000001u, kHkeyLocalMachine = 0x80000002u;
    const GuestAddr sub = m.arg_ptr(0), value = m.arg_ptr(1), type_ptr = m.arg_ptr(2);
    const GuestAddr data_ptr = m.arg_ptr(3), size_ptr = m.arg_ptr(4);
    const bool ignore_hkcu = m.arg32(5) != 0;
    const GuestAddr def_ptr = m.arg_ptr(6);
    const u32 def_size = m.arg32(7);
    const u32 caller_size = size_ptr != 0 ? m.read_u32(size_ptr).value_or(0) : 0;
    const u32 caller_type = type_ptr != 0 ? m.read_u32(type_ptr).value_or(0) : 0;
    u32 err = 2;  // ERROR_FILE_NOT_FOUND
    for (const u64 root : {kHkeyCurrentUser, kHkeyLocalMachine}) {
        if (root == kHkeyCurrentUser && ignore_hkcu) continue;
        if (size_ptr != 0) (void)m.write_u32(size_ptr, caller_size);
        err = sh_get_value_core(m, c.registry, true, root, sub, value, type_ptr, data_ptr, size_ptr);
        if (err == 0) {
            m.set_return(0u);
            return;
        }
    }
    if (size_ptr != 0) (void)m.write_u32(size_ptr, caller_size);
    if (def_ptr != 0 && def_size != 0 && size_ptr != 0) {
        if (data_ptr == 0) {
            (void)m.write_u32(size_ptr, 0);
        } else if (def_size <= caller_size) {
            std::vector<u8> bytes(def_size);
            if (m.memory().read_bytes(def_ptr, bytes.data(), bytes.size()).is_ok() &&
                m.memory().write_bytes(data_ptr, bytes.data(), bytes.size()).is_ok()) {
                (void)m.write_u32(size_ptr, def_size);
                if (type_ptr != 0) (void)m.write_u32(type_ptr, caller_type);
                m.set_return(0u);
                return;
            }
        }
    }
    m.set_return(err);
}

void shlwapi_SHCreateStreamOnFileEx_row(Marshaler& m, ShlwapiCtx& c) {
    shlwapi_SHCreateStreamOnFileEx(m, c.com);
}
void shlwapi_SHCreateStreamOnFileA_row(Marshaler& m, ShlwapiCtx& c) {
    shlwapi_SHCreateStreamOnFile(m, c.com, false);
}
void shlwapi_SHCreateStreamOnFileW_row(Marshaler& m, ShlwapiCtx& c) {
    shlwapi_SHCreateStreamOnFile(m, c.com, true);
}

/// The exports registered before the path extras and the URL family, in
/// registration order (a thunk's address is its position).
constexpr ExportRow<ShlwapiCtx> kShlwapiExports[] = {
    row<ShlwapiCtx, shlwapi_ColorRGBToHLS>("ColorRGBToHLS", 0, 16),
    row<ShlwapiCtx, shlwapi_ColorHLSToRGB>("ColorHLSToRGB", 0, 12),
    row<ShlwapiCtx, shlwapi_IsOS>("IsOS", 437, 4),
    row<ShlwapiCtx, shlwapi_SHCreateMemStream>("SHCreateMemStream", 12, 8),
    row<ShlwapiCtx, shlwapi_StrChrW>("StrChrW", 0, 8),
    row<ShlwapiCtx, shlwapi_StrCmpW>("StrCmpW", 0, 8),
    row<ShlwapiCtx, shlwapi_StrCmpIW>("StrCmpIW", 0, 8),
    row<ShlwapiCtx, shlwapi_StrCmpN<true, false>>("StrCmpNW", 0, 12),
    row<ShlwapiCtx, shlwapi_StrCmpN<true, true>>("StrCmpNIW", 0, 12),
    row<ShlwapiCtx, shlwapi_StrCmpN<false, false>>("StrCmpNA", 0, 12),
    row<ShlwapiCtx, shlwapi_StrCmpN<false, true>>("StrCmpNIA", 0, 12),
    row<ShlwapiCtx, shlwapi_PathCanonicalizeW>("PathCanonicalizeW", 0, 8),
    row<ShlwapiCtx, shlwapi_PathCanonicalizeA>("PathCanonicalizeA", 0, 8),
    row<ShlwapiCtx, shlwapi_PathIsRelativeW>("PathIsRelativeW", 0, 4),
    row<ShlwapiCtx, shlwapi_PathIsRelativeA>("PathIsRelativeA", 0, 4),
    row<ShlwapiCtx, shlwapi_PathCombineW>("PathCombineW", 0, 12),
    row<ShlwapiCtx, shlwapi_PathCombineA>("PathCombineA", 0, 12),
    row<ShlwapiCtx, shlwapi_PathAppendW>("PathAppendW", 0, 8),
    row<ShlwapiCtx, shlwapi_PathAppendA>("PathAppendA", 0, 8),
    row<ShlwapiCtx, shlwapi_PathRemoveFileSpecW>("PathRemoveFileSpecW", 0, 4),
    row<ShlwapiCtx, shlwapi_PathRemoveFileSpecA>("PathRemoveFileSpecA", 0, 4),
    row<ShlwapiCtx, shlwapi_PathAddBackslashW>("PathAddBackslashW", 0, 4),
    row<ShlwapiCtx, shlwapi_DllGetVersion>("DllGetVersion", 0, 4),
    row<ShlwapiCtx, shlwapi_SHAutoComplete>("SHAutoComplete", 0, 8),
    row<ShlwapiCtx, shlwapi_PathFileExistsW>("PathFileExistsW", 0, 4),
    row<ShlwapiCtx, shlwapi_PathIsDirectoryEmptyA>(directory_empty_sdk::name_A, 0, directory_empty_sdk::argument_bytes),
    row<ShlwapiCtx, shlwapi_PathIsDirectoryEmptyW>(directory_empty_sdk::name_W, 0, directory_empty_sdk::argument_bytes),
    row<ShlwapiCtx, shlwapi_PathIsDirectoryW>("PathIsDirectoryW", 0, 4),
    row<ShlwapiCtx, shlwapi_PathFileExistsA>("PathFileExistsA", 0, 4),
    row<ShlwapiCtx, shlwapi_PathMatchSpecW>("PathMatchSpecW", 0, 8),
};

/// The exports registered after the URL family, in registration order.
constexpr ExportRow<ShlwapiCtx> kShlwapiShellExports[] = {
    row<ShlwapiCtx, shlwapi_QISearch>("QISearch", 219, 16),
    row<ShlwapiCtx, shlwapi_IUnknown_QueryService>("IUnknown_QueryService", 176, 16),
    row<ShlwapiCtx, shlwapi_SHStripMneumonicW>("SHStripMneumonicW", 225, 4),
    row<ShlwapiCtx, shlwapi_SHStripMneumonicA>("SHStripMneumonicA", 203, 4),
    row<ShlwapiCtx, shlwapi_PathFindExtensionW>("PathFindExtensionW", 0, 4),
    row<ShlwapiCtx, shlwapi_PathFindExtensionA>("PathFindExtensionA", 0, 4),
    row<ShlwapiCtx, shlwapi_PathRenameExtensionA>("PathRenameExtensionA", 0, 8),
    row<ShlwapiCtx, shlwapi_PathRenameExtensionW>("PathRenameExtensionW", 0, 8),
    row<ShlwapiCtx, shlwapi_PathStripToRootW>("PathStripToRootW", 0, 4),
    row<ShlwapiCtx, shlwapi_PathStripToRootA>("PathStripToRootA", 0, 4),
    row<ShlwapiCtx, shlwapi_PathIsUNCA>("PathIsUNCA", 0, 4),
    row<ShlwapiCtx, shlwapi_PathIsUNCW>("PathIsUNCW", 0, 4),
    row<ShlwapiCtx, shlwapi_PathQuoteSpacesA>("PathQuoteSpacesA", 0, 4),
    row<ShlwapiCtx, shlwapi_PathQuoteSpacesW>("PathQuoteSpacesW", 0, 4),
    row<ShlwapiCtx, shlwapi_PathUnquoteSpacesA>("PathUnquoteSpacesA", 0, 4),
    row<ShlwapiCtx, shlwapi_PathUnquoteSpacesW>("PathUnquoteSpacesW", 0, 4),
    row<ShlwapiCtx, shlwapi_SHDeleteKeyW>("SHDeleteKeyW", 0, 8),
    row<ShlwapiCtx, shlwapi_SHDeleteKeyA>("SHDeleteKeyA", 0, 8),
    row<ShlwapiCtx, shlwapi_SHGetValueW>("SHGetValueW", 0, 24),
    row<ShlwapiCtx, shlwapi_SHGetValueA>("SHGetValueA", 0, 24),
    row<ShlwapiCtx, shlwapi_SHSetValueW>("SHSetValueW", 0, 24),
    row<ShlwapiCtx, shlwapi_SHSetValueA>("SHSetValueA", 0, 24),
    row<ShlwapiCtx, shlwapi_SHDeleteValueW>("SHDeleteValueW", 0, 12),
    row<ShlwapiCtx, shlwapi_SHDeleteValueA>("SHDeleteValueA", 0, 12),
    row<ShlwapiCtx, shlwapi_SHDeleteEmptyKeyW>("SHDeleteEmptyKeyW", 0, 8),
    row<ShlwapiCtx, shlwapi_SHDeleteEmptyKeyA>("SHDeleteEmptyKeyA", 0, 8),
    row<ShlwapiCtx, shlwapi_ColorAdjustLuma>("ColorAdjustLuma", 0, 12),
    row<ShlwapiCtx, shlwapi_StrCmpLogicalW>("StrCmpLogicalW", 0, 8),
    row<ShlwapiCtx, shlwapi_SHStrDupW>("SHStrDupW", 0, 8),
    row<ShlwapiCtx, shlwapi_SHRegGetUSValueW>("SHRegGetUSValueW", 0, 32),
    row<ShlwapiCtx, shlwapi_SHCreateStreamOnFileEx_row>("SHCreateStreamOnFileEx", 0, 24),
    row<ShlwapiCtx, shlwapi_SHCreateStreamOnFileA_row>("SHCreateStreamOnFileA", 0, 12),
    row<ShlwapiCtx, shlwapi_SHCreateStreamOnFileW_row>("SHCreateStreamOnFileW", 0, 12),
};

} // namespace

void set_shlwapi_locale_strings(LocaleStringManager* strings) { g_locale_strings.store(strings); }
LocaleStringManager* shlwapi_locale_strings_current() { return g_locale_strings.load(); }

DllExports create_shlwapi_thunks(capsule::Vfs* vfs, ComCoreManager* com,
                                 RegistryThunks* registry, GlobalLocalManager* local_heap) {
    DllExports exports;
    exports.entries.reserve(20);
    auto ctx = std::make_shared<ShlwapiCtx>(ShlwapiCtx{vfs, com, registry});
    append_rows(exports, kShlwapiExports, ctx);

    // StrPBrk, PathFindFileName, PathStripPath, PathGetDriveNumber,
    // PathCompactPathEx and PathRelativePathTo (A and W).
    add_shlwapi_path_extras(exports);
    shlwapi_indirect::add_shlwapi_indirect_string_exports(exports);
    // PathCommonPrefix, PathIsFileSpec, PathIsUNCServerShare and
    // PathUnExpandEnvStrings (A and W).
    add_shlwapi_path_staples(exports);

    // The URL family (UrlCanonicalize ... ParseURL, PathIsURL, HashData,
    // GetAcceptLanguages), A and W.
    add_shlwapi_url_exports(exports, registry, local_heap);

    append_rows(exports, kShlwapiShellExports, std::move(ctx));
    add_shlwapi_file_stream_methods(exports);
    // StrFormatByteSize/KBSize, StrRetToStr/Buf and SHCopyKey (A and W).
    add_shlwapi_format_exports(exports, com, registry);
    return exports;
}

} // namespace vitreo::winapi::shlwapi
