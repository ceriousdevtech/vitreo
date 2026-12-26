// SPDX-License-Identifier: LGPL-2.1-only

/// @file locale_string_registration.cpp
/// @brief Export table for kernel32's locale and string-comparison surface.
///
/// The export implementations and kLocaleStringExports, the table that maps
/// each export name to one of them and records its stdcall byte count.
///
/// Split out of locale_string.cpp, which was 1,824 lines and two-thirds this
/// table.
///
/// The export inventory this produces is verified byte-for-byte by
/// tools/architecture/check_export_inventory.sh.
///
/// VITREO_LARGE_FILE_OK: declarative ABI table -- one entry per export, each
/// naming a handler and its stdcall byte count. Plan section 4.1 exempts these
/// because length here tracks how many locale exports kernel32 implements, not
/// how much logic one file carries.

#include "winapi/kernel32/locale/locale_string.hpp"
#include "winapi/kernel32/locale/locale_string_internal.hpp"
#include "winapi/kernel32/locale/lcmap.hpp"
#include "winapi/kernel32/locale/nls_locale_db.hpp"
#include "winapi/kernel32/locale/nls_api_internal.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/sync/srw_word.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/system/ntdll/ntdll_internal.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/guest_text.hpp"
#include "core/memory/guest_memory.hpp"
#include "vitreo/case_fold.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace vitreo::winapi::inline kernel32 {

