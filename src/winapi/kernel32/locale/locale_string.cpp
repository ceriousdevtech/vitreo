// SPDX-License-Identifier: LGPL-2.1-only

/// @file locale_string.cpp
/// @brief Locale, string comparison, and SRW lock stubs -- implementation

#include "winapi/kernel32/locale/locale_string.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/kernel32/locale/locale_string_internal.hpp"
#include "winapi/kernel32/locale/nls_api_internal.hpp"
#include "winapi/kernel32/locale/nls_locale_db.hpp"
#include "winapi/kernel32/locale/nls_sort.hpp"
#include "winapi/kernel32/locale/lcmap.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/memory/guest_memory.hpp"
#include "vitreo/case_fold.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline kernel32 {

namespace {

constexpr u32 FIND_STARTSWITH = 0x00100000;
constexpr u32 FIND_ENDSWITH = 0x00200000;
constexpr u32 FIND_FROMSTART = 0x00400000;
constexpr u32 FIND_FROMEND = 0x00800000;
constexpr u32 kFindBits = FIND_STARTSWITH | FIND_ENDSWITH | FIND_FROMSTART | FIND_FROMEND;
constexpr u32 COMPARE_STRING = 1;

/// The dwCmpFlags CompareString(Ex/W) accepts (nls_sort_probe CMPX flag,
/// nls_sort_probe2 CMPWBIT): the documented comparison flags plus 0x10000000
/// and LOCALE_USE_CP_ACP, which Windows accepts without effect. The A export
/// refuses SORT_DIGITSASNUMBERS (CMPABIT 8). NORM_IGNORECASE together with
/// LINGUISTIC_IGNORECASE is refused (CMPERR flag set 0x11).
constexpr u32 kCompareFlags = kCompareStringValidFlags | 0x10000000u | 0x40000000u;
constexpr u32 kKeyFlags = kCompareStringValidFlags;

u32 compare_flags_error(u32 flags, bool ansi) {
    if (flags & ~kCompareFlags) return error_codes::ERROR_INVALID_FLAGS;
    if ((flags & (NORM_IGNORECASE | LINGUISTIC_IGNORECASE)) == (NORM_IGNORECASE | LINGUISTIC_IGNORECASE)) {
        return error_codes::ERROR_INVALID_FLAGS;
    }
    if (ansi && (flags & SORT_DIGITSASNUMBERS)) return error_codes::ERROR_INVALID_FLAGS;
    return 0;
}

/// FindNLSString(Ex) dwFindNLSStringFlags (nls_sort_probe2 FINDBIT/FINDBIT0,
/// nls_sort_probe FINDERR): at most one FIND_* flag (none = FIND_FROMSTART)
/// with the comparison flags except SORT_DIGITSASNUMBERS / SORT_STRINGSORT /
/// 0x10000000 / LOCALE_USE_CP_ACP / LOCALE_NOUSEROVERRIDE.
u32 find_flags_error(u32 flags) {
    constexpr u32 allowed = NORM_IGNORECASE | NORM_IGNORENONSPACE | NORM_IGNORESYMBOLS | LINGUISTIC_IGNORECASE |
                            LINGUISTIC_IGNOREDIACRITIC | NORM_IGNOREKANATYPE | NORM_IGNOREWIDTH |
                            NORM_LINGUISTIC_CASING | kFindBits;
    if (flags & ~allowed) return error_codes::ERROR_INVALID_FLAGS;
    const u32 find = flags & kFindBits;
    if (find & (find - 1)) return error_codes::ERROR_INVALID_FLAGS;
    if ((flags & (NORM_IGNORECASE | LINGUISTIC_IGNORECASE)) == (NORM_IGNORECASE | LINGUISTIC_IGNORECASE)) {
        return error_codes::ERROR_INVALID_FLAGS;
    }
    return 0;
}

i32 fail0(u32 error) {
    set_last_error(error);
    return 0;
}

/// CompareString core after the locale is resolved: a NULL string fails;
/// any negative count reads to the NUL (CMPX cch-2 compares like -1).
i32 compare_guest(Marshaler& m, const NlsSort& sort, u32 flags, GuestAddr s1, i32 c1, GuestAddr s2, i32 c2,
                  bool ansi, u32 cp) {
    if (s1 == 0 || s2 == 0) return fail0(error_codes::ERROR_INVALID_PARAMETER);
    const auto a = ansi ? nls_read_a(m, s1, c1 < 0 ? -1 : c1, cp) : nls_read_w(m, s1, c1 < 0 ? -1 : c1);
    const auto b = ansi ? nls_read_a(m, s2, c2 < 0 ? -1 : c2, cp) : nls_read_w(m, s2, c2 < 0 ? -1 : c2);
    if (!a || !b) return fail0(error_codes::ERROR_INVALID_PARAMETER);
    return nls_compare(sort, flags & kKeyFlags, *a, *b);
}

} // namespace

// ---------------------------------------------------------------------------
// LocaleStringManager method bodies
// ---------------------------------------------------------------------------

u32 LocaleStringManager::get_acp() const {
    return codepage::ansi_code_page();
}

i32 LocaleStringManager::lstrlen_w(Marshaler& m, GuestAddr ptr) const {
    if (ptr == 0) return 0;

    i32 len = 0;
    auto& mem = m.memory();
    for (;;) {
        auto r = mem.read_u16(ptr + static_cast<u64>(len) * 2);
        if (!r || r.value() == 0) break;
        ++len;
        if (len > 65535) break; // safety cap
    }
    return len;
}

i32 LocaleStringManager::compare_string_a(Marshaler& m, u32 locale, u32 flags,
                                           GuestAddr str1, i32 len1,
                                           GuestAddr str2, i32 len2) const {
    if (const u32 e = compare_flags_error(flags, true)) return fail0(e);
    const auto loc = nls_resolve_lcid(locale);
    const NlsSort* sort = nls_lcid_sort(locale);
    if (!loc || !sort) return fail0(error_codes::ERROR_INVALID_PARAMETER);
    return compare_guest(m, *sort, flags, str1, len1, str2, len2, true, nls_a_code_page(*loc, flags));
}

i32 LocaleStringManager::compare_units(const std::vector<u16>& s1, const std::vector<u16>& s2, u32 flags) {
    if (const u32 e = compare_flags_error(flags, false)) return fail0(e);
    return nls_compare(nls_user_sort(), flags & kKeyFlags,
                       std::u16string_view(reinterpret_cast<const char16_t*>(s1.data()), s1.size()),
                       std::u16string_view(reinterpret_cast<const char16_t*>(s2.data()), s2.size()));
}

