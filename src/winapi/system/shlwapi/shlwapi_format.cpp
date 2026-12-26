/// @file shlwapi_format.cpp
/// @brief StrFormatByteSize{W,A,64A,Ex}, StrFormatKBSize{W,A},
///        StrRetToStr{W,A}, StrRetToBuf{W,A} and SHCopyKey{W,A}.
///
/// Contract sources:
///   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-strformatbytesizew
///   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-strformatbytesizea
///   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-strformatbytesize64a
///   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-strformatbytesizeex
///   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-strformatkbsizew
///   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-strrettostrw
///   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-strrettobufw
///   https://learn.microsoft.com/en-us/windows/win32/api/shlwapi/nf-shlwapi-shcopykeyw
///   STRRET layout: SDK shtypes.h (uType, then the union at offset 8 on x64
///   and 4 on x86; sizeof 272 / 264 -- probe line "STRRET").
/// Everything Learn leaves open was measured on Windows 11 by
/// tools/oracle_probe/shlwapi_format_path_probe.c; the output is
/// tests/oracle_data/shlwapi_format_path_probe{32,64}.expected (FBS / FBS64 /
/// FBSA / FBSEX / FKB / SRS / SRB / SHCK lines and the child=... lines for
/// calls that may fault). x86 and x64 agree except where noted.

#include "winapi/system/shlwapi/shlwapi_format.hpp"

#include "winapi/advapi32/registry/registry.hpp"
#include "winapi/com/ole32/com_core.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/kernel32/locale/locale_string.hpp"
#include "winapi/kernel32/locale/number_format.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"

#include <atomic>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline shlwapi {

LocaleStringManager* shlwapi_locale_strings_current();

