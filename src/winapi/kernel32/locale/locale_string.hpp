// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file locale_string.hpp
/// @brief Locale, string comparison, and SRW lock stubs for kernel32

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"
#include "winapi/kernel32/locale/number_format.hpp"

#include <functional>
#include <mutex>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline kernel32 {

/// True when Windows reads @p name as a well-formed locale name: one it
/// answers, with real or fallback data, rather than failing with
/// ERROR_INVALID_PARAMETER. Subtags are split on '-' or '_'. The grammar
/// follows every gnfex-name-* / -grammar-* / -fix1-name-* line of
/// tools/oracle_probe/getnumberformat_probe64.expected:
/// - a language of 2-3 letters, then an optional 4-letter script, then an
///   optional region of 2 letters or 3 digits;
/// - after a region, any subtags of 1-8 ASCII letters and digits;
/// - without a region, only a singleton followed by at least one subtag;
/// - or a leading singleton with subtags (x-foo, i-klingon).
/// The whole name is under 85 characters.
/// The *Ex forms use it only to say why a name they cannot answer failed.
[[nodiscard]] bool locale_name_well_formed(std::u16string_view name);

/// Stub implementations for locale, string, and SRW-lock kernel32 APIs.
///
/// All synchronization primitives are no-ops (single-threaded engine).
/// String comparisons return CSTR_EQUAL for now; locale values are
/// hard-coded to en-US / OEM-US.
class LocaleStringManager {
public:
    using GuestCall = std::function<u64(GuestAddr, const u64*, usize, bool)>;

    void set_sync_manager(SyncManager* mgr) { m_sync_manager = mgr; }
    void set_guest_call(GuestCall call) { m_guest_call = std::move(call); }
    /// When set, GetConsoleOutputCP returns 0 + ERROR_INVALID_HANDLE if the
    /// process has no console (process_contract_probe.expected after FreeConsole).
    using ConsoleAttachedQuery = std::function<bool()>;
    void set_console_attached_query(ConsoleAttachedQuery q) {
        m_console_attached = std::move(q);
    }
    [[nodiscard]] bool console_is_attached() const {
        return !m_console_attached || m_console_attached();
    }

    /// GetConsoleOutputCP / SetConsoleOutputCP -- the code page the console
    /// translates written bytes with. It defaults to OEM-US, and a console
    /// application that wants UTF-8 output sets it to 65001 at startup; the
    /// getter has to observe what the setter stored or the pair is incoherent.
    [[nodiscard]] u32 get_console_output_cp() const { return m_console_output_cp; }
    void set_console_output_cp(u32 cp) { m_console_output_cp = cp; }

    /// GetThreadLocale. A new thread starts at the user default LCID (en-US).
    [[nodiscard]] u32 get_thread_locale() const;

    /// SetThreadLocale. Stores the resolved LCID for this thread and returns
    /// TRUE. An LCID that is neither installed nor one of the default aliases
    /// returns FALSE; the caller sets ERROR_INVALID_PARAMETER.
    [[nodiscard]] bool set_thread_locale(u32 locale);

    /// lstrlenW -- length of a wide (UTF-16) string in guest memory
    [[nodiscard]] i32 lstrlen_w(Marshaler& m, GuestAddr ptr) const;

    /// CompareStringA -- compare two ANSI strings
    [[nodiscard]] i32 compare_string_a(Marshaler& m, u32 locale, u32 flags,
                                       GuestAddr str1, i32 len1,
                                       GuestAddr str2, i32 len2) const;

    /// CompareStringW over host strings (LOCALE_USER_DEFAULT): CSTR_LESS_THAN,
    /// CSTR_EQUAL or CSTR_GREATER_THAN, 0 with the last error on failure.
    [[nodiscard]] static i32 compare_units(const std::vector<u16>& s1, const std::vector<u16>& s2, u32 flags);

    /// CompareStringW -- compare two wide strings
    [[nodiscard]] i32 compare_string_w(Marshaler& m, u32 locale, u32 flags,
                                       GuestAddr str1, i32 len1,
                                       GuestAddr str2, i32 len2) const;


    /// GetUserDefaultUILanguage -- return en-US LANGID
    [[nodiscard]] u32 get_user_default_ui_language() const { return 0x0409; }

    /// GetUserDefaultLangID -- return en-US LANGID
    [[nodiscard]] u32 get_user_default_lang_id() const { return 0x0409; }

    /// GetUserDefaultLCID -- the user default locale (nls_user_default.cpp).
    [[nodiscard]] u32 get_user_default_lcid() const;

    /// GetSystemDefaultLangID -- return en-US LANGID
    [[nodiscard]] u32 get_system_default_lang_id() const { return 0x0409; }

    /// GetSystemDefaultLCID -- the system default locale (en-US).
    [[nodiscard]] u32 get_system_default_lcid() const;

    /// GetSystemDefaultUILanguage -- return en-US LANGID
    [[nodiscard]] u32 get_system_default_ui_language() const { return 0x0409; }