i32 LocaleStringManager::compare_string_w(Marshaler& m, u32 locale, u32 flags,
                                           GuestAddr str1, i32 len1,
                                           GuestAddr str2, i32 len2) const {
    if (const u32 e = compare_flags_error(flags, false)) return fail0(e);
    const NlsSort* sort = nls_lcid_sort(locale);
    if (!sort) return fail0(error_codes::ERROR_INVALID_PARAMETER);
    return compare_guest(m, *sort, flags, str1, len1, str2, len2, false, 0);
}

i32 nls_compare_string_ex(Marshaler& m) {
    const u32 flags = m.arg32(1);
    if (const u32 e = compare_flags_error(flags, false)) return fail0(e);
    if (m.arg_ptr(2) == 0 || m.arg_ptr(4) == 0) return fail0(error_codes::ERROR_INVALID_PARAMETER);
    u32 error = 0;
    if (!nls_version_ok(m, m.arg_ptr(6), &error)) return fail0(error);
    // lpReserved is not looked at (CMPX reserved_nonnull compares).
    const NlsSort* sort = nls_ex_sort(m, m.arg_ptr(0), m.arg(8), &error);
    if (!sort) return fail0(error);
    return compare_guest(m, *sort, flags, m.arg_ptr(2), static_cast<i32>(m.arg32(3)), m.arg_ptr(4),
                         static_cast<i32>(m.arg32(5)), false, 0);
}

namespace {

i32 find_guest(Marshaler& m, const NlsSort& sort, u32 flags, GuestAddr src, i32 cch_src, GuestAddr value,
               i32 cch_value, GuestAddr found_ptr) {
    if (src == 0 || value == 0 || cch_src < -1 || cch_value < -1) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return -1;
    }
    const auto s = nls_read_w(m, src, cch_src);
    const auto v = nls_read_w(m, value, cch_value);
    if (!s || !v) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return -1;
    }
    const auto r = nls_find(sort, flags & kFindBits, flags & kKeyFlags, *s, *v);
    if (!r) return -1;   // not found: pcchFound untouched (FIND rows -7)
    if (found_ptr) (void)m.memory().write_u32(found_ptr, static_cast<u32>(r->length));
    return r->index;
}

}  // namespace

i32 nls_find_nls_string(Marshaler& m, bool ex) {
    const u32 flags = m.arg32(1);
    if (const u32 e = find_flags_error(flags)) {
        set_last_error(e);
        return -1;
    }
    const NlsSort* sort = nullptr;
    if (ex) {
        u32 error = 0;
        // lpReserved (arg 8) is not looked at (FINDERR reserved_nonnull).
        if (!nls_version_ok(m, m.arg_ptr(7), &error)) {
            set_last_error(error);
            return -1;
        }
        // A sort handle Windows refuses (with a locale name, or one it never
        // issued) fails with 0, not -1 (nls_sort_probe HFIND loc=en-US).
        if (!(sort = nls_ex_sort(m, m.arg_ptr(0), m.arg(9), &error))) {
            set_last_error(error);
            return m.arg(9) != 0 ? 0 : -1;
        }
    } else if (!(sort = nls_lcid_sort(m.arg32(0)))) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return -1;
    }
    return find_guest(m, *sort, flags, m.arg_ptr(2), static_cast<i32>(m.arg32(3)), m.arg_ptr(4),
                      static_cast<i32>(m.arg32(5)), m.arg_ptr(6));
}

i32 nls_is_nls_defined_string(Marshaler& m) {
    // BOOL IsNLSDefinedString(NLS_FUNCTION Function, DWORD dwFlags,
    //     LPNLSVERSIONINFO lpVersionInformation, LPCWSTR lpString, INT cchStr)
    if (m.arg32(0) != COMPARE_STRING || m.arg32(1) != 0) return fail0(error_codes::ERROR_INVALID_FLAGS);
    u32 error = 0;
    if (!nls_version_ok(m, m.arg_ptr(2), &error)) return fail0(error);
    const i32 cch = static_cast<i32>(m.arg32(4));
    if (m.arg_ptr(3) == 0 || cch == 0) return fail0(error_codes::ERROR_INVALID_PARAMETER);
    const auto s = nls_read_w(m, m.arg_ptr(3), cch < 0 ? -1 : cch);
    if (!s) return fail0(error_codes::ERROR_INVALID_PARAMETER);
    return nls_defined_string(*s) ? 1 : 0;
}

i32 nls_lstrcmp(Marshaler& m, bool ansi, bool ignore_case) {
    // lstrcmp(i)(A/W): CompareString(LOCALE_USER_DEFAULT, 0 / NORM_IGNORECASE)
    // - 2. A NULL string orders first and sets ERROR_INVALID_PARAMETER; a
    // successful call leaves the last error alone (nls_sort_probe2 LSTR).
    const GuestAddr a = m.arg_ptr(0), b = m.arg_ptr(1);
    if (a == 0 || b == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return a == b ? 0 : (a == 0 ? -1 : 1);
    }
    const NlsSort& sort = nls_user_sort();
    const u32 cp = ansi ? nls_a_code_page(nls_user_default(), 0) : 0;
    const auto x = ansi ? nls_read_a(m, a, -1, cp) : nls_read_w(m, a, -1);
    const auto y = ansi ? nls_read_a(m, b, -1, cp) : nls_read_w(m, b, -1);
    if (!x || !y) return x ? 1 : (y ? -1 : 0);
    return nls_compare(sort, ignore_case ? NORM_IGNORECASE : 0, *x, *y) - 2;
}

// ---------------------------------------------------------------------------
// GetLocaleInfoW
// ---------------------------------------------------------------------------