namespace {

using Units = std::vector<u16>;

constexpr u32 kSOk = 0;
constexpr u32 kEFail = 0x80004005u;
constexpr u32 kEInvalidArg = 0x80070057u;
constexpr u32 kEOutOfMemory = 0x8007000Eu;
constexpr u32 kHrInsufficientBuffer = 0x8007007Au;  // HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER)
constexpr u32 kErrorInsufficientBuffer = 122;
constexpr u32 kLocaleUserDefault = 0x0400;
constexpr usize kReadLimit = 32768;

void unimplemented_once(std::atomic_flag& flag, const char* what) {
    if (!flag.test_and_set()) std::fprintf(stderr, "[vitreo] UNIMPLEMENTED shlwapi.dll!%s\n", what);
}

/// The user default locale's number format (LOCALE_SDECIMAL, LOCALE_STHOUSAND,
/// LOCALE_SGROUPING, LOCALE_ILZERO): the probe's THREADLOCALE lines show a
/// de-DE thread locale changes nothing, and LOCALE lines record the en-US
/// user values the measured text uses. False without a locale manager.
bool user_number_format(NumberFormatSpec& spec) {
    LocaleStringManager* strings = shlwapi_locale_strings_current();
    return strings != nullptr && strings->number_format_defaults(kLocaleUserDefault, spec);
}

std::u16string ascii16(const std::string& s) { return std::u16string(s.begin(), s.end()); }

// ---------------------------------------------------------------------------
// StrFormatByteSize / StrFormatKBSize text (measured, every FBS* line):
//  * the legacy forms take a signed LONGLONG (StrFormatByteSizeA a DWORD):
//    a value below 1024 -- every negative one included -- is "<n> bytes"
//    with n the low 32 bits as a signed int (0x9fffffffffffffff -> "-1
//    bytes", 0x8000000000000000 -> "0 bytes"); StrFormatByteSizeEx takes a
//    ULONGLONG and goes up to "16.0 EB";
//  * otherwise the unit is the smallest of KB..EB (1024^k) with value below
//    1000 * 1024^k (1023999 -> "999 KB", 1024000 -> "0.97 MB"), and the
//    shown value is w / 1024 with w = value >> 10*(k-1) (the lower bits are
//    dropped first: 0x1386b19efb1 -> "1.21 TB", not 1.22), with two
//    decimals below 10, one below 100, none from 100;
//  * the legacy forms and SFBS_FLAGS_TRUNCATE_UNDISPLAYED_DECIMAL_DIGITS cut
//    the digits; SFBS_FLAGS_ROUND_TO_NEAREST_DISPLAYED_DIGIT rounds half up,
//    dropping a decimal when the rounding reaches 1000 units of the next
//    digit (9.999 KB -> "10.0 KB") and moving to the next unit at 999.5
//    ("0.98 MB" for 0xf9e00);
//  * the decimal separator and leading zero are the user locale's.
// ---------------------------------------------------------------------------
std::optional<std::u16string> byte_size_text(u64 value, bool legacy_signed, bool round) {
    static constexpr const char* kUnits[] = {"bytes", "KB", "MB", "GB", "TB", "PB", "EB"};
    if (legacy_signed ? static_cast<i64>(value) < 1024 : value < 1024) {
        const i32 low = static_cast<i32>(static_cast<u32>(value));
        return ascii16(std::to_string(legacy_signed ? static_cast<i64>(low) : static_cast<i64>(value)) + " bytes");
    }
    NumberFormatSpec spec;
    if (!user_number_format(spec)) return std::nullopt;
    usize k = 1;
    while (k < 6 && value >= 1000ull * (1ull << (10 * k))) ++k;
    for (;;) {
        const u64 w = value >> (10 * (k - 1));
        u32 digits = w < 10240 ? 2 : w < 102400 ? 1 : 0;
        auto scaled = [&](u32 d) {
            u64 p = 1;
            for (u32 i = 0; i < d; ++i) p *= 10;
            return round ? (w * p + 512) / 1024 : (w * p) / 1024;
        };
        u64 n = scaled(digits);
        if (n >= 1000 && digits > 0) n = scaled(--digits);
        if (n >= 1000 && digits == 0 && round && k < 6) { ++k; continue; }
        std::string number = std::to_string(n);
        if (digits > 0) {
            while (number.size() <= digits) number.insert(number.begin(), '0');
            number.insert(number.end() - digits, '.');
        }
        spec.num_digits = digits;
        std::u16string out;
        if (!format_number_string(ascii16(number), spec, out)) return std::nullopt;
        return out + ascii16(std::string(" ") + kUnits[k]);
    }
}

/// StrFormatKBSize's text (FKB lines): (LONGLONG)(value + 1023) / 1024 with
/// the sum wrapping and the quotient truncated toward zero, formatted as a
/// number with no decimals, the user locale's thousands grouping and
/// negative numbers in parentheses (0x7fffffffffffffff -> "(9,007,199,
/// 254,740,991) KB"), then " KB".
std::optional<std::u16string> kb_size_text(u64 value) {
    NumberFormatSpec spec;
    if (!user_number_format(spec)) return std::nullopt;
    const i64 kb = static_cast<i64>(value + 1023u) / 1024;
    spec.num_digits = 0;
    spec.negative_order = 0;
    std::u16string out;
    if (!format_number_string(ascii16(std::to_string(kb)), spec, out)) return std::nullopt;
    return out + u" KB";
}

bool write_units(Marshaler& m, GuestAddr at, const Units& s, bool wide) {
    for (usize i = 0; i < s.size(); ++i) {
        const bool ok = wide ? m.write_u16(at + i * 2, s[i]).is_ok() : m.write_u8(at + i, static_cast<u8>(s[i])).is_ok();
        if (!ok) return false;
    }
    return true;
}

Units to_ansi(const std::u16string& text) {
    std::vector<u8> bytes(text.size() * 4 + 1);
    const auto r = codepage::wide_to_multi_byte(codepage::kCpAcp, 0, reinterpret_cast<const u16*>(text.data()),
                                                text.size(), bytes.data(), bytes.size(), nullptr, false);
    return Units(bytes.begin(), bytes.begin() + (r.ok() ? r.count : 0));
}

/// The legacy forms' output (FBS / FBS64 / FBSA / FKB short-buffer lines):
/// NULL buffer -> NULL; cchBuf 0 -> nothing written; otherwise the text cut
/// to cchBuf - 1 units and terminated. The ANSI forms set the last error to
/// ERROR_INSUFFICIENT_BUFFER when they cut; the Unicode forms never touch it.
void legacy_out(Marshaler& m, GuestAddr buf, u32 cch, const std::optional<std::u16string>& text, bool wide) {
    if (buf == 0) { m.set_return(0); return; }
    if (!text) {
        static std::atomic_flag reported = ATOMIC_FLAG_INIT;
        unimplemented_once(reported, "StrFormat*: no user locale in this process");
        m.set_return(0);
        return;
    }
    if (cch == 0) { m.set_return(buf); return; }
    Units s = wide ? Units(text->begin(), text->end()) : to_ansi(*text);
    if (s.size() + 1 > cch) {
        s.resize(cch - 1);
        if (!wide) set_last_error(kErrorInsufficientBuffer);
    }
    s.push_back(0);
    (void)write_units(m, buf, s, wide);
    m.set_return(buf);
}

/// Reads a LONGLONG argument that starts at argument slot @p index; returns
/// the slot after it (x86 passes it in two stack slots, low dword first).
u64 arg_u64(Marshaler& m, usize index, usize& next) {
    if (m.cpu_is_64bit()) { next = index + 1; return m.arg(index); }
    next = index + 2;
    return static_cast<u64>(m.arg32(index)) | (static_cast<u64>(m.arg32(index + 1)) << 32);
}

template <bool Wide, bool Signed64>
void shlwapi_StrFormatByteSize(Marshaler& m) {
    usize next = 0;
    const u64 value = Signed64 ? arg_u64(m, 0, next) : (next = 1, static_cast<u64>(m.arg32(0)));
    const GuestAddr buf = m.arg_ptr(next);
    const u32 cch = m.arg32(next + 1);
    legacy_out(m, buf, cch, buf != 0 ? byte_size_text(value, true, false) : std::nullopt, Wide);
}

template <bool Wide>
void shlwapi_StrFormatKBSize(Marshaler& m) {
    usize next = 0;
    const u64 value = arg_u64(m, 0, next);
    const GuestAddr buf = m.arg_ptr(next);
    const u32 cch = m.arg32(next + 1);
    legacy_out(m, buf, cch, buf != 0 ? kb_size_text(value) : std::nullopt, Wide);
}

/// HRESULT StrFormatByteSizeEx(ULONGLONG ull, SFBS_FLAGS flags, PWSTR pszBuf,
/// UINT cchBuf) (FBSEX lines): flags other than exactly
/// SFBS_FLAGS_ROUND_TO_NEAREST_DISPLAYED_DIGIT (1) or
/// SFBS_FLAGS_TRUNCATE_UNDISPLAYED_DECIMAL_DIGITS (2), and cchBuf 0, store
/// a NUL in pszBuf[0] and return E_INVALIDARG; a text that does not fit is
/// written cut and terminated, then pszBuf[0] is set to NUL and
/// HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) returned. A NULL pszBuf
/// faults (child fbsex_null_*: 0xC0000005). The last error is untouched.
void shlwapi_StrFormatByteSizeEx(Marshaler& m) {
    usize next = 0;
    const u64 value = arg_u64(m, 0, next);
    const u32 flags = m.arg32(next);
    const GuestAddr buf = m.arg_ptr(next + 1);
    const u32 cch = m.arg32(next + 2);
    if (buf == 0) {
        (void)m.raise_access_violation(true, 0);
        m.set_return(kEInvalidArg);
        return;
    }
    if ((flags != 1 && flags != 2) || cch == 0) {
        (void)m.write_u16(buf, 0);
        m.set_return(kEInvalidArg);
        return;
    }
    const auto text = byte_size_text(value, false, flags == 1);
    if (!text) {
        static std::atomic_flag reported = ATOMIC_FLAG_INIT;
        unimplemented_once(reported, "StrFormatByteSizeEx: no user locale in this process");
        (void)m.write_u16(buf, 0);
        m.set_return(kEFail);
        return;
    }
    Units s(text->begin(), text->end());
    const bool cut = s.size() + 1 > cch;
    if (cut) s.resize(cch - 1);
    s.push_back(0);
    (void)write_units(m, buf, s, true);
    if (cut) (void)m.write_u16(buf, 0);
    m.set_return(cut ? kHrInsufficientBuffer : kSOk);
}

// ---------------------------------------------------------------------------
// StrRetToStr / StrRetToBuf (SRS / SRB lines and the SR child lines).
//  * STRRET_WSTR (0): StrRetToStrW hands pOleStr itself back in *ppsz and
//    stores NULL in pOleStr (no allocation, no free); StrRetToStrA returns
//    a new ANSI copy (CoTaskMemAlloc of length + 2 bytes; unmappable
//    characters become '?'), frees pOleStr and stores NULL there.
//    StrRetToBuf{W,A} copy into the buffer, free pOleStr in every case and
//    leave the STRRET as an empty STRRET_CSTR (uType 2, cStr[0] = 0).
//    A NULL pOleStr: E_FAIL (StrRetToStrW: *ppsz NULL); StrRetToStrA alone
//    answers S_OK with a new empty string.
//  * STRRET_CSTR (2) reads cStr up to its terminator (past the 260 bytes
//    when there is none: probe cstr_full), STRRET_OFFSET (1) the ANSI text
//    at pidl + uOffset. StrRetToStrW allocates (length + 2) WCHARs,
//    StrRetToStrA length + 1 bytes. A NULL pidl: StrRetToStr E_INVALIDARG
//    with *ppsz untouched, StrRetToBuf E_FAIL with pszBuf[0] = 0.
//  * Any other uType: E_FAIL; StrRetToStr stores NULL, StrRetToBuf stores
//    pszBuf[0] = 0 when cchBuf > 0.
//  * Copies into a buffer of the same character width (W from WSTR, A from
//    CSTR/OFFSET) are StringCchCopy's: cchBuf 0 is E_INVALIDARG (nothing
//    written), a cut copy is written then pszBuf[0] = 0 and
//    HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) returned. Converting
//    copies (W from CSTR/OFFSET, A from WSTR) are S_OK even when cut: the
//    text is cut to cchBuf - 1 units, terminated, and the last error set to
//    ERROR_INSUFFICIENT_BUFFER; cchBuf 0 or a NULL buffer writes nothing.
//  * NULL pstr, NULL ppsz, and StrRetToBufA's NULL pszBuf with cchBuf > 0
//    fault (0xC0000005); StrRetToBufA's NULL pszBuf with cchBuf 0 is
//    E_INVALIDARG.
// ---------------------------------------------------------------------------
constexpr u32 kStrretWstr = 0, kStrretOffset = 1, kStrretCstr = 2;

struct StrRet {
    u32 type = 0;
    GuestAddr union_at = 0;
};

StrRet read_strret(Marshaler& m, GuestAddr pstr) {
    StrRet r;
    r.type = m.read_u32(pstr).value_or(0);
    r.union_at = pstr + (m.cpu_is_64bit() ? 8u : 4u);
    return r;
}

Units read_units(Marshaler& m, GuestAddr at, bool wide) {
    Units s;
    for (usize i = 0; i < kReadLimit; ++i) {
        const u16 c = wide ? m.read_u16(at + i * 2).value_or(0) : m.read_u8(at + i).value_or(0);
        if (c == 0) break;
        s.push_back(c);
    }
    return s;
}

Units ansi_to_wide(const Units& bytes) {
    std::vector<u8> b(bytes.begin(), bytes.end());
    Units out(b.size() + 1);
    const auto r = codepage::multi_byte_to_wide(codepage::kCpAcp, 0, b.data(), b.size(), out.data(), out.size());
    out.resize(r.ok() ? r.count : 0);
    return out;
}

Units wide_to_ansi(const Units& units) {
    return to_ansi(std::u16string(units.begin(), units.end()));
}

struct FormatCtx {
    ComCoreManager* com;
    RegistryThunks* registry;
};

/// The STRRET's text: the WSTR units, or the CSTR/OFFSET bytes. nullopt with
/// @p hr set when there is none.
struct StrRetText {
    bool wide = false;
    Units units;
    GuestAddr ole = 0;
};

GuestAddr task_alloc(FormatCtx& c, u64 size) {
    return c.com != nullptr ? c.com->co_task_mem_alloc_guest(size) : 0;
}

void task_free(FormatCtx& c, GuestAddr p) {
    if (c.com != nullptr && p != 0) c.com->co_task_mem_free_guest(p);
}

template <bool Wide>
void shlwapi_StrRetToStr(Marshaler& m, FormatCtx& c) {
    const GuestAddr pstr = m.arg_ptr(0), pidl = m.arg_ptr(1), ppsz = m.arg_ptr(2);
    if (pstr == 0) { (void)m.raise_access_violation(false, 0); m.set_return(kEFail); return; }
    if (ppsz == 0) { (void)m.raise_access_violation(true, 0); m.set_return(kEFail); return; }
    const StrRet sr = read_strret(m, pstr);
    auto give = [&](const Units& s, usize extra_units) {
        const usize unit = Wide ? 2 : 1;
        const GuestAddr p = task_alloc(c, (s.size() + extra_units) * unit);
        if (p == 0) { (void)m.write_ptr(ppsz, 0); m.set_return(kEOutOfMemory); return false; }
        Units z = s;
        z.push_back(0);
        (void)write_units(m, p, z, Wide);
        (void)m.write_ptr(ppsz, p);
        m.set_return(kSOk);
        return true;
    };
    if (sr.type == kStrretWstr) {
        const GuestAddr ole = static_cast<GuestAddr>(m.read_ptr(sr.union_at).value_or(0));
        if (Wide) {
            (void)m.write_ptr(ppsz, ole);
            if (ole == 0) { m.set_return(kEFail); return; }
            (void)m.write_ptr(sr.union_at, 0);
            m.set_return(kSOk);
            return;
        }
        const Units text = ole != 0 ? wide_to_ansi(read_units(m, ole, true)) : Units{};
        if (!give(text, 2)) return;
        task_free(c, ole);
        (void)m.write_ptr(sr.union_at, 0);
        return;
    }
    if (sr.type == kStrretCstr || sr.type == kStrretOffset) {
        if (sr.type == kStrretOffset && pidl == 0) { m.set_return(kEInvalidArg); return; }
        const GuestAddr at = sr.type == kStrretCstr ? sr.union_at : pidl + m.read_u32(sr.union_at).value_or(0);
        const Units bytes = read_units(m, at, false);
        if (Wide) (void)give(ansi_to_wide(bytes), 2);
        else (void)give(bytes, 1);
        return;
    }
    (void)m.write_ptr(ppsz, 0);
    m.set_return(kEFail);
}

template <bool Wide>
void shlwapi_StrRetToBuf(Marshaler& m, FormatCtx& c) {
    const GuestAddr pstr = m.arg_ptr(0), pidl = m.arg_ptr(1), buf = m.arg_ptr(2);
    const u32 cch = m.arg32(3);
    if (pstr == 0) { (void)m.raise_access_violation(false, 0); m.set_return(kEFail); return; }
    const StrRet sr = read_strret(m, pstr);
    auto clear_first = [&] {
        if (buf != 0 && cch > 0) (void)(Wide ? m.write_u16(buf, 0) : m.write_u8(buf, 0));
    };
    // A copy between equal widths (StringCchCopy).
    auto copy_same = [&](Units s) -> u32 {
        if (buf == 0 && !Wide && cch > 0) { (void)m.raise_access_violation(true, 0); return kEInvalidArg; }
        if (buf == 0 || cch == 0) return kEInvalidArg;
        const bool cut = s.size() + 1 > cch;
        if (cut) s.resize(cch - 1);
        s.push_back(0);
        (void)write_units(m, buf, s, Wide);
        if (cut) { clear_first(); return kHrInsufficientBuffer; }
        return kSOk;
    };
    // A converting copy (MultiByteToWideChar / WideCharToMultiByte).
    auto copy_convert = [&](Units s) -> u32 {
        if (buf == 0 || cch == 0) return kSOk;
        if (s.size() + 1 > cch) {
            s.resize(cch - 1);
            set_last_error(kErrorInsufficientBuffer);
        }
        s.push_back(0);
        (void)write_units(m, buf, s, Wide);
        return kSOk;
    };
    if (sr.type == kStrretWstr) {
        const GuestAddr ole = static_cast<GuestAddr>(m.read_ptr(sr.union_at).value_or(0));
        if (ole == 0) { clear_first(); m.set_return(kEFail); return; }
        const Units text = read_units(m, ole, true);
        const u32 hr = Wide ? copy_same(text) : copy_convert(wide_to_ansi(text));
        task_free(c, ole);
        (void)m.write_u32(pstr, kStrretCstr);
        (void)m.write_u8(sr.union_at, 0);
        m.set_return(hr);
        return;
    }
    if (sr.type == kStrretCstr || sr.type == kStrretOffset) {
        if (sr.type == kStrretOffset && pidl == 0) { clear_first(); m.set_return(kEFail); return; }
        const GuestAddr at = sr.type == kStrretCstr ? sr.union_at : pidl + m.read_u32(sr.union_at).value_or(0);
        const Units bytes = read_units(m, at, false);
        m.set_return(Wide ? copy_convert(ansi_to_wide(bytes)) : copy_same(bytes));
        return;
    }
    clear_first();
    m.set_return(kEFail);
}

// ---------------------------------------------------------------------------
// LSTATUS SHCopyKey{W,A}(HKEY hkeySrc, LPCTSTR pszSrcSubKey, HKEY hkeyDest,
// DWORD fReserved) (SHCK lines): copies the values and subkeys of
// hkeySrc\pszSrcSubKey (NULL or "": hkeySrc itself) into hkeyDest itself,
// recursively; existing destination values of the same name are
// overwritten in place and others kept, existing subkeys merged. Value
// types and bytes are copied as stored (REG_EXPAND_SZ unexpanded, unknown
// types raw). fReserved is ignored. A missing subkey is
// ERROR_FILE_NOT_FOUND, an invalid or NULL source or destination
// ERROR_INVALID_HANDLE. Each key's subkeys are copied before its values and
// the first failure ends the copy (a source opened without
// KEY_ENUMERATE_SUB_KEYS copies nothing; a read-only destination still gets
// its subkeys, then fails ERROR_ACCESS_DENIED on the first value). The last
// error is untouched.
// ---------------------------------------------------------------------------
constexpr u32 kErrorSuccess = 0, kErrorInvalidHandle = 6, kErrorNoMoreItems = 259;
constexpr u32 kKeyRead = 0x20019u;

u32 copy_tree(RegistryThunks& reg, u64 src, u64 dst, int depth) {
    if (depth > 512) return 1010;  // ERROR_BADKEY: a cycle the registry should not allow
    for (u32 i = 0;; ++i) {
        std::wstring name;
        const u32 en = reg.reg_enum_key_ex_w(src, i, name);
        if (en == kErrorNoMoreItems) break;
        if (en != kErrorSuccess) return en;
        u64 child_src = 0, child_dst = 0;
        u32 err = reg.reg_open_key_ex_w(src, name, 0, kKeyRead, &child_src);
        if (err != kErrorSuccess) return err;
        err = reg.reg_create_key_ex_w(dst, name, &child_dst, nullptr);
        if (err == kErrorSuccess) {
            err = copy_tree(reg, child_src, child_dst, depth + 1);
            (void)reg.reg_close_key(child_dst);
        }
        (void)reg.reg_close_key(child_src);
        if (err != kErrorSuccess) return err;
    }
    for (u32 i = 0;; ++i) {
        std::wstring name;
        capsule::RegValue value;
        const u32 en = reg.reg_enum_value_entry(src, i, name, value);
        if (en == kErrorNoMoreItems) break;
        if (en != kErrorSuccess) return en;
        u32 type = 0, size = 0;
        u32 err = reg.reg_query_value_ex_w(src, name, &type, nullptr, &size);
        if (err != kErrorSuccess) return err;
        std::vector<u8> data(size);
        err = reg.reg_query_value_ex_w(src, name, &type, data.empty() ? nullptr : data.data(), &size);
        if (err != kErrorSuccess) return err;
        err = reg.reg_set_value_ex_w(dst, name, type, data.empty() ? nullptr : data.data(), size);
        if (err != kErrorSuccess) return err;
    }
    return kErrorSuccess;
}

template <bool Wide>
void shlwapi_SHCopyKey(Marshaler& m, FormatCtx& c) {
    const u64 src = m.arg(0);
    const GuestAddr sub_ptr = m.arg_ptr(1);
    const u64 dst = m.arg(2);
    if (c.registry == nullptr) { m.set_return(kErrorInvalidHandle); return; }
    RegistryThunks& reg = *c.registry;
    if (!reg.is_valid_key(src)) { m.set_return(kErrorInvalidHandle); return; }
    std::wstring sub;
    if (sub_ptr != 0) {
        const Units s = Wide ? read_units(m, sub_ptr, true) : ansi_to_wide(read_units(m, sub_ptr, false));
        for (u16 u : s) sub.push_back(static_cast<wchar_t>(u));
    }
    u64 from = src;
    bool opened = false;
    if (!sub.empty()) {
        const u32 err = reg.reg_open_key_ex_w(src, sub, 0, kKeyRead, &from);
        if (err != kErrorSuccess) { m.set_return(err); return; }
        opened = true;
    }
    const u32 err = reg.is_valid_key(dst) ? copy_tree(reg, from, dst, 0) : kErrorInvalidHandle;
    if (opened) (void)reg.reg_close_key(from);
    m.set_return(err);
}

constexpr ExportRow<FormatCtx> kShlwapiFormatExports[] = {
    // Decorations from the SDK's x86 shlwapi.lib (_StrFormatByteSizeW@16 ...).
    row<FormatCtx, shlwapi_StrFormatByteSize<true, true>>("StrFormatByteSizeW", 0, 16),
    row<FormatCtx, shlwapi_StrFormatByteSize<false, true>>("StrFormatByteSize64A", 0, 16),
    row<FormatCtx, shlwapi_StrFormatByteSize<false, false>>("StrFormatByteSizeA", 0, 12),
    row<FormatCtx, shlwapi_StrFormatByteSizeEx>("StrFormatByteSizeEx", 0, 20),
    row<FormatCtx, shlwapi_StrFormatKBSize<true>>("StrFormatKBSizeW", 0, 16),
    row<FormatCtx, shlwapi_StrFormatKBSize<false>>("StrFormatKBSizeA", 0, 16),
    row<FormatCtx, shlwapi_StrRetToStr<true>>("StrRetToStrW", 0, 12),
    row<FormatCtx, shlwapi_StrRetToStr<false>>("StrRetToStrA", 0, 12),
    row<FormatCtx, shlwapi_StrRetToBuf<true>>("StrRetToBufW", 0, 16),
    row<FormatCtx, shlwapi_StrRetToBuf<false>>("StrRetToBufA", 0, 16),
    row<FormatCtx, shlwapi_SHCopyKey<true>>("SHCopyKeyW", 0, 16),
    row<FormatCtx, shlwapi_SHCopyKey<false>>("SHCopyKeyA", 0, 16),
};

} // namespace

void add_shlwapi_format_exports(DllExports& exports, ComCoreManager* com, RegistryThunks* registry) {
    append_rows(exports, kShlwapiFormatExports, std::make_shared<FormatCtx>(FormatCtx{com, registry}));
}

} // namespace vitreo::winapi::shlwapi