    /// The default number format of @p locale (what GetNumberFormat uses
    /// with lpFormat NULL): the profile's LOCALE_SDECIMAL / LOCALE_STHOUSAND
    /// with IDIGITS 2, ILZERO 1, SGROUPING 3;0 and INEGNUMBER 1, the values of
    /// every profile GetLocaleInfoW answers (getnumberformat_probe64.expected
    /// gnfw-us-null-fmt, -locale-invariant, -locale-de-DE). False for an LCID
    /// GetLocaleInfoW rejects (ERROR_INVALID_PARAMETER).
    [[nodiscard]] bool number_format_defaults(u32 locale, NumberFormatSpec& out) const;



    /// CompareStringEx -- compare two wide strings for a named locale.
    [[nodiscard]] i32 compare_string_ex(Marshaler& m, GuestAddr locale_name,
                                        u32 flags, GuestAddr str1, i32 len1,
                                        GuestAddr str2, i32 len2) const;

    /// IsValidLocale -- check if a locale is valid
    [[nodiscard]] u32 is_valid_locale(u32 locale, u32 flags) const;

    /// EnumSystemLocalesA/W -- invoke LOCALE_ENUMPROC with LCID hex strings
    /// (e.g. "00000409"). Continues until locales are exhausted or the
    /// callback returns FALSE. Returns nonzero on success.
    [[nodiscard]] u32 enum_system_locales(Marshaler& m, bool wide,
                                          GuestAddr callback, u32 flags);

    /// EnumSystemLanguageGroupsA/W(proc, dwFlags, lParam): the 17 language
    /// groups (m1e_kernel32_probe lgrp rows). dwFlags 0, LGRPID_INSTALLED or
    /// LGRPID_SUPPORTED list all of them, each reported LGRPID_INSTALLED;
    /// any other value is ERROR_INVALID_FLAGS; a NULL proc
    /// ERROR_INVALID_PARAMETER. A callback returning FALSE stops it (TRUE).
    [[nodiscard]] u32 enum_system_language_groups(Marshaler& m, bool wide,
                                                  GuestAddr callback, u32 flags,
                                                  u64 lparam);

    /// EnumUILanguagesA/W -- invoke UILANGUAGE_ENUMPROC(lang, lParam) once per
    /// installed UI language: the system default UI language, then the user
    /// default UI language when it differs. MUI_LANGUAGE_ID (default) passes
    /// "0409", MUI_LANGUAGE_NAME passes "en-US". A callback FALSE stops the
    /// enumeration and the call still returns TRUE. Flag validation and errors
    /// follow tools/oracle_probe/enum_ui_languages_probe.expected.
    [[nodiscard]] u32 enum_ui_languages(Marshaler& m, bool wide,
                                        GuestAddr callback, u32 flags,
                                        u64 lparam);



    /// IsValidLanguageGroup(LanguageGroup, dwFlags).
    [[nodiscard]] static bool is_valid_language_group(u32 group, u32 flags) noexcept;

    /// GetACP -- process ANSI code page (1252, or 65001 with UTF-8 manifest).
    [[nodiscard]] u32 get_acp() const;

    /// GetOEMCP -- return OEM code page
    [[nodiscard]] u32 get_oem_cp() const { return 437; }

    /// FindStringOrdinal -- ordinal string search
    [[nodiscard]] i32 find_string_ordinal(Marshaler& m, u32 flags,
                                           GuestAddr source_ptr, i32 cch_source,
                                           GuestAddr value_ptr, i32 cch_value,
                                           u32 ignore_case) const;

    void acquire_srw_lock_exclusive(GuestAddr lock) const;
    void release_srw_lock_exclusive(GuestAddr lock) const;
    [[nodiscard]] bool try_acquire_srw_lock_exclusive(GuestAddr lock) const;
    void acquire_srw_lock_shared(GuestAddr lock) const;
    /// True when this released the LAST shared holder.
    [[nodiscard]] bool release_srw_lock_shared(GuestAddr lock) const;
    [[nodiscard]] bool try_acquire_srw_lock_shared(GuestAddr lock) const;
    void wake_all_condition_variable(GuestAddr cv) const;
    [[nodiscard]] u32 sleep_condition_variable_srw(GuestAddr cv,
                                                   GuestAddr lock,
                                                   u32 ms,
                                                   u32 flags) const;

    /// Per-thread scratch page enumeration callbacks receive their strings in.
    [[nodiscard]] GuestAddr enum_scratch(Marshaler& m) { return ensure_enum_scratch(m); }
    [[nodiscard]] bool can_call_guest() const { return static_cast<bool>(m_guest_call); }
    u64 call_guest(GuestAddr fn, const u64* args, usize n, bool is64) { return m_guest_call(fn, args, n, is64); }

private:
    // Console output code page; 437 (OEM-US) is the fresh-console default.
    u32 m_console_output_cp{437};
    // Per calling thread. Absent means the user-default LCID, 0x0409.
    mutable std::mutex m_thread_locale_mu;
    mutable std::unordered_map<u32, u32> m_thread_locales;
    ConsoleAttachedQuery m_console_attached;

    [[nodiscard]] GuestAddr ensure_enum_scratch(Marshaler& m);

    SyncManager* m_sync_manager{nullptr};
    GuestCall m_guest_call;
};

/// Create locale/string/SRW thunks for kernel32
DllExports create_locale_string_thunks(LocaleStringManager& mgr);

} // namespace vitreo::winapi::kernel32