namespace {

bool ascii_alpha(char16_t c) { return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z'); }
bool ascii_digit(char16_t c) { return c >= u'0' && c <= u'9'; }
bool all_of_class(std::u16string_view t, bool (*pred)(char16_t)) {
    for (char16_t c : t) {
        if (!pred(c)) return false;
    }
    return true;
}
bool ascii_alnum(char16_t c) { return ascii_alpha(c) || ascii_digit(c); }

}  // namespace

bool locale_name_well_formed(std::u16string_view name) {
    if (name.empty() || name.size() >= 85) return false;   // LOCALE_NAME_MAX_LENGTH counts the NUL
    std::vector<std::u16string_view> tags;
    usize start = 0;
    for (usize i = 0; i <= name.size(); ++i) {
        if (i == name.size() || name[i] == u'-' || name[i] == u'_') {
            const std::u16string_view t = name.substr(start, i - start);
            // Empty subtags (en-, -en, en--US) and subtags past 8 characters
            // (abcdefghi, en-x-aaaaaaaaa, _phonebook) are malformed.
            if (t.empty() || t.size() > 8 || !all_of_class(t, ascii_alnum)) return false;
            tags.push_back(t);
            start = i + 1;
        }
    }
    auto singleton = [](std::u16string_view t) { return t.size() == 1 && ascii_alnum(t[0]); };
    usize i = 0;
    // x-foo, x-aaaaaaaa, i-klingon: a singleton first takes one or more subtags.
    if (!singleton(tags[0])) {
        // Language: 2-3 letters (abc yes, abcd and e no).
        if (tags[0].size() < 2 || tags[0].size() > 3 || !all_of_class(tags[0], ascii_alpha)) return false;
        i = 1;
        // Script: 4 letters (en-abcd, en-Latn).
        if (i < tags.size() && tags[i].size() == 4 && all_of_class(tags[i], ascii_alpha)) ++i;
        // Region: 2 letters or 3 digits (en-123 yes, en-12 no).
        if (i < tags.size() && ((tags[i].size() == 2 && all_of_class(tags[i], ascii_alpha)) ||
                                (tags[i].size() == 3 && all_of_class(tags[i], ascii_digit)))) {
            // After a region any 1-8 character subtags follow: variants
            // (en-US-POSIX, en-GB-oed, en-US-aaaaa-bbbbb), sorts, extensions.
            return true;
        }
        // Without a region only extensions follow (en-u-nu-thai, en-a-b,
        // en-x-aaaaaaaa); a variant or a 3-letter subtag directly after the
        // language is malformed (en-aaaaa, en-1abc, en-abc, xx-YYY).
        if (i == tags.size()) return true;
        if (!singleton(tags[i])) return false;
    }
    // A singleton needs at least one subtag after it (x alone is malformed);
    // what follows is any 1-8 character subtags (en-a-b, en-u-nu-thai).
    return i + 1 < tags.size();
}


bool LocaleStringManager::number_format_defaults(u32 locale, NumberFormatSpec& out) const {
    const auto loc = nls_resolve_lcid(locale);
    if (!loc) return false;
    nls_number_format_defaults(*loc, nls_use_overrides(*loc, 0), out);
    return true;
}

u32 LocaleStringManager::get_user_default_lcid() const {
    return nls_locale_record(nls_user_default().name).value_or(NlsLocaleRecord{}).lcid;
}

u32 LocaleStringManager::get_system_default_lcid() const {
    return nls_locale_record(nls_system_default().name).value_or(NlsLocaleRecord{}).lcid;
}

i32 LocaleStringManager::compare_string_ex(Marshaler& m,
                                            GuestAddr locale_name, u32 flags,
                                            GuestAddr str1, i32 len1,
                                            GuestAddr str2, i32 len2) const {
    if (const u32 e = compare_flags_error(flags, false)) return fail0(e);
    u32 error = 0;
    const NlsSort* sort = nls_ex_sort(m, locale_name, 0, &error);
    if (!sort) return fail0(error);
    return compare_guest(m, *sort, flags, str1, len1, str2, len2, false, 0);
}

// ---------------------------------------------------------------------------
// IsValidLocale
// ---------------------------------------------------------------------------

namespace {

// Installed/supported LCIDs (exact match -- not primary-language-only).
// Keep in sync with EnumSystemLocales / GetLocaleInfo profiles.
struct KnownLocale {
    u32 lcid;
    const char* tag;
};

// Installed UI languages. Tags are the BCP-47 names GetThreadPreferredUILanguages
// returns for MUI_LANGUAGE_NAME. LOCALE_INVARIANT has no language tag.
constexpr KnownLocale kLocales[] = {
    {0x0409, "en-US"}, {0x0809, "en-GB"}, {0x0407, "de-DE"},
    {0x040C, "fr-FR"}, {0x0C0A, "es-ES"}, {0x0410, "it-IT"},
    {0x0416, "pt-BR"}, {0x0413, "nl-NL"}, {0x0411, "ja-JP"},
    {0x0404, "zh-TW"}, {0x0804, "zh-CN"}, {0x0412, "ko-KR"},
    {0x0419, "ru-RU"}, {0x0415, "pl-PL"}, {0x041D, "sv-SE"},
    {0x041F, "tr-TR"}, {0x0422, "uk-UA"}, {0x0405, "cs-CZ"},
    {0x007F, ""},
};

// winnls.h MUI_* values used by the thread UI-language calls.
constexpr u32 MUI_RESET_FILTERS         = 0x001;
constexpr u32 MUI_LANGUAGE_ID           = 0x04;
constexpr u32 MUI_LANGUAGE_NAME         = 0x08;
constexpr u32 MUI_MERGE_SYSTEM_FALLBACK = 0x10;
constexpr u32 MUI_MERGE_USER_FALLBACK   = 0x20;
constexpr u32 MUI_THREAD_LANGUAGES      = 0x40;
constexpr u32 MUI_CONSOLE_FILTER        = 0x100;
constexpr u32 MUI_COMPLEX_SCRIPT_FILTER = 0x200;
constexpr u32 MUI_FILTER_MASK =
    MUI_RESET_FILTERS | MUI_CONSOLE_FILTER | MUI_COMPLEX_SCRIPT_FILTER;
constexpr u32 MUI_FORMAT_MASK = MUI_LANGUAGE_ID | MUI_LANGUAGE_NAME;
constexpr u32 MUI_LIST_MASK =
    MUI_MERGE_SYSTEM_FALLBACK | MUI_MERGE_USER_FALLBACK | MUI_THREAD_LANGUAGES;
constexpr u32 kUserUiLanguage = 0x0409;

struct ThreadUiPreference {
    std::vector<u32> langids;
    u32 filter = 0;
};

struct ThreadUiKey {
    const void* manager = nullptr;
    u32 tid = 0;
    bool operator==(const ThreadUiKey& other) const {
        return manager == other.manager && tid == other.tid;
    }
};

struct ThreadUiKeyHash {
    usize operator()(const ThreadUiKey& key) const {
        return std::hash<const void*>{}(key.manager) ^
               (std::hash<u32>{}(key.tid) << 1);
    }
};

std::mutex g_thread_ui_mu;
std::unordered_map<ThreadUiKey, ThreadUiPreference, ThreadUiKeyHash> g_thread_ui;

constexpr u32 LCID_SUPPORTED       = 0x00000002;

bool locale_in_table(u32 locale) {
    for (const auto& known : kLocales) {
        if (known.lcid == locale) return true;
    }
    return false;
}

const char* locale_tag(u32 lcid) {
    for (const auto& known : kLocales) {
        if (known.lcid == lcid && known.tag[0] != '\0') return known.tag;
    }
    return nullptr;
}

bool parse_langid(std::string_view text, u32& out) {
    if (text.size() != 4) return false;
    u32 value = 0;
    for (char ch : text) {
        value <<= 4;
        if (ch >= '0' && ch <= '9') value |= static_cast<u32>(ch - '0');
        else if (ch >= 'a' && ch <= 'f') value |= static_cast<u32>(ch - 'a' + 10);
        else if (ch >= 'A' && ch <= 'F') value |= static_cast<u32>(ch - 'A' + 10);
        else return false;
    }
    out = value;
    return true;
}

bool forbidden_language_id(u32 id) {
    // Learn SetThreadPreferredUILanguages: these locale constants are not
    // language identifiers and must not appear in an MUI_LANGUAGE_ID list.
    return id == 0x0400u || id == 0x0800u || id == 0x0C00u ||
           id == 0x1000u || id == 0x1400u;
}

// LOCALE_SSCRIPTS and LOCALE_SCONSOLEFALLBACKNAME (winnls.h).
constexpr u32 kLocaleSScripts = 0x6C;
constexpr u32 kLocaleSConsoleFallbackName = 0x6E;

// The language subtag of a locale name ("sr-Latn-RS" -> "sr").
std::u16string_view language_subtag(std::u16string_view name) {
    return name.substr(0, std::min(name.find(u'-'), name.size()));
}

// Learn SetThreadPreferredUILanguages, MUI_CONSOLE_FILTER: languages "that
// cannot display properly in a console window with the current operating
// system settings" read back as their fallback. Measured on Windows 11
// (tools/oracle_probe/thread_ui_language_probe.expected, en-US system, x86
// and x64 alike) the console code page plays no part: a language stays when
// its LOCALE_SCONSOLEFALLBACKNAME is the same language (vi-VN, ar-SA, he-IL,
// th-TH and hi-IN name "en" and go) and every script it writes
// (LOCALE_SSCRIPTS) is one the system locale writes (ru, el, ja, zh, ko, ka
// and sr-Cyrl go; de, tr, pl, cs, az-Latn and sr-Latn stay).
bool console_displayable(u32 langid) {
    const auto name = nls_lcid_to_name(langid, /*allow_neutral=*/true);
    if (!name || name->empty()) return false;
    const auto loc = nls_resolve_name(*name);
    if (!loc) return false;
    const auto fallback = nls_locale_value(*loc, kLocaleSConsoleFallbackName, false, false);
    if (!fallback || !ascii_iequals(language_subtag(*fallback), language_subtag(*name))) {
        return false;
    }
    const auto scripts = nls_locale_value(*loc, kLocaleSScripts, false, false);
    const auto system_scripts =
        nls_locale_value(nls_system_default(), kLocaleSScripts, false, false);
    if (!scripts || !system_scripts) return false;
    // "Latn;" / "Hani;Hira;Jpan;Kana;": each code ends with ';', so a code
    // matches only a whole code of the system's list.
    std::u16string_view rest = *scripts;
    while (!rest.empty()) {
        const usize semi = rest.find(u';');
        const std::u16string_view code =
            semi == std::u16string_view::npos ? rest : rest.substr(0, semi + 1);
        if (system_scripts->find(code) == std::u16string::npos) return false;
        if (semi == std::u16string_view::npos) break;
        rest.remove_prefix(semi + 1);
    }
    return true;
}

std::string language_text(u32 lcid, bool id_format) {
    if (id_format) {
        char text[5];
        constexpr char kHex[] = "0123456789ABCDEF";
        text[0] = kHex[(lcid >> 12) & 0xF];
        text[1] = kHex[(lcid >> 8) & 0xF];
        text[2] = kHex[(lcid >> 4) & 0xF];
        text[3] = kHex[lcid & 0xF];
        text[4] = '\0';
        return text;
    }
    if (const char* tag = locale_tag(lcid)) return tag;
    // A language SetThreadUILanguage accepted outside the short table above
    // (en-GB, ar, de, ...): its LCIDToLocaleName name, which is ASCII.
    const auto name = nls_lcid_to_name(lcid, /*allow_neutral=*/true);
    if (!name) return "";
    return std::string(name->begin(), name->end());
}

ThreadUiKey thread_ui_key(const LocaleStringManager& mgr) {
    return ThreadUiKey{&mgr, ThreadManager::get_current_thread_id_static()};
}

ThreadUiPreference thread_ui_preference(const LocaleStringManager& mgr) {
    std::lock_guard lock(g_thread_ui_mu);
    const auto it = g_thread_ui.find(thread_ui_key(mgr));
    return it == g_thread_ui.end() ? ThreadUiPreference{} : it->second;
}

void store_thread_ui(const LocaleStringManager& mgr, ThreadUiPreference pref) {
    std::lock_guard lock(g_thread_ui_mu);
    const ThreadUiKey key = thread_ui_key(mgr);
    if (pref.langids.empty() && pref.filter == 0) g_thread_ui.erase(key);
    else g_thread_ui[key] = std::move(pref);
}

enum class TokenResult { Skip, Fail, Ok };

TokenResult resolve_language_token(std::string_view token, bool id_format, u32& lcid) {
    if (id_format) {
        u32 parsed = 0;
        if (!parse_langid(token, parsed)) return TokenResult::Skip;
        if (forbidden_language_id(parsed)) return TokenResult::Fail;
        if (!locale_in_table(parsed) || locale_tag(parsed) == nullptr) {
            return TokenResult::Skip;
        }
        lcid = parsed;
        return TokenResult::Ok;
    }
    for (const auto& known : kLocales) {
        if (known.tag[0] == '\0') continue;
        if (ascii_iequals(token, known.tag)) {
            lcid = known.lcid;
            return TokenResult::Ok;
        }
    }
    return TokenResult::Skip;
}

// Reads a double-NUL multi-string. An empty list (immediate NUL) is success
// with no tokens. A missing terminator or an unreadable address fails.
bool read_language_list(Marshaler& m, GuestAddr buffer,
                        std::vector<std::string>& tokens) {
    tokens.clear();
    if (buffer == 0) return false;
    std::string current;
    bool saw_nul = false;
    for (u32 i = 0; i < 2048; ++i) {
        const auto unit = m.read_u16(buffer + static_cast<GuestAddr>(i) * 2);
        if (unit.is_err()) return false;
        if (unit.value() == 0) {
            if (current.empty()) return true;
            tokens.push_back(std::move(current));
            current.clear();
            if (saw_nul) return true;
            saw_nul = true;
            continue;
        }
        saw_nul = false;
        // A non-ASCII name cannot match an installed tag. Keep the token so
        // it is skipped as an unknown language rather than failing the call.
        current.push_back(unit.value() > 0x7F ? '?' : static_cast<char>(unit.value()));
    }
    return false;
}

struct UiLanguageList {
    std::vector<std::string> texts;
};

UiLanguageList ui_languages_for(u32 flags, const ThreadUiPreference& pref) {
    UiLanguageList list;
    std::vector<u32> ids = pref.langids;
    const bool thread_only = (flags & MUI_THREAD_LANGUAGES) != 0;
    if (!thread_only) {
        bool have_user = false;
        for (u32 id : ids) {
            if (id == kUserUiLanguage) have_user = true;
        }
        if (!have_user) ids.push_back(kUserUiLanguage);
    }
    // The console filter reads a language the console cannot show as the
    // user UI language, the fallback Windows answers with on this system
    // (thread_ui_language_probe: ja, ru, ar after LangId 0 read 0409, the
    // thread-only list included).
    if (pref.filter == MUI_CONSOLE_FILTER) {
        for (u32& id : ids) {
            if (!console_displayable(id)) id = kUserUiLanguage;
        }
    }
    std::vector<u32> unique;
    for (u32 id : ids) {
        bool seen = false;
        for (u32 prior : unique) {
            if (prior == id) seen = true;
        }
        if (!seen) unique.push_back(id);
    }
    const bool id_format = (flags & MUI_LANGUAGE_ID) != 0;
    for (u32 id : unique) {
        const std::string text = language_text(id, id_format);
        if (!text.empty()) list.texts.push_back(text);
    }
    return list;
}

bool flags_ok_for_get(u32 flags) {
    if ((flags & ~(MUI_FORMAT_MASK | MUI_LIST_MASK)) != 0) return false;
    if ((flags & MUI_FORMAT_MASK) == MUI_FORMAT_MASK) return false;
    if ((flags & MUI_THREAD_LANGUAGES) != 0 &&
        (flags & (MUI_MERGE_USER_FALLBACK | MUI_MERGE_SYSTEM_FALLBACK)) != 0) {
        return false;
    }
    if ((flags & MUI_MERGE_SYSTEM_FALLBACK) != 0 &&
        (flags & MUI_MERGE_USER_FALLBACK) == 0) {
        return false;
    }
    return true;
}

u32 effective_get_flags(u32 flags) {
    u32 effective = flags;
    if ((effective & MUI_FORMAT_MASK) == 0) effective |= MUI_LANGUAGE_NAME;
    if ((effective & MUI_LIST_MASK) == 0) effective |= MUI_MERGE_USER_FALLBACK;
    return effective;
}

} // namespace

u32 LocaleStringManager::get_thread_locale() const {
    const u32 tid = ThreadManager::get_current_thread_id_static();
    std::lock_guard lock(m_thread_locale_mu);
    const auto it = m_thread_locales.find(tid);
    // A thread is born on the user default locale (GetUserDefaultLCID).
    return it == m_thread_locales.end() ? get_user_default_lcid() : it->second;
}

bool LocaleStringManager::set_thread_locale(u32 locale) {
    // winnt.h: LOCALE_USER_DEFAULT 0x0400, LOCALE_SYSTEM_DEFAULT 0x0800,
    // LOCALE_CUSTOM_DEFAULT 0x0C00, LOCALE_CUSTOM_UNSPECIFIED 0x1000,
    // LOCALE_CUSTOM_UI_DEFAULT 0x1400. winnls.h declares the return as BOOL.
    u32 resolved = locale;
    if (locale == 0x0400u) {
        resolved = get_user_default_lcid();
    } else if (locale == 0x0800u) {
        resolved = get_system_default_lcid();
    } else if (locale == 0x0C00u || locale == 0x1000u || locale == 0x1400u ||
               !nls_is_valid_locale(locale, LCID_SUPPORTED)) {
        return false;
    }
    const u32 tid = ThreadManager::get_current_thread_id_static();
    std::lock_guard lock(m_thread_locale_mu);
    m_thread_locales[tid] = resolved;
    return true;
}

u32 thread_ui_language(const LocaleStringManager& mgr) {
    // Learn GetThreadUILanguage: identical to the first language from
    // GetThreadPreferredUILanguages(MUI_MERGE_SYSTEM_FALLBACK |
    // MUI_MERGE_USER_FALLBACK | MUI_LANGUAGE_ID).
    const u32 flags = effective_get_flags(
        MUI_MERGE_SYSTEM_FALLBACK | MUI_MERGE_USER_FALLBACK | MUI_LANGUAGE_ID);
    const ThreadUiPreference pref = thread_ui_preference(mgr);
    const UiLanguageList list = ui_languages_for(flags, pref);
    if (list.texts.empty()) return kUserUiLanguage;
    u32 langid = kUserUiLanguage;
    (void)parse_langid(list.texts.front(), langid);
    return langid;
}

u32 set_thread_ui_language(const LocaleStringManager& mgr, u32 langid) {
    // Learn SetThreadUILanguage; the rows Learn leaves open are measured on
    // Windows 11 x86 and x64 (tools/oracle_probe/thread_ui_language_probe):
    //  - 0 is SetThreadPreferredUILanguages(MUI_CONSOLE_FILTER, NULL, NULL):
    //    the thread's list stays and is read through the console filter; the
    //    result is GetThreadUILanguage afterwards;
    //  - a known language (specific or neutral: 0409, 0809, 0009, 0001)
    //    becomes the thread's whole list and is returned as given, even when
    //    an earlier LangId 0 left the console filter on and the readers drop
    //    it ("ja-after-zero": ret 0411, GetThreadUILanguage 0409);
    //  - LOCALE_USER_DEFAULT, LOCALE_SYSTEM_DEFAULT, LOCALE_CUSTOM_DEFAULT,
    //    LOCALE_CUSTOM_UNSPECIFIED, LOCALE_CUSTOM_UI_DEFAULT and the invariant
    //    0x007F fail with ERROR_NOT_SUPPORTED; an identifier that names no
    //    language (0x1234, 0xFFFF) fails with ERROR_FILE_NOT_FOUND. A failure
    //    leaves the thread as it was and returns GetThreadUILanguage, which
    //    differs from the input;
    //  - success sets the last error to ERROR_SUCCESS.
    langid &= 0xFFFFu;
    ThreadUiPreference pref = thread_ui_preference(mgr);
    if (langid == 0) {
        pref.filter = MUI_CONSOLE_FILTER;
        store_thread_ui(mgr, std::move(pref));
        set_last_error(error_codes::ERROR_SUCCESS);
        return thread_ui_language(mgr);
    }
    if (forbidden_language_id(langid) || langid == 0x007Fu) {
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        return thread_ui_language(mgr);
    }
    const auto name = nls_lcid_to_name(langid, /*allow_neutral=*/true);
    if (!name || name->empty()) {
        set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
        return thread_ui_language(mgr);
    }
    pref.langids = {langid};
    store_thread_ui(mgr, std::move(pref));
    set_last_error(error_codes::ERROR_SUCCESS);
    return langid;
}

bool set_thread_preferred_ui_languages(const LocaleStringManager& mgr,
                                       Marshaler& m, u32 flags,
                                       GuestAddr languages,
                                       GuestAddr count_ptr) {
    if ((flags & ~(MUI_FORMAT_MASK | MUI_FILTER_MASK)) != 0 ||
        (flags & MUI_FORMAT_MASK) == MUI_FORMAT_MASK) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return false;
    }
    const u32 filters = flags & MUI_FILTER_MASK;
    const int filter_bits =
        ((filters & MUI_RESET_FILTERS) != 0 ? 1 : 0) +
        ((filters & MUI_CONSOLE_FILTER) != 0 ? 1 : 0) +
        ((filters & MUI_COMPLEX_SCRIPT_FILTER) != 0 ? 1 : 0);
    if (filter_bits > 1) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return false;
    }
    ThreadUiPreference pref = thread_ui_preference(mgr);
    if (filter_bits == 1) {
        // A filtering flag requires every other parameter to be NULL and
        // does not replace the stored language list.
        if (languages != 0 || count_ptr != 0 ||
            (flags & MUI_FORMAT_MASK) != 0) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            return false;
        }
        if ((filters & MUI_RESET_FILTERS) != 0) pref.filter = 0;
        else pref.filter = filters;
        store_thread_ui(mgr, std::move(pref));
        return true;
    }
    if (languages == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return false;
    }
    std::vector<std::string> tokens;
    if (!read_language_list(m, languages, tokens)) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return false;
    }
    const bool id_format = (flags & MUI_LANGUAGE_ID) != 0;
    std::vector<u32> stored;
    for (const std::string& token : tokens) {
        u32 lcid = 0;
        const TokenResult resolved = resolve_language_token(token, id_format, lcid);
        if (resolved == TokenResult::Fail) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            return false;
        }
        if (resolved != TokenResult::Ok) continue;
        bool seen = false;
        for (u32 prior : stored) {
            if (prior == lcid) seen = true;
        }
        if (!seen) stored.push_back(lcid);
        if (stored.size() == 5) break;
    }
    if (count_ptr != 0 &&
        m.write_u32(count_ptr, static_cast<u32>(stored.size())).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        return false;
    }
    pref.langids = std::move(stored);
    store_thread_ui(mgr, std::move(pref));
    return true;
}