namespace {

// ---------------------------------------------------------------------------
// GetNumberFormatW / GetNumberFormatA
// ---------------------------------------------------------------------------
//
// int GetNumberFormat{W,A}(LCID Locale, DWORD dwFlags, LPCTSTR lpValue,
//                          const NUMBERFMT* lpFormat, LPTSTR lpNumberStr,
//                          int cchNumber)
// https://learn.microsoft.com/windows/win32/api/winnls/nf-winnls-getnumberformata
// Measured: tools/oracle_probe/getnumberformat_probe{32,64}.expected.
// The A form is the W form around CP_ACP: lpValue and the NUMBERFMTA
// separators are converted to UTF-16 first, the result back to CP_ACP after,
// and cchNumber / the return value count bytes of that conversion
// (gnfa-a-locale-fr-FR-size-query: 14).

constexpr u32 kLocaleNoUserOverride = 0x80000000u;
constexpr u32 kLocaleUseCpAcp = 0x40000000u;
/// lpValue is read to its NUL however long it is (Windows formats the whole
/// number); only unreadable memory ends it.
constexpr usize kWholeString = ~usize{0};

/// A NUL-terminated guest string as UTF-16 units: wide, or CP_ACP bytes
/// converted. Nullopt when unreadable, or when no NUL comes within @p limit
/// units (a separator longer than that is invalid anyway).
std::optional<std::u16string> read_tstring(Marshaler& m, GuestAddr p, bool wide, usize limit) {
    std::u16string out;
    if (wide)
        return guest_text::read_u16z(m.memory(), p, limit - 1, guest_text::OnFault::Fail, guest_text::OnCap::Fail);
    std::vector<u8> bytes;
    for (usize i = 0;; ++i) {
        if (i == limit) return std::nullopt;
        auto b = m.memory().read_u8(p + i);
        if (b.is_err()) return std::nullopt;
        if (b.value() == 0) break;
        bytes.push_back(static_cast<u8>(b.value()));
    }
    if (bytes.empty()) return out;
    std::vector<u16> units(bytes.size() * 2 + 2);
    const auto r = codepage::multi_byte_to_wide(codepage::kCpAcp, 0, bytes.data(), bytes.size(),
                                                units.data(), units.size());
    if (!r.ok()) return std::nullopt;
    out.assign(units.begin(), units.begin() + r.count);
    return out;
}

/// NUMBERFMT{W,A}: three UINTs, two string pointers, a UINT. x86: the
/// pointers at +12 / +16, NegativeOrder at +20; x64: +16 / +24, +32.
bool read_number_format(Marshaler& m, GuestAddr p, bool wide, NumberFormatSpec& out) {
    const bool x64 = m.cpu_is_64bit();
    auto nd = m.memory().read_u32(p);
    auto lz = m.memory().read_u32(p + 4);
    auto gr = m.memory().read_u32(p + 8);
    auto dec = m.read_ptr(p + (x64 ? 16 : 12));
    auto th = m.read_ptr(p + (x64 ? 24 : 16));
    auto no = m.memory().read_u32(p + (x64 ? 32 : 20));
    if (nd.is_err() || lz.is_err() || gr.is_err() || dec.is_err() || th.is_err() || no.is_err()) return false;
    if (dec.value() == 0 || th.value() == 0) return false;   // gnfw-fmt-null-decimal / -null-thousand
    // A separator longer than three characters is invalid, so a few more
    // units than that are enough to decide.
    auto d = read_tstring(m, static_cast<GuestAddr>(dec.value()), wide, 16);
    auto t = read_tstring(m, static_cast<GuestAddr>(th.value()), wide, 16);
    if (!d || !t) return false;
    out.num_digits = nd.value();
    out.leading_zero = lz.value();
    out.grouping = gr.value();
    out.decimal = *d;
    out.thousand = *t;
    out.negative_order = no.value();
    return true;
}

void fail_number_format(Marshaler& m, u32 error) {
    set_last_error(error);
    m.set_return(0);
}

/// dwFlags of every GetNumberFormat form: with lpFormat only LOCALE_USE_CP_ACP
/// (gnfw-fmt-flags-nouseroverride, -fmt-flags-1: ERROR_INVALID_FLAGS;
/// gnfex-fmt-flags-use-cp-acp, gnfex-crosscheck-w-fmt-flags-use-cp-acp,
/// gnfa-a-fmt-flags-use-cp-acp: accepted), without it LOCALE_NOUSEROVERRIDE and LOCALE_USE_CP_ACP
/// (gnfw-flags-use-cp-acp, gnfex-flags-use-cp-acp-nouseroverride; gnfw-flags-1,
/// gnfex-flags-0x20000000: ERROR_INVALID_FLAGS).
bool number_format_flags_valid(u32 flags, bool has_format) {
    const u32 allowed = has_format ? kLocaleUseCpAcp : (kLocaleNoUserOverride | kLocaleUseCpAcp);
    return (flags & ~allowed) == 0;
}

/// The checks and formatting every GetNumberFormat form shares once its
/// locale and flags are accepted: @p spec holds the locale's defaults, which
/// a NUMBERFMT at lpFormat replaces. Arguments 2-5 are lpValue, lpFormat,
/// lpNumberStr and cchNumber in each form.
void format_number_to_guest(Marshaler& m, bool wide, NumberFormatSpec spec) {
    const GuestAddr value_p = m.arg_ptr(2);
    const GuestAddr format_p = m.arg_ptr(3);
    const GuestAddr buf = m.arg_ptr(4);
    const i32 cch = static_cast<i32>(m.arg32(5));
    auto fail = [&m](u32 error) { fail_number_format(m, error); };
    if (value_p == 0 || cch < 0 || (buf == 0 && cch > 0)) {   // -null-value, -negative-cch, -null-buffer-cch5
        fail(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    if (format_p != 0 && (!read_number_format(m, format_p, wide, spec) || !number_format_spec_valid(spec))) {
        fail(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    auto value = read_tstring(m, value_p, wide, kWholeString);
    std::u16string formatted;
    if (!value || !format_number_string(*value, spec, formatted)) {
        fail(error_codes::ERROR_INVALID_PARAMETER);       // gnfw-us-null-fmt value="abc", -size-query-bad-value
        return;
    }

    if (wide) {
        const i32 need = static_cast<i32>(formatted.size()) + 1;
        if (cch == 0) {                                      // gnfw-size-query
            m.set_return(static_cast<u32>(need));
            return;
        }
        if (cch < need) {                                    // gnfw-short-buffer-13: nothing written
            fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
            return;
        }
        for (usize i = 0; i <= formatted.size(); ++i) {
            const u16 unit = i < formatted.size() ? static_cast<u16>(formatted[i]) : 0;
            (void)m.memory().write_u16(buf + i * 2, unit);
        }
        m.set_return(static_cast<u32>(need));
        return;
    }

    std::vector<u16> units(formatted.begin(), formatted.end());
    units.push_back(0);
    const auto query = codepage::wide_to_multi_byte(codepage::kCpAcp, 0, units.data(), units.size(),
                                                    nullptr, 0, nullptr, false);
    if (!query.ok()) {
        fail(query.error);
        return;
    }
    const i32 need = static_cast<i32>(query.count);
    if (cch == 0) {                                          // gnfa-a-size-query
        m.set_return(static_cast<u32>(need));
        return;
    }
    std::vector<u8> bytes(query.count);
    const auto conv = codepage::wide_to_multi_byte(codepage::kCpAcp, 0, units.data(), units.size(),
                                                   bytes.data(), bytes.size(), nullptr, false);
    if (!conv.ok()) {
        fail(conv.error);
        return;
    }
    // gnfa-a-short-buffer-13: the first cchNumber bytes are written, without
    // a NUL, and the call fails.
    const usize n = cch < need ? static_cast<usize>(cch) : static_cast<usize>(need);
    (void)m.memory().write_bytes(buf, reinterpret_cast<const Byte*>(bytes.data()), n);
    if (cch < need) {
        fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
        return;
    }
    m.set_return(static_cast<u32>(need));
}

void get_number_format(LocaleStringManager& /*mgr*/, Marshaler& m, bool wide) {
    const u32 locale = m.arg32(0);
    const u32 flags = m.arg32(1);
    // Flags first (gnfw-flags-1-bad-value: ERROR_INVALID_FLAGS), then the
    // locale (gnfw-locale-bad-0x1234: ERROR_INVALID_PARAMETER).
    if (!number_format_flags_valid(flags, m.arg_ptr(3) != 0)) {
        fail_number_format(m, error_codes::ERROR_INVALID_FLAGS);
        return;
    }
    const auto loc = nls_resolve_lcid(locale);
    if (!loc) {
        fail_number_format(m, error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    NumberFormatSpec spec;
    nls_number_format_defaults(*loc, nls_use_overrides(*loc, flags), spec);
    format_number_to_guest(m, wide, std::move(spec));
}

// ---------------------------------------------------------------------------
// GetNumberFormatEx
// ---------------------------------------------------------------------------
//
// int GetNumberFormatEx(LPCWSTR lpLocaleName, DWORD dwFlags, LPCWSTR lpValue,
//                       const NUMBERFMTW* lpFormat, LPWSTR lpNumberStr,
//                       int cchNumber)
// https://learn.microsoft.com/windows/win32/api/winnls/nf-winnls-getnumberformatex
// winnls.h: six parameters (no lpReserved), stdcall_bytes 24 on x86; on x64
// lpLocaleName/dwFlags/lpValue/lpFormat in RCX/RDX/R8/R9, lpNumberStr and
// cchNumber on the stack. It is the W form keyed by name: the same value
// grammar, NUMBERFMTW checks, size query and buffer rules (gnfex-* in
// tools/oracle_probe/getnumberformat_probe{32,64}.expected, identical for both
// bitnesses). Unlike the W form the name is checked before the flags
// (gnfex-invalid-name-flags-1: ERROR_INVALID_PARAMETER) and before every other
// argument (-invalid-name-size-query, -short-buffer, -fmt).

void get_number_format_ex(LocaleStringManager& /*mgr*/, Marshaler& m) {
    const u32 flags = m.arg32(1);
    // The name is checked before the flags (gnfex-invalid-name-flags-1) and
    // before every other argument; NULL is the user default (gnfex-name-null).
    const auto loc = nls_read_locale_name(m, m.arg_ptr(0));
    if (!loc) {                                                       // gnfex-name-not-a-locale
        fail_number_format(m, error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    if (!number_format_flags_valid(flags, m.arg_ptr(3) != 0)) {     // gnfex-flags-1, -fmt-flags-nouseroverride
        fail_number_format(m, error_codes::ERROR_INVALID_FLAGS);
        return;
    }
    NumberFormatSpec spec;
    nls_number_format_defaults(*loc, nls_use_overrides(*loc, flags), spec);
    format_number_to_guest(m, /*wide=*/true, std::move(spec));
}

}  // namespace

// ---------------------------------------------------------------------------
// Export implementations (the bodies of create_locale_string_thunks' old
// lambdas, in registration order)
// ---------------------------------------------------------------------------

namespace {

// GetConsoleOutputCP (0 args, stdcall_bytes=0)
void kernel32_GetConsoleOutputCP(Marshaler& m, LocaleStringManager& mgr) {
    // process_contract_probe.expected: no console → 0 err=6
    if (!mgr.console_is_attached()) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0u);
        return;
    }
    m.set_return(static_cast<u64>(mgr.get_console_output_cp()));
}

// BOOL SetConsoleOutputCP(UINT wCodePageID)
//
// Windows rejects a code page it cannot install and leaves the current one
// in place; a console app that asked for UTF-8 and got a silent success
// while the console stayed at OEM-US would mis-encode every byte it wrote.
void set_code_page(Marshaler& m, u32& out) {
    const u32 cp = static_cast<u32>(m.arg(0));
    // The code pages Vitreo can actually translate through.
    const bool supported = cp == 437u || cp == 850u || cp == 1252u ||
                           cp == 65000u || cp == 65001u || cp == 1200u ||
                           cp == 1201u;
    if (!supported) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    out = cp;
    m.set_return(1);
}

void kernel32_SetConsoleOutputCP(Marshaler& m, LocaleStringManager& mgr) {
    u32 cp = mgr.get_console_output_cp();
    set_code_page(m, cp);
    mgr.set_console_output_cp(cp);
}

// GetThreadLocale (0 args, stdcall_bytes=0)
void kernel32_GetThreadLocale(Marshaler& m, LocaleStringManager& mgr) {
    m.set_return(static_cast<u64>(mgr.get_thread_locale()));
}

// BOOL SetThreadLocale(LCID Locale) -- 1 arg, stdcall_bytes=4.
// winnls.h: WINBOOL WINAPI. A missing-export stub pops nothing, so the
// LCID (often LOCALE_USER_DEFAULT, 0x0400) is consumed as the return
// address on x86.
void kernel32_SetThreadLocale(Marshaler& m, LocaleStringManager& mgr) {
    const u32 locale = static_cast<u32>(m.arg(0));
    if (!mgr.set_thread_locale(locale)) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    // TEB.CurrentLocale is where the thread locale lives on Windows (x64
    // +0x108, x86 +0xC4; teb_peb_pointer_shape_probe values: 0x409).
    if (const GuestAddr teb = current_teb(m)) {
        (void)m.write_u32(teb + (m.cpu_is_64bit() ? 0x108u : 0xC4u), mgr.get_thread_locale());
    }
    m.set_return(1);
}

// lstrlenW (1 arg, stdcall_bytes=4)
void kernel32_lstrlenW(Marshaler& m, LocaleStringManager& mgr) {
    auto ptr = m.arg_ptr(0);
    auto len = mgr.lstrlen_w(m, ptr);
    m.set_return(static_cast<u64>(len));
}

// CompareStringA / CompareStringW (6 args, stdcall_bytes=24)
void kernel32_CompareStringA(Marshaler& m, LocaleStringManager& mgr) {
    m.set_return(static_cast<u32>(mgr.compare_string_a(m, m.arg32(0), m.arg32(1), m.arg_ptr(2),
        static_cast<i32>(m.arg32(3)), m.arg_ptr(4), static_cast<i32>(m.arg32(5)))));
}

void kernel32_CompareStringW(Marshaler& m, LocaleStringManager& mgr) {
    m.set_return(static_cast<u32>(mgr.compare_string_w(m, m.arg32(0), m.arg32(1), m.arg_ptr(2),
        static_cast<i32>(m.arg32(3)), m.arg_ptr(4), static_cast<i32>(m.arg32(5)))));
}



// GetUserDefaultUILanguage (0 args, stdcall_bytes=0)
void kernel32_GetUserDefaultUILanguage(Marshaler& m, LocaleStringManager& mgr) {
    auto lang = mgr.get_user_default_ui_language();
    VITREO_TRACE( "[locale] GetUserDefaultUILanguage -> 0x%x\n", lang);
    m.set_return(static_cast<u64>(lang));
}




// GetSystemDefaultUILanguage (0 args, stdcall_bytes=0)
void kernel32_GetSystemDefaultUILanguage(Marshaler& m, LocaleStringManager& mgr) {
    m.set_return(static_cast<u64>(mgr.get_system_default_ui_language()));
}




// BOOL EnumSystemLanguageGroupsA/W(LANGUAGEGROUP_ENUMPROC proc,
//                                  DWORD dwFlags, LONG_PTR lParam)
void enum_language_groups(LocaleStringManager& mgr, Marshaler& m, bool wide) {
    const GuestAddr callback = m.arg_ptr(0);
    const u32 flags = static_cast<u32>(m.arg(1));
    const u64 lparam = m.arg(2);
    m.set_return(mgr.enum_system_language_groups(m, wide, callback, flags, lparam));
}

void kernel32_EnumSystemLanguageGroupsA(Marshaler& m, LocaleStringManager& mgr) { enum_language_groups(mgr, m, false); }

void kernel32_EnumSystemLanguageGroupsW(Marshaler& m, LocaleStringManager& mgr) { enum_language_groups(mgr, m, true); }

// BOOL EnumUILanguagesA/W(UILANGUAGE_ENUMPROC proc, DWORD dwFlags,
//                         LONG_PTR lParam) -- stdcall_bytes=12.
void enum_ui_languages(LocaleStringManager& mgr, Marshaler& m, bool wide) {
    const GuestAddr callback = m.arg_ptr(0);
    const u32 flags = static_cast<u32>(m.arg(1));
    const u64 lparam = m.arg(2);
    VITREO_TRACE("[locale] EnumUILanguages%c(callback=0x%llx, flags=0x%x)\n",
                 wide ? 'W' : 'A', static_cast<unsigned long long>(callback),
                 flags);
    m.set_return(mgr.enum_ui_languages(m, wide, callback, flags, lparam));
}

void kernel32_EnumUILanguagesA(Marshaler& m, LocaleStringManager& mgr) { enum_ui_languages(mgr, m, false); }

void kernel32_EnumUILanguagesW(Marshaler& m, LocaleStringManager& mgr) { enum_ui_languages(mgr, m, true); }







// BOOL IsValidLanguageGroup(LGRPID LanguageGroup, DWORD dwFlags) -- 8.
void kernel32_IsValidLanguageGroup(Marshaler& m) {
    m.set_return(LocaleStringManager::is_valid_language_group(m.arg32(0), m.arg32(1)) ? 1u : 0u);
}



// GetACP (0 args, stdcall_bytes=0)
void kernel32_GetACP(Marshaler& m, LocaleStringManager& mgr) {
    m.set_return(static_cast<u64>(mgr.get_acp()));
}

// GetOEMCP (0 args, stdcall_bytes=0)
void kernel32_GetOEMCP(Marshaler& m, LocaleStringManager& mgr) {
    m.set_return(static_cast<u64>(mgr.get_oem_cp()));
}

// FindStringOrdinal (6 args, stdcall_bytes=24)
void kernel32_FindStringOrdinal(Marshaler& m, LocaleStringManager& mgr) {
    auto flags      = static_cast<u32>(m.arg(0));
    auto source_ptr = m.arg_ptr(1);
    auto cch_source = static_cast<i32>(m.arg(2));
    auto value_ptr  = m.arg_ptr(3);
    auto cch_value  = static_cast<i32>(m.arg(4));
    auto ignore_case = static_cast<u32>(m.arg(5));
    auto result = mgr.find_string_ordinal(m, flags, source_ptr, cch_source,
                                           value_ptr, cch_value, ignore_case);
    m.set_return(static_cast<u64>(static_cast<u32>(result)));
}

// CompareStringEx (9 args, stdcall_bytes=36)
void kernel32_CompareStringEx(Marshaler& m, LocaleStringManager&) {
    m.set_return(static_cast<u32>(nls_compare_string_ex(m)));
}

// FindNLSString (7 args, stdcall_bytes=28) / FindNLSStringEx (10 args, 40)
void kernel32_FindNLSString(Marshaler& m) { m.set_return(static_cast<u32>(nls_find_nls_string(m, false))); }
void kernel32_FindNLSStringEx(Marshaler& m) { m.set_return(static_cast<u32>(nls_find_nls_string(m, true))); }

// IsNLSDefinedString (5 args, stdcall_bytes=20)
void kernel32_IsNLSDefinedString(Marshaler& m) { m.set_return(static_cast<u32>(nls_is_nls_defined_string(m))); }

// SleepConditionVariableSRW (4 args, stdcall_bytes=16)
void kernel32_SleepConditionVariableSRW(Marshaler& m, LocaleStringManager& mgr) {
    auto cv    = m.arg_ptr(0);
    auto lock  = m.arg_ptr(1);
    auto ms    = static_cast<u32>(m.arg(2));
    auto flags = static_cast<u32>(m.arg(3));
    {
        srw_word::Word cvw, lw;
        const bool wide = m.cpu_is_64bit();
        if (srw_word::resolve(m.memory(), cv, wide, cvw) &&
            srw_word::resolve(m.memory(), lock, wide, lw)) {
            // CONDITION_VARIABLE_LOCKMODE_SHARED
            const bool shared = (flags & 1u) != 0;
            const u32 tid = ThreadManager::get_current_thread_id_static();
            if (!shared && !srw_word::owned_exclusively_by(lw, tid)) {
                set_last_error(error_codes::ERROR_INVALID_PARAMETER);
                m.set_return(0);
                return;
            }
            const bool woken = srw_word::cv_sleep_srw(
                cvw, lw, shared, ms, tid, nullptr);
            if (!woken) set_last_error(error_codes::ERROR_TIMEOUT);
            m.set_return(woken ? 1u : 0u);
            return;
        }
    }
    auto ok    = mgr.sleep_condition_variable_srw(cv, lock, ms, flags);
    // Lock is reacquired before returning -- update guest SRWLOCK value.
    (void)m.memory().write_u32(lock, 1);
    m.set_return(static_cast<u64>(ok));
}

// AcquireSRWLockExclusive (1 arg, stdcall_bytes=4)
void kernel32_AcquireSRWLockExclusive(Marshaler& m, LocaleStringManager& mgr) {
    auto lock = m.arg_ptr(0);
    {
        srw_word::Word w;
        if (srw_word::resolve(m.memory(), lock, m.cpu_is_64bit(), w)) {
            srw_word::acquire_exclusive(w, ThreadManager::get_current_thread_id_static(), nullptr);
            return;
        }
    }
    mgr.acquire_srw_lock_exclusive(lock);
    // Update guest SRWLOCK value to match real Windows (bit 0 = locked).
    // Without this, guest code that reads the value inline sees 0 (free)
    // and may re-enter AcquireSRWLockExclusive, causing a self-deadlock.
    (void)m.memory().write_u32(lock, 1);
}

// ReleaseSRWLockExclusive (1 arg, stdcall_bytes=4)
void kernel32_ReleaseSRWLockExclusive(Marshaler& m, LocaleStringManager& mgr) {
    auto lock = m.arg_ptr(0);
    {
        srw_word::Word w;
        if (srw_word::resolve(m.memory(), lock, m.cpu_is_64bit(), w)) {
            srw_word::release_exclusive(w, ThreadManager::get_current_thread_id_static());
            return;
        }
    }
    mgr.release_srw_lock_exclusive(lock);
    (void)m.memory().write_u32(lock, 0);
}

// AcquireSRWLockShared (1 arg, stdcall_bytes=4)
// A REAL shared acquisition. Taking this exclusively is semantically sound
// but serialises every reader against every other reader, which is what
// froze the UI for seconds at a time -- see the SrwLock comment in
// sync.hpp.
void kernel32_AcquireSRWLockShared(Marshaler& m, LocaleStringManager& mgr) {
    auto lock = m.arg_ptr(0);
    {
        srw_word::Word w;
        if (srw_word::resolve(m.memory(), lock, m.cpu_is_64bit(), w)) {
            srw_word::acquire_shared(w, ThreadManager::get_current_thread_id_static(), nullptr);
            return;
        }
    }
    mgr.acquire_srw_lock_shared(lock);
    (void)m.memory().write_u32(lock, 1);
}

// ReleaseSRWLockShared (1 arg, stdcall_bytes=4)
void kernel32_ReleaseSRWLockShared(Marshaler& m, LocaleStringManager& mgr) {
    auto lock = m.arg_ptr(0);
    {
        srw_word::Word w;
        if (srw_word::resolve(m.memory(), lock, m.cpu_is_64bit(), w)) {
            (void)srw_word::release_shared(w, ThreadManager::get_current_thread_id_static());
            return;
        }
    }
    // Only clear the guest-visible word when the LAST reader leaves;
    // other readers still hold it.
    if (mgr.release_srw_lock_shared(lock)) {
        (void)m.memory().write_u32(lock, 0);
    }
}

// TryAcquireSRWLockShared (1 arg, stdcall_bytes=4)
void kernel32_TryAcquireSRWLockShared(Marshaler& m, LocaleStringManager& mgr) {
    auto lock = m.arg_ptr(0);
    {
        srw_word::Word w;
        if (srw_word::resolve(m.memory(), lock, m.cpu_is_64bit(), w)) {
            m.set_return(srw_word::try_acquire_shared(w, ThreadManager::get_current_thread_id_static()) ? 1u : 0u);
            return;
        }
    }
    bool ok = mgr.try_acquire_srw_lock_shared(lock);
    if (ok) (void)m.memory().write_u32(lock, 1);
    m.set_return(static_cast<u64>(ok ? 1 : 0));
}

// WakeAllConditionVariable (1 arg, stdcall_bytes=4)
void kernel32_WakeAllConditionVariable(Marshaler& m, LocaleStringManager& mgr) {
    auto cv = m.arg_ptr(0);
    {
        srw_word::Word cvw;
        if (srw_word::resolve(m.memory(), cv, m.cpu_is_64bit(), cvw)) {
            srw_word::cv_wake(cvw, /*all=*/true);
            m.set_return(0);
            return;
        }
    }
    mgr.wake_all_condition_variable(cv);
    // The native API is VOID.  Do not leak the host-call dispatch
    // address that RAX contains on thunk entry back into guest code.
    m.set_return(0);
    VITREO_TRACE("[sync] WakeAllConditionVariable(0x%llx)\n",
                 static_cast<unsigned long long>(cv));
}

// LCMapStringA (6 args, stdcall_bytes=24): the locale's ANSI code page
// (CP_ACP with LOCALE_USE_CP_ACP) converts both strings.
void kernel32_LCMapStringA(Marshaler& m) {
    const u32 flags = m.arg32(1);
    const auto loc = nls_resolve_lcid(m.arg32(0));
    const NlsSort* sort = nls_lcid_sort(m.arg32(0));
    if (!loc || !sort) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    m.set_return(static_cast<u64>(lcmap_ansi(m, *sort, nls_a_code_page(*loc, flags), flags, m.arg_ptr(2),
        static_cast<i32>(m.arg32(3)), m.arg_ptr(4), static_cast<i32>(m.arg32(5)))));
}

// LCMapStringEx (9 args, stdcall_bytes=36). lpReserved is not looked at
// (KEYERR reserved_nonnull); a sort handle needs a NULL locale name.
void kernel32_LCMapStringEx(Marshaler& m) {
    u32 error = 0;
    const NlsSort* sort = nullptr;
    if (!nls_version_ok(m, m.arg_ptr(6), &error) || !(sort = nls_ex_sort(m, m.arg_ptr(0), m.arg(8), &error))) {
        set_last_error(error);
        m.set_return(0);
        return;
    }
    // LOCALE_NAME_SYSTEM_DEFAULT has no sort handle (nls_sort_probe2 SH).
    constexpr u32 LCMAP_SORTHANDLE = 0x20000000;
    if ((m.arg32(1) & LCMAP_SORTHANDLE) && m.arg_ptr(0) != 0) {
        std::u16string name;
        if (const auto n = nls_read_w(m, m.arg_ptr(0), -1)) name = *n;
        for (char16_t& c : name) c = (c >= u'A' && c <= u'Z') ? static_cast<char16_t>(c + 32) : c;
        if (name == u"!x-sys-default-locale") {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
    }
    const i64 r = lcmap_wide(m, *sort, m.arg32(1), m.arg_ptr(2), static_cast<i32>(m.arg32(3)), m.arg_ptr(4),
                             static_cast<i32>(m.arg32(5)));
    m.set_return(static_cast<u64>(r));
}


// GetStringTypeA (5 args, stdcall_bytes=20): character type info
void kernel32_GetStringTypeA(Marshaler& m) {
    // LCID locale, DWORD dwInfoType, LPCSTR lpSrcStr, int cchSrc, LPWORD lpCharType
    (void)m.arg(0); // locale
    u32 info_type = static_cast<u32>(m.arg(1));
    GuestAddr src = m.arg_ptr(2);
    i32 src_len   = static_cast<i32>(m.arg(3));
    GuestAddr out = m.arg_ptr(4);

    (void)info_type; // CT_CTYPE1=1, CT_CTYPE2=2, CT_CTYPE3=4

    if (src == 0 || out == 0) { m.set_return(0u); return; }

    // Read source
    std::vector<u8> src_buf;
    if (src_len == -1) {
        for (u32 i = 0; i < 4096u; ++i) {
            auto r = m.memory().read_u8(src + i);
            if (r.is_err()) break;
            src_buf.push_back(static_cast<u8>(r.value()));
            if (r.value() == 0) break;
        }
        if (!src_buf.empty() && src_buf.back() == 0) src_buf.pop_back();
        src_len = static_cast<i32>(src_buf.size());
    } else if (src_len > 0) {
        src_buf.resize(static_cast<size_t>(src_len));
        (void)m.memory().read_bytes(src, reinterpret_cast<Byte*>(src_buf.data()),
                                    static_cast<usize>(src_len));
    }

    // Write WORD character type for each character (CT_CTYPE1)
    // C1_UPPER=1, C1_LOWER=2, C1_DIGIT=4, C1_SPACE=8, C1_ALPHA=0x100
    for (i32 i = 0; i < src_len; ++i) {
        u16 ct = 0;
        u8 ch = src_buf[static_cast<size_t>(i)];
        if (ch >= 'A' && ch <= 'Z') ct = 0x0001 | 0x0100; // C1_UPPER | C1_ALPHA
        else if (ch >= 'a' && ch <= 'z') ct = 0x0002 | 0x0100; // C1_LOWER | C1_ALPHA
        else if (ch >= '0' && ch <= '9') ct = 0x0004; // C1_DIGIT
        else if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') ct = 0x0008; // C1_SPACE
        else if (ch >= 0x20 && ch <= 0x7E) ct = 0x0010; // C1_PUNCT (printable)
        else ct = 0x0020; // C1_CNTRL
        (void)m.memory().write_u16(out + static_cast<u32>(i) * 2, ct);
    }

    m.set_return(1u); // TRUE
}


// ------------------------------------------------------------------
// Phase-1 string/locale extras
// ------------------------------------------------------------------
// Count -1 reads to the NUL; any other negative count is invalid
// (compare_ordinal_edges_probe count_m2, count_min).
std::optional<std::u16string> read_ordinal_operand(Marshaler& m, GuestAddr p, i32 count) {
    if (p == 0 || count < -1) return std::nullopt;
    std::u16string out;
    for (usize i = 0; count < 0 || i < static_cast<usize>(count); ++i) {
        const auto unit = m.read_u16(p + i * 2);
        if (unit.is_err()) return std::nullopt;
        if (count < 0 && unit.value() == 0) break;
        out.push_back(static_cast<char16_t>(unit.value()));
    }
    return out;
}

// CompareStringOrdinal(LPCWCH s1, INT c1, LPCWCH s2, INT c2, BOOL bIgnoreCase)
// 5 args, stdcall_bytes=20
// Returns: CSTR_LESS_THAN=1, CSTR_EQUAL=2, CSTR_GREATER_THAN=3, 0=fail
// Learn: bIgnoreCase folds through the OS uppercase table and 1 is the only
// valid TRUE. A NULL string fails even with a zero count
// (compare_ordinal_edges_probe null1_0, null_both_0); success leaves the
// last error untouched (case_domains_probe bIgnoreCase rows).
void kernel32_CompareStringOrdinal(Marshaler& m) {
    const u32 ignore_case = m.arg32(4);
    const auto a = read_ordinal_operand(m, m.arg_ptr(0), static_cast<i32>(m.arg32(1)));
    const auto b = read_ordinal_operand(m, m.arg_ptr(2), static_cast<i32>(m.arg32(3)));
    if (ignore_case > 1 || !a || !b) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    const int order = ignore_case ? ordinal_icompare(*a, *b) : a->compare(*b);
    m.set_return(order < 0 ? 1u : (order > 0 ? 3u : 2u));
}

// GetStringTypeExA(LCID, DWORD, LPCSTR, int, LPWORD) - delegate to GetStringTypeA
// 5 args, stdcall_bytes=20
void kernel32_GetStringTypeExA(Marshaler& m) {
    (void)m.arg(0); // locale
    u32 info_type = static_cast<u32>(m.arg(1));
    GuestAddr src = m.arg_ptr(2);
    i32 src_len   = static_cast<i32>(m.arg(3));
    GuestAddr out = m.arg_ptr(4);
    (void)info_type;
    if (src == 0 || out == 0) { m.set_return(0u); return; }

    std::vector<u8> buf;
    if (src_len == -1) {
        for (u32 i = 0; i < 4096u; ++i) {
            u8 c = m.read_u8(src + i).value_or(0);
            if (c == 0) break;
            buf.push_back(c);
        }
        src_len = static_cast<i32>(buf.size());
    } else if (src_len > 0) {
        buf.resize(static_cast<usize>(src_len));
        (void)m.memory().read_bytes(src, reinterpret_cast<Byte*>(buf.data()),
                                    static_cast<usize>(src_len));
    }
    for (i32 i = 0; i < src_len; ++i) {
        u16 ct = 0;
        u8 ch = buf[static_cast<usize>(i)];
        if (ch >= 'A' && ch <= 'Z') ct = 0x0001 | 0x0100;
        else if (ch >= 'a' && ch <= 'z') ct = 0x0002 | 0x0100;
        else if (ch >= '0' && ch <= '9') ct = 0x0004;
        else if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') ct = 0x0008;
        else if (ch < 0x20) ct = 0x0020; // C1_CNTRL
        else ct = 0x0010; // C1_PUNCT
        (void)m.write_u16(out + static_cast<u32>(i) * 2, ct);
    }
    m.set_return(1u);
}

// GetStringTypeExW(LCID, DWORD, LPCWSTR, int, LPWORD) - 5 args, stdcall=20
void kernel32_GetStringTypeExW(Marshaler& m) {
    (void)m.arg(0);
    (void)m.arg(1); // info type
    GuestAddr src = m.arg_ptr(2);
    i32 src_len   = static_cast<i32>(m.arg(3));
    GuestAddr out = m.arg_ptr(4);
    if (src == 0 || out == 0) { m.set_return(0u); return; }

    usize n;
    if (src_len < 0) {
        n = 0;
        for (usize i = 0; i < 65536; ++i) {
            if (m.read_u16(src + i * 2).value_or(0) == 0) { n = i; break; }
        }
    } else {
        n = static_cast<usize>(src_len);
    }
    for (usize i = 0; i < n; ++i) {
        u16 ch = m.read_u16(src + i * 2).value_or(0);
        u16 ct = 0;
        if (ch >= 'A' && ch <= 'Z') ct = 0x0001 | 0x0100;
        else if (ch >= 'a' && ch <= 'z') ct = 0x0002 | 0x0100;
        else if (ch >= '0' && ch <= '9') ct = 0x0004;
        else if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') ct = 0x0008;
        else if (ch < 0x20) ct = 0x0020;
        else if (ch < 0x80) ct = 0x0010;
        else ct = 0x0100; // best effort: alpha
        (void)m.write_u16(out + i * 2, ct);
    }
    m.set_return(1u);
}

// GetCPInfoExA/W -- measured tables via codepage::code_page_info.
// CodePageName strings from Windows cpinfoex_name_probe.expected.
bool fill_cpinfoex(Marshaler& m, GuestAddr p, u32 cp, u32 flags,
                   bool wide) {
    if (flags != 0) {
        set_last_error(error_codes::ERROR_INVALID_FLAGS);
        return false;
    }
    if (p == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return false;
    }
    codepage::CpInfo info;
    if (!codepage::code_page_info(cp, info)) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return false;
    }
    (void)m.write_u32(p, info.max_char_size);
    (void)m.write_u8(p + 4, info.default_char[0]);
    (void)m.write_u8(p + 5, info.default_char[1]);
    for (u32 i = 0; i < 12; ++i)
        (void)m.write_u8(p + 6 + i, info.lead_bytes[i]);
    (void)m.write_u16(p + 18, info.unicode_default_char);
    // Windows: CP_ACP writes the resolved ACP (1252 or 65001), not 0.
    (void)m.write_u32(p + 20, info.code_page);
    const char* name = "Codepage";
    switch (info.code_page) {
        // Spacing matches Windows NLS strings exactly (two/three/one spaces).
        case 1252: name = "1252  (ANSI - Latin I)"; break;
        case 437:  name = "437   (OEM - United States)"; break;
        case 10000: name = "10000 (MAC - Roman)"; break;
        case 65001: name = "65001 (UTF-8)"; break;
        default: break;
    }
    u32 i = 0;
    if (wide) {
        for (; name[i] && i < 259; ++i)
            (void)m.write_u16(p + 24 + i * 2, static_cast<u16>(name[i]));
        (void)m.write_u16(p + 24 + i * 2, 0);
    } else {
        for (; name[i] && i < 259; ++i)
            (void)m.write_u8(p + 24 + i, static_cast<u8>(name[i]));
        (void)m.write_u8(p + 24 + i, 0);
    }
    return true;
}

void kernel32_GetCPInfoExA(Marshaler& m) {
    u32 cp = static_cast<u32>(m.arg(0));
    u32 flags = static_cast<u32>(m.arg(1));
    GuestAddr p = m.arg_ptr(2);
    m.set_return(fill_cpinfoex(m, p, cp, flags, false) ? 1u : 0u);
}

void kernel32_GetCPInfoExW(Marshaler& m) {
    u32 cp = static_cast<u32>(m.arg(0));
    u32 flags = static_cast<u32>(m.arg(1));
    GuestAddr p = m.arg_ptr(2);
    m.set_return(fill_cpinfoex(m, p, cp, flags, true) ? 1u : 0u);
}

// FoldStringW(DWORD flags, LPCWSTR src, int cchSrc, LPWSTR dst, int cchDst)
// 5 args, stdcall_bytes=20.  Best-effort copy-through (no real folding).
void kernel32_FoldStringW(Marshaler& m) {
    (void)m.arg(0); // flags
    GuestAddr src = m.arg_ptr(1);
    i32 cch_src = static_cast<i32>(m.arg(2));
    GuestAddr dst = m.arg_ptr(3);
    i32 cch_dst = static_cast<i32>(m.arg(4));
    if (src == 0) { m.set_return(0); return; }
    usize n;
    if (cch_src < 0) {
        n = 0;
        for (usize i = 0; i < 65536; ++i) {
            if (m.read_u16(src + i * 2).value_or(0) == 0) { n = i + 1; break; }
        }
    } else {
        n = static_cast<usize>(cch_src);
    }
    if (dst == 0 || cch_dst == 0) {
        m.set_return(static_cast<u32>(n));
        return;
    }
    if (cch_dst > 0 && static_cast<usize>(cch_dst) < n) {
        m.set_return(0);
        return;
    }
    for (usize i = 0; i < n; ++i) {
        (void)m.write_u16(dst + i * 2, m.read_u16(src + i * 2).value_or(0));
    }
    m.set_return(static_cast<u32>(n));
}

// FoldStringA -- same shape, byte-copy
void kernel32_FoldStringA(Marshaler& m) {
    (void)m.arg(0);
    GuestAddr src = m.arg_ptr(1);
    i32 cch_src = static_cast<i32>(m.arg(2));
    GuestAddr dst = m.arg_ptr(3);
    i32 cch_dst = static_cast<i32>(m.arg(4));
    if (src == 0) { m.set_return(0); return; }
    usize n;
    if (cch_src < 0) {
        n = 0;
        for (usize i = 0; i < 65536; ++i) {
            if (m.read_u8(src + i).value_or(0) == 0) { n = i + 1; break; }
        }
    } else {
        n = static_cast<usize>(cch_src);
    }
    if (dst == 0 || cch_dst == 0) {
        m.set_return(static_cast<u32>(n));
        return;
    }
    if (cch_dst > 0 && static_cast<usize>(cch_dst) < n) {
        m.set_return(0);
        return;
    }
    for (usize i = 0; i < n; ++i) {
        (void)m.write_u8(dst + i, m.read_u8(src + i).value_or(0));
    }
    m.set_return(static_cast<u32>(n));
}

// ------------------------------------------------------------------------
// Wave 2: Locale "Ex" variants & geo/timezone APIs
// ------------------------------------------------------------------------
i32 write_wide_lit(Marshaler& m, GuestAddr dst, const char* s, i32 cch_buf) {
    i32 len = 0; while (s[len]) ++len; i32 need = len + 1;
    if (dst == 0 || cch_buf == 0) return need;
    i32 n = (cch_buf < need) ? cch_buf : need;
    for (i32 i = 0; i < n; ++i) {
        (void)m.memory().write_u16(dst + static_cast<u64>(i) * 2,
            static_cast<u16>(static_cast<unsigned char>(s[i])));
    }
    return n;
}






// GetNumberFormatW / GetNumberFormatA (6 args, stdcall_bytes=24).
void kernel32_GetNumberFormatW(Marshaler& m, LocaleStringManager& mgr) { get_number_format(mgr, m, /*wide=*/true); }

void kernel32_GetNumberFormatA(Marshaler& m, LocaleStringManager& mgr) { get_number_format(mgr, m, /*wide=*/false); }

// GetNumberFormatEx (6 args, stdcall_bytes=24).
void kernel32_GetNumberFormatEx(Marshaler& m, LocaleStringManager& mgr) { get_number_format_ex(mgr, m); }






// GetGeoInfoW(Location, GeoType, lpGeoData, cchData, LangId) -> int
void kernel32_GetGeoInfoW(Marshaler& m) {
    (void)m.arg(0);
    u32 type = static_cast<u32>(m.arg(1));
    GuestAddr buf = m.arg_ptr(2);
    i32 cch = static_cast<i32>(m.arg(3));
    (void)m.arg(4);
    const char* s = "US";
    switch (type) {
        case 4: s = "US"; break;       // GEO_ISO2
        case 5: s = "USA"; break;      // GEO_ISO3
        case 8: s = "United States"; break; // GEO_FRIENDLYNAME
        default: s = "US"; break;
    }
    i32 n = write_wide_lit(m, buf, s, cch);
    m.set_return(static_cast<u32>(n));
}

// GetGeoInfoA(Location, GeoType, lpGeoData, cchData, LangId) -> int
//
// ANSI twin of GetGeoInfoW above: same values, narrow output. Returns the
// required size (including the terminator) when the buffer is null/small,
// per the GetGeoInfo contract.
// https://learn.microsoft.com/en-us/windows/win32/api/winnls/nf-winnls-getgeoinfoa
void kernel32_GetGeoInfoA(Marshaler& m) {
    (void)m.arg(0);
    u32 type = static_cast<u32>(m.arg(1));
    GuestAddr buf = m.arg_ptr(2);
    i32 cch = static_cast<i32>(m.arg(3));
    (void)m.arg(4);
    const char* s = "US";
    switch (type) {
        case 4: s = "US"; break;            // GEO_ISO2
        case 5: s = "USA"; break;           // GEO_ISO3
        case 8: s = "United States"; break; // GEO_FRIENDLYNAME
        default: s = "US"; break;
    }
    const i32 need = static_cast<i32>(std::strlen(s)) + 1;
    if (buf == 0 || cch == 0) {
        m.set_return(static_cast<u32>(need));
        return;
    }
    if (cch < need) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0);
        return;
    }
    for (i32 i = 0; i < need; ++i) {
        (void)m.write_u8(buf + static_cast<u64>(i),
                         static_cast<u8>(s[i]));
    }
    m.set_return(static_cast<u32>(need));
}

// int GetUserDefaultGeoName(LPWSTR geoName, int geoNameCount)
// The ISO 3166 code of the user's region -- the one GetUserGeoID /
// GetGeoInfo(GEO_ISO2) report (geoname matches_iso2), "US" in Vitreo's
// geo model -- and its terminator. geoNameCount 0 returns the size
// needed; a smaller nonzero count is ERROR_INSUFFICIENT_BUFFER, buffer
// untouched; a negative count or a NULL buffer with a count is
// ERROR_INVALID_PARAMETER (geoname rows).
void kernel32_GetUserDefaultGeoName(Marshaler& m) {
    static constexpr char16_t kName[] = u"US";
    constexpr i32 need = static_cast<i32>(sizeof(kName) / sizeof(kName[0]));
    const GuestAddr buffer = m.arg_ptr(0);
    const i32 count = static_cast<i32>(m.arg(1));
    if (count < 0 || (buffer == 0 && count != 0)) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (count == 0) {
        m.set_return(static_cast<u32>(need));
        return;
    }
    if (count < need) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0);
        return;
    }
    for (i32 i = 0; i < need; ++i) {
        (void)m.write_u16(buffer + static_cast<u64>(i) * 2, static_cast<u16>(kName[i]));
    }
    m.set_return(static_cast<u32>(need));
}

// GetUserGeoID(GeoClass) -> GEOID
void kernel32_GetUserGeoID(Marshaler& m) { (void)m.arg(0); m.set_return(244u); /* US */ }


// GetDynamicTimeZoneInformation: kernel32 system/timezone.cpp (Windows
// time-zone database), registered with GetTimeZoneInformation.
// TzSpecificLocalTimeToSystemTime(lpTimeZoneInformation, lpLocalTime, lpUniversalTime) -> BOOL
void kernel32_TzSpecificLocalTimeToSystemTime(Marshaler& m) {
    (void)m.arg(0);
    GuestAddr local = m.arg_ptr(1);
    GuestAddr utc = m.arg_ptr(2);
    if (local && utc) {
        for (u32 i = 0; i < 16; i += 2) {
            auto r = m.read_u16(local + i);
            (void)m.write_u16(utc + i, r.is_ok() ? r.value() : 0);
        }
    }
    m.set_return(1);
}

// LANGID GetThreadUILanguage(void)
void kernel32_GetThreadUILanguage(Marshaler& m, LocaleStringManager& mgr) {
    m.set_return(thread_ui_language(mgr));
}

// LANGID SetThreadUILanguage(LANGID LangId)
void kernel32_SetThreadUILanguage(Marshaler& m, LocaleStringManager& mgr) {
    m.set_return(set_thread_ui_language(mgr, static_cast<u32>(m.arg(0))));
}

// BOOL SetThreadPreferredUILanguages(dwFlags, pwszLanguagesBuffer, pulNumLanguages)
void kernel32_SetThreadPreferredUILanguages(Marshaler& m, LocaleStringManager& mgr) {
    const u32 flags = static_cast<u32>(m.arg(0));
    const GuestAddr languages = m.arg_ptr(1);
    const GuestAddr count = m.arg_ptr(2);
    m.set_return(set_thread_preferred_ui_languages(
                     mgr, m, flags, languages, count)
                     ? 1u
                     : 0u);
}

// GetThreadPreferredUILanguages(dwFlags, pulNumLanguages, pwszLanguagesBuffer, pcchLanguagesBuffer) -> BOOL
void kernel32_GetThreadPreferredUILanguages(Marshaler& m, LocaleStringManager& mgr) {
    const u32 flags = static_cast<u32>(m.arg(0));
    const GuestAddr count = m.arg_ptr(1);
    const GuestAddr buffer = m.arg_ptr(2);
    const GuestAddr cch = m.arg_ptr(3);
    m.set_return(get_thread_preferred_ui_languages(
                     mgr, m, flags, count, buffer, cch)
                     ? 1u
                     : 0u);
}

// GetUserPreferredUILanguages(dwFlags, pulNumLanguages,
//   pwszLanguagesBuffer, pcchLanguagesBuffer) -> BOOL
// The user locale exposed by Vitreo is en-US. Return it using the
// double-NUL multistring and size-query rules documented by Microsoft.
void kernel32_GetUserPreferredUILanguages(Marshaler& m) {
    constexpr u32 MUI_LANGUAGE_ID = 0x4;
    constexpr u32 MUI_LANGUAGE_NAME = 0x8;
    const u32 flags = static_cast<u32>(m.arg(0));
    const GuestAddr nlangs = m.arg_ptr(1);
    const GuestAddr buf = m.arg_ptr(2);
    const GuestAddr cch_ptr = m.arg_ptr(3);
    if (nlangs == 0 || cch_ptr == 0 ||
        (flags & (MUI_LANGUAGE_ID | MUI_LANGUAGE_NAME)) ==
            (MUI_LANGUAGE_ID | MUI_LANGUAGE_NAME)) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    const char* language =
        (flags & MUI_LANGUAGE_ID) != 0 ? "0409" : "en-US";
    const u32 length =
        (flags & MUI_LANGUAGE_ID) != 0 ? 4u : 5u;
    const u32 required = length + 2; // entry NUL + list NUL
    const auto capacity = m.read_u32(cch_ptr);
    if (capacity.is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    (void)m.write_u32(nlangs, 1);
    (void)m.write_u32(cch_ptr, required);
    if (buf == 0) {
        if (capacity.value() != 0) {
            set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
            m.set_return(0);
            return;
        }
        m.set_return(1);
        return;
    }
    if (capacity.value() < required) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0);
        return;
    }
    for (u32 i = 0; i < length; ++i) {
        (void)m.write_u16(buf + i * 2,
                          static_cast<u16>(language[i]));
    }
    (void)m.write_u16(buf + length * 2, 0);
    (void)m.write_u16(buf + (length + 1) * 2, 0);
    VITREO_TRACE(
        "[locale] GetUserPreferredUILanguages(flags=0x%x) "
        "-> TRUE count=1 cch=%u\n",
        flags, required);
    m.set_return(1);
}

constexpr ExportRow<LocaleStringManager> kLocaleStringExports[] = {
    row<LocaleStringManager, kernel32_GetConsoleOutputCP>("GetConsoleOutputCP", 0, 0),
    row<LocaleStringManager, kernel32_SetConsoleOutputCP>("SetConsoleOutputCP", 0, 4),
    row<LocaleStringManager, kernel32_GetThreadLocale>("GetThreadLocale", 0, 0),
    row<LocaleStringManager, kernel32_SetThreadLocale>("SetThreadLocale", 0, 4),
    row<LocaleStringManager, kernel32_lstrlenW>("lstrlenW", 0, 4),
    row<LocaleStringManager, kernel32_CompareStringA>("CompareStringA", 0, 24),
    row<LocaleStringManager, kernel32_CompareStringW>("CompareStringW", 0, 24),
    row<LocaleStringManager, kernel32_GetUserDefaultUILanguage>("GetUserDefaultUILanguage", 0, 0),
    row<LocaleStringManager, kernel32_GetSystemDefaultUILanguage>("GetSystemDefaultUILanguage", 0, 0),
    row<LocaleStringManager, kernel32_EnumSystemLanguageGroupsA>("EnumSystemLanguageGroupsA", 0, 12),
    row<LocaleStringManager, kernel32_EnumSystemLanguageGroupsW>("EnumSystemLanguageGroupsW", 0, 12),
    row<LocaleStringManager, kernel32_EnumUILanguagesA>("EnumUILanguagesA", 0, 12),
    row<LocaleStringManager, kernel32_EnumUILanguagesW>("EnumUILanguagesW", 0, 12),
    row<LocaleStringManager, kernel32_GetACP>("GetACP", 0, 0),
    row<LocaleStringManager, kernel32_GetOEMCP>("GetOEMCP", 0, 0),
    row<LocaleStringManager, kernel32_FindStringOrdinal>("FindStringOrdinal", 0, 24),
    row<LocaleStringManager, kernel32_CompareStringEx>("CompareStringEx", 0, 36),
    row<LocaleStringManager, kernel32_FindNLSString>("FindNLSString", 0, 28),
    row<LocaleStringManager, kernel32_FindNLSStringEx>("FindNLSStringEx", 0, 40),
    row<LocaleStringManager, kernel32_IsNLSDefinedString>("IsNLSDefinedString", 0, 20),
    row<LocaleStringManager, kernel32_SleepConditionVariableSRW>("SleepConditionVariableSRW", 0, 16),
    row<LocaleStringManager, kernel32_AcquireSRWLockExclusive>("AcquireSRWLockExclusive", 0, 4),
    row<LocaleStringManager, kernel32_ReleaseSRWLockExclusive>("ReleaseSRWLockExclusive", 0, 4),
    row<LocaleStringManager, kernel32_AcquireSRWLockShared>("AcquireSRWLockShared", 0, 4),
    row<LocaleStringManager, kernel32_ReleaseSRWLockShared>("ReleaseSRWLockShared", 0, 4),
    row<LocaleStringManager, kernel32_TryAcquireSRWLockShared>("TryAcquireSRWLockShared", 0, 4),
    row<LocaleStringManager, kernel32_WakeAllConditionVariable>("WakeAllConditionVariable", 0, 4),
    row<LocaleStringManager, kernel32_LCMapStringA>("LCMapStringA", 0, 24),
    row<LocaleStringManager, kernel32_LCMapStringEx>("LCMapStringEx", 0, 36),
    row<LocaleStringManager, kernel32_GetStringTypeA>("GetStringTypeA", 0, 20),
    row<LocaleStringManager, kernel32_CompareStringOrdinal>("CompareStringOrdinal", 0, 20),
    row<LocaleStringManager, kernel32_GetStringTypeExA>("GetStringTypeExA", 0, 20),
    row<LocaleStringManager, kernel32_GetStringTypeExW>("GetStringTypeExW", 0, 20),
    row<LocaleStringManager, kernel32_GetCPInfoExA>("GetCPInfoExA", 0, 12),
    row<LocaleStringManager, kernel32_GetCPInfoExW>("GetCPInfoExW", 0, 12),
    row<LocaleStringManager, kernel32_FoldStringW>("FoldStringW", 0, 20),
    row<LocaleStringManager, kernel32_FoldStringA>("FoldStringA", 0, 20),
    row<LocaleStringManager, kernel32_GetNumberFormatW>("GetNumberFormatW", 0, 24),
    row<LocaleStringManager, kernel32_GetNumberFormatA>("GetNumberFormatA", 0, 24),
    row<LocaleStringManager, kernel32_GetNumberFormatEx>("GetNumberFormatEx", 0, 24),
    row<LocaleStringManager, kernel32_GetGeoInfoW>("GetGeoInfoW", 0, 20),
    row<LocaleStringManager, kernel32_GetGeoInfoA>("GetGeoInfoA", 0, 20),
    row<LocaleStringManager, kernel32_GetUserDefaultGeoName>("GetUserDefaultGeoName", 0, 8),
    row<LocaleStringManager, kernel32_GetUserGeoID>("GetUserGeoID", 0, 4),
    row<LocaleStringManager, kernel32_TzSpecificLocalTimeToSystemTime>("TzSpecificLocalTimeToSystemTime", 0, 12),
    row<LocaleStringManager, kernel32_GetThreadUILanguage>("GetThreadUILanguage", 0, 0),
    row<LocaleStringManager, kernel32_SetThreadUILanguage>("SetThreadUILanguage", 0, 4),
    row<LocaleStringManager, kernel32_SetThreadPreferredUILanguages>("SetThreadPreferredUILanguages", 0, 12),
    row<LocaleStringManager, kernel32_GetThreadPreferredUILanguages>("GetThreadPreferredUILanguages", 0, 16),
    row<LocaleStringManager, kernel32_GetUserPreferredUILanguages>("GetUserPreferredUILanguages", 0, 16),
    row<LocaleStringManager, kernel32_IsValidLanguageGroup>("IsValidLanguageGroup", 0, 8),
};

}  // namespace

// ---------------------------------------------------------------------------
// Thunk factory
// ---------------------------------------------------------------------------

DllExports create_locale_string_thunks(LocaleStringManager& mgr) {
    DllExports exports;
    exports.entries.reserve(19);
    append_rows(exports, kLocaleStringExports, mgr);
    append_rows(exports, nls_api_export_rows(), mgr);
    append_rows(exports, nls_format_export_rows(), mgr);
    return exports;
}

} // namespace vitreo::winapi::kernel32