bool get_thread_preferred_ui_languages(const LocaleStringManager& mgr,
                                       Marshaler& m, u32 flags,
                                       GuestAddr count_ptr, GuestAddr buffer,
                                       GuestAddr cch_ptr) {
    if (!flags_ok_for_get(flags) || count_ptr == 0 || cch_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return false;
    }
    const auto capacity = m.read_u32(cch_ptr);
    if (capacity.is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        return false;
    }
    const ThreadUiPreference pref = thread_ui_preference(mgr);
    const UiLanguageList list = ui_languages_for(effective_get_flags(flags), pref);
    u32 required = 1;
    for (const std::string& text : list.texts) {
        required += static_cast<u32>(text.size()) + 1;
    }
    if (m.write_u32(count_ptr, static_cast<u32>(list.texts.size())).is_err() ||
        m.write_u32(cch_ptr, required).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        return false;
    }
    if (buffer == 0) {
        if (capacity.value() != 0) {
            set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
            return false;
        }
        return true;
    }
    if (capacity.value() < required) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        return false;
    }
    GuestAddr cursor = buffer;
    for (const std::string& text : list.texts) {
        for (char ch : text) {
            if (m.write_u16(cursor, static_cast<u16>(ch)).is_err()) {
                set_last_error(error_codes::ERROR_NOACCESS);
                return false;
            }
            cursor += 2;
        }
        if (m.write_u16(cursor, 0).is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            return false;
        }
        cursor += 2;
    }
    if (m.write_u16(cursor, 0).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        return false;
    }
    return true;
}

u32 LocaleStringManager::is_valid_locale(u32 locale, u32 flags) const {
    // Windows: only 0, LCID_INSTALLED, or LCID_SUPPORTED alone are accepted.
    // INSTALLED|SUPPORTED, ALTERNATE_SORTS, and other bits → FALSE.
    // The measured IsValidLocale bitmap (windows_locale_inventory VALID).
    return nls_is_valid_locale(locale, flags) ? 1u : 0u;
}

// ---------------------------------------------------------------------------
// EnumSystemLocalesA/W / EnumSystemLocalesEx
// ---------------------------------------------------------------------------

namespace {

} // namespace

GuestAddr LocaleStringManager::ensure_enum_scratch(Marshaler& m) {
    // Per-thread scratch so concurrent EnumSystemLocales* callers do not
    // overwrite each other's locale strings (audit L7).
    thread_local GuestAddr tls_scratch = 0;
    // The address is only meaningful in the guest memory that mapped it.
    // Tests build a fresh GuestMemory per case on this same thread.
    if (tls_scratch != 0 && m.memory().is_mapped(tls_scratch, 2)) return tls_scratch;
    tls_scratch = 0;

    constexpr usize kSize = 0x1000;
    // Prefer a high user VA well clear of PE image / heap / oleaut scratch.
    // Offset by a thread-local salt so concurrent first-time maps do not collide.
    static std::atomic<u32> s_tls_slot{0};
    const u32 slot = s_tls_slot.fetch_add(1, std::memory_order_relaxed);
    constexpr GuestAddr kMin = 0x5A100000;
    const GuestAddr prefer = kMin + static_cast<GuestAddr>(slot) * 0x10000;
    GuestAddr base = m.memory().find_free_gap(prefer, kSize);
    if (base == 0) {
        base = m.memory().find_free_gap(kMin, kSize);
    }
    if (base == 0 ||
        m.memory().map_region(base, kSize, MemoryProtection::ReadWrite).is_err()) {
        VITREO_TRACE("[locale] EnumSystemLocales: failed to map scratch page\n");
        return 0;
    }
    tls_scratch = base;
    return base;
}

u32 LocaleStringManager::enum_system_locales(Marshaler& m, bool wide, GuestAddr callback, u32 flags) {
    // windows_locale_inventory ENUMW: the measured list for each flag value.
    if (callback == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return 0;
    }
    const auto list = nls_enum_locales_w(flags);
    if (!list) {
        set_last_error(error_codes::ERROR_INVALID_FLAGS);
        return 0;
    }
    if (!m_guest_call) {
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        return 0;
    }
    for (auto s : *list) {
        if (!nls_call_enum(m, *this, callback, wide, 0, s, {})) break;
    }
    return 1;
}

u32 LocaleStringManager::enum_system_language_groups(Marshaler& m, bool wide,
                                                     GuestAddr callback, u32 flags,
                                                     u64 lparam) {
    // Language group identifiers and their English names, as Windows reports
    // them (m1e_kernel32_probe lgrpw/lgrpa rows; Learn "Language Group
    // Identifiers"). The identifier string is the lower-case hex value.
    struct Group { u32 id; const char* name; };
    static constexpr Group kGroups[] = {
        {0x1, "Western Europe and United States"}, {0x2, "Central Europe"},
        {0x3, "Baltic"}, {0x4, "Greek"}, {0x5, "Cyrillic"}, {0x6, "Turkic"},
        {0x7, "Japanese"}, {0x8, "Korean"}, {0x9, "Traditional Chinese"},
        {0xa, "Simplified Chinese"}, {0xb, "Thai"}, {0xc, "Hebrew"},
        {0xd, "Arabic"}, {0xe, "Vietnamese"}, {0xf, "Indic"},
        {0x10, "Georgian"}, {0x11, "Armenian"},
    };
    constexpr u32 kLgrpidInstalled = 1;
    if (callback == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return 0;
    }
    if (flags > 2) {
        set_last_error(error_codes::ERROR_INVALID_FLAGS);
        return 0;
    }
    if (!m_guest_call) {
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        return 0;
    }
    const GuestAddr scratch = ensure_enum_scratch(m);
    if (scratch == 0) {
        set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }
    const bool is_64bit = m.cpu_is_64bit();
    const GuestAddr id_text = scratch;
    const GuestAddr name_text = scratch + 0x40;
    auto put = [&](GuestAddr at, std::string_view text) {
        for (usize i = 0; i <= text.size(); ++i) {
            const u8 c = i < text.size() ? static_cast<u8>(text[i]) : 0;
            if (wide) (void)m.memory().write_u16(at + i * 2, c);
            else (void)m.memory().write_u8(at + i, c);
        }
    };
    for (const Group& g : kGroups) {
        char hex[8];
        std::snprintf(hex, sizeof(hex), "%x", g.id);
        put(id_text, hex);
        put(name_text, g.name);
        const u64 args[5] = {g.id, id_text, name_text, kLgrpidInstalled, lparam};
        if (m_guest_call(callback, args, 5, is_64bit) == 0) break;
    }
    return 1;
}

u32 LocaleStringManager::enum_ui_languages(Marshaler& m, bool wide,
                                           GuestAddr callback, u32 flags,
                                           u64 lparam) {
    // Learn EnumUILanguages: format flags MUI_LANGUAGE_ID / MUI_LANGUAGE_NAME
    // (winnls.h 0x4 / 0x8) are mutually exclusive, ID is the default. The
    // filter flags (MUI_ALL_INSTALLED_LANGUAGES, MUI_LICENSED_LANGUAGES,
    // MUI_GROUP_POLICY) have no value in winnls.h; their bits were measured
    // by enum_ui_languages_probe (x86 and x64 identical):
    //   - NULL proc -> ERROR_INVALID_PARAMETER, checked before the flags;
    //   - any bit outside 0xFC -> ERROR_INVALID_FLAGS;
    //   - ID|NAME -> ERROR_INVALID_FLAGS;
    //   - more than one of 0x10/0x20/0x40 -> ERROR_INVALID_FLAGS
    //     (the mutually exclusive filters); 0x80 combines with any of them;
    //   - success returns TRUE and leaves the last error untouched.
    constexpr u32 kFormatMask = MUI_LANGUAGE_ID | MUI_LANGUAGE_NAME;
    constexpr u32 kExclusiveFilters = 0x10 | 0x20 | 0x40;
    constexpr u32 kValidFlags = kFormatMask | kExclusiveFilters | 0x80;
    if (callback == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return 0;
    }
    const u32 filters = flags & kExclusiveFilters;
    if ((flags & ~kValidFlags) != 0 || (flags & kFormatMask) == kFormatMask ||
        (filters & (filters - 1)) != 0) {
        set_last_error(error_codes::ERROR_INVALID_FLAGS);
        return 0;
    }
    if (!m_guest_call) {
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        return 0;
    }
    GuestAddr scratch = ensure_enum_scratch(m);
    if (scratch == 0) {
        set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }

    // Vitreo's installed UI languages are the ones its locale state reports:
    // the system default UI language and the user default UI language. Every
    // filter selects the same set because each of them is installed,
    // licensed and allowed by (absent) group policy.
    std::vector<u32> langs{get_system_default_ui_language()};
    if (get_user_default_ui_language() != langs.front()) {
        langs.push_back(get_user_default_ui_language());
    }
    const bool id_format = (flags & MUI_LANGUAGE_NAME) == 0;
    const bool is_64bit = m.cpu_is_64bit();
    for (u32 lang : langs) {
        const std::string text = language_text(lang, id_format);
        if (text.empty()) continue;
        for (usize i = 0; i <= text.size(); ++i) {
            const u8 ch = i < text.size() ? static_cast<u8>(text[i]) : 0;
            if (wide) {
                (void)m.memory().write_u16(scratch + static_cast<u64>(i) * 2, ch);
            } else {
                (void)m.memory().write_u8(scratch + i, ch);
            }
        }
        // BOOL CALLBACK UILANGUAGE_ENUMPROC(LPTSTR, LONG_PTR lParam);
        u64 args[2] = {static_cast<u64>(scratch),
                       is_64bit ? lparam : (lparam & 0xFFFFFFFFull)};
        // BOOL is 32 bits: the callback owns only EAX.
        if (static_cast<u32>(m_guest_call(callback, args, 2, is_64bit)) == 0) {
            return 1;
        }
    }
    return 1;
}

bool LocaleStringManager::is_valid_language_group(u32 group, u32 flags) noexcept {
    // winnls.h: LGRPID_WESTERN_EUROPE (1) .. LGRPID_ARMENIAN (0x11);
    // LGRPID_INSTALLED 1, LGRPID_SUPPORTED 2. Measured on Windows 11
    // (wine_staples_misc_probe "-- IsValidLanguageGroup"): each of the 17
    // groups is TRUE for dwFlags 0, LGRPID_INSTALLED and LGRPID_SUPPORTED (all
    // are installed, as EnumSystemLanguageGroups reports here); any other
    // dwFlags (both bits, 4, 0x80000000) or group is FALSE. The last error is
    // never set.
    constexpr u32 LGRPID_INSTALLED = 1;
    constexpr u32 LGRPID_SUPPORTED = 2;
    if (flags != 0 && flags != LGRPID_INSTALLED && flags != LGRPID_SUPPORTED) return false;
    return group >= 0x01 && group <= 0x11;
}

// ---------------------------------------------------------------------------
// FindStringOrdinal
// ---------------------------------------------------------------------------

i32 LocaleStringManager::find_string_ordinal(Marshaler& m, u32 flags,
                                              GuestAddr source_ptr, i32 cch_source,
                                              GuestAddr value_ptr, i32 cch_value,
                                              u32 ignore_case) const {
    constexpr u32 FIND_STARTSWITH = 0x00;
    constexpr u32 FIND_ENDSWITH   = 0x00200000;
    constexpr u32 FIND_FROMSTART  = 0x00400000;
    constexpr u32 FIND_FROMEND    = 0x00800000;

    if (source_ptr == 0 || value_ptr == 0) return -1;

    // Read source and value as UTF-16 code units
    auto& mem = m.memory();

    auto read_u16_string = [&](GuestAddr ptr, i32 cch) -> std::vector<u16> {
        std::vector<u16> result;
        if (cch < 0) {
            // null-terminated
            for (i32 i = 0; i < 65536; ++i) {
                auto r = mem.read_u16(ptr + static_cast<u64>(i) * 2);
                if (!r || r.value() == 0) break;
                result.push_back(static_cast<u16>(r.value()));
            }
        } else {
            result.reserve(static_cast<usize>(cch));
            for (i32 i = 0; i < cch; ++i) {
                auto r = mem.read_u16(ptr + static_cast<u64>(i) * 2);
                if (!r) break;
                result.push_back(static_cast<u16>(r.value()));
            }
        }
        return result;
    };

    auto source = read_u16_string(source_ptr, cch_source);
    auto value  = read_u16_string(value_ptr, cch_value);

    if (value.empty()) return -1;
    if (source.size() < value.size()) return -1;

    auto chars_equal = [ignore_case](u16 a, u16 b) -> bool {
        if (a == b) return true;
        if (ignore_case) {
            return static_cast<u16>(towlower(static_cast<wint_t>(a))) ==
                   static_cast<u16>(towlower(static_cast<wint_t>(b)));
        }
        return false;
    };

    auto match_at = [&](usize pos) -> bool {
        for (usize j = 0; j < value.size(); ++j) {
            if (!chars_equal(source[pos + j], value[j])) return false;
        }
        return true;
    };

    if (flags == FIND_STARTSWITH) {
        return match_at(0) ? 0 : -1;
    }
    if (flags == FIND_ENDSWITH) {
        usize pos = source.size() - value.size();
        return match_at(pos) ? static_cast<i32>(pos) : -1;
    }
    if (flags == FIND_FROMEND) {
        for (i32 i = static_cast<i32>(source.size() - value.size()); i >= 0; --i) {
            if (match_at(static_cast<usize>(i))) return i;
        }
        return -1;
    }
    // FIND_FROMSTART or default
    for (usize i = 0; i <= source.size() - value.size(); ++i) {
        if (match_at(i)) return static_cast<i32>(i);
    }
    return -1;
}

void LocaleStringManager::acquire_srw_lock_exclusive(GuestAddr lock) const {
    if (m_sync_manager) m_sync_manager->acquire_srw_lock_exclusive(lock);
}

void LocaleStringManager::release_srw_lock_exclusive(GuestAddr lock) const {
    if (m_sync_manager) m_sync_manager->release_srw_lock_exclusive(lock);
}

bool LocaleStringManager::try_acquire_srw_lock_exclusive(GuestAddr lock) const {
    if (m_sync_manager) return m_sync_manager->try_acquire_srw_lock_exclusive(lock);
    return true;
}

void LocaleStringManager::acquire_srw_lock_shared(GuestAddr lock) const {
    if (m_sync_manager) m_sync_manager->acquire_srw_lock_shared(lock);
}

bool LocaleStringManager::release_srw_lock_shared(GuestAddr lock) const {
    if (m_sync_manager) return m_sync_manager->release_srw_lock_shared(lock);
    return true;
}

bool LocaleStringManager::try_acquire_srw_lock_shared(GuestAddr lock) const {
    if (m_sync_manager) return m_sync_manager->try_acquire_srw_lock_shared(lock);
    return true;
}

void LocaleStringManager::wake_all_condition_variable(GuestAddr cv) const {
    if (m_sync_manager) m_sync_manager->wake_all_condition_variable(cv);
}

u32 LocaleStringManager::sleep_condition_variable_srw(GuestAddr cv, GuestAddr lock,
                                                      u32 ms, u32 flags) const {
    if (m_sync_manager) return m_sync_manager->sleep_condition_variable_srw(cv, lock, ms, flags) ? 1u : 0u;
    return 0;
}


} // namespace vitreo::winapi::kernel32
