// SPDX-License-Identifier: LGPL-2.1-only

/// @file nls_locale_db.cpp
/// @brief The Windows NLS locale database over the generated table
///        (nls_locale_table.inc): name and LCID resolution, constructed
///        locales, LCType and CALTYPE values, enumerations and maps.
///
/// Behaviour sources (winoracle, Windows 11, NLS 0x60502):
///   tools/oracle_probe/nls_locale_dump.c       -> tools/nls/windows_locale_inventory.txt
///   tools/oracle_probe/nls_locale_info_probe.c -> nls_locale_info_probe.expected
///   tools/oracle_probe/nls_calendar_probe.c    -> nls_calendar_probe.expected

#include "winapi/kernel32/locale/nls_locale_db.hpp"
#include "winapi/kernel32/locale/locale_string.hpp"
#include "winapi/kernel32/locale/nls_user_default.hpp"

#include "vitreo/case_fold.hpp"

#include <algorithm>
#include <mutex>
#include <string>
#include <cstdio>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline kernel32 {

namespace {

#include "winapi/kernel32/locale/nls_locale_table.inc"

using namespace nls_gen;

constexpr int kLocaleCount = static_cast<int>(sizeof(kLocales) / sizeof(kLocales[0]));
constexpr int kTypeCount = static_cast<int>(sizeof(kTypes) / sizeof(kTypes[0]));
constexpr int kInvariantRow = 0;  // the inventory lists "" first

// LCTypes (winnls.h)
constexpr u32 LOCALE_ILANGUAGE = 0x1;
constexpr u32 LOCALE_SLOCALIZEDDISPLAYNAME = 0x2;
constexpr u32 LOCALE_SCURRENCY = 0x14;
constexpr u32 LOCALE_SINTLSYMBOL = 0x15;
constexpr u32 LOCALE_SISO639LANGNAME = 0x59;
constexpr u32 LOCALE_SISO3166CTRYNAME = 0x5a;
constexpr u32 LOCALE_IGEOID = 0x5b;
constexpr u32 LOCALE_SNAME = 0x5c;
constexpr u32 LOCALE_SPARENT = 0x6d;
constexpr u32 LOCALE_INEUTRAL = 0x71;
constexpr u32 LOCALE_SENGLISHDISPLAYNAME = 0x72;
constexpr u32 LOCALE_SNATIVEDISPLAYNAME = 0x73;
constexpr u32 LOCALE_SSORTLOCALE = 0x7b;
constexpr u32 LOCALE_ICONSTRUCTEDLOCALE = 0x7d;
constexpr u32 LOCALE_SENGCURRNAME = 0x1007;
constexpr u32 LOCALE_SNATIVECURRNAME = 0x1008;
constexpr u32 LOCALE_SSORTNAME = 0x1013;
constexpr u32 LOCALE_IDEFAULTANSICODEPAGE = 0x1004;

constexpr u32 CAL_ITWODIGITYEARMAX = 0x30;

std::u16string_view str(u32 id) {
    const u32 r = kStrings[id];
    return std::u16string_view(kPool + (r >> 10), r & 0x3ffu);
}

/// Windows reads locale names ASCII case folded, with '_' and '-' alike.
std::u16string fold(std::u16string_view s) {
    std::u16string out(s);
    for (char16_t& c : out) c = c == u'_' ? u'-' : ascii_lower(c);
    return out;
}

const std::unordered_map<std::u16string, int>& name_index() {
    static const auto* idx = [] {
        auto* m = new std::unordered_map<std::u16string, int>();
        for (int i = 0; i < kLocaleCount; ++i) m->emplace(fold(str(kLocales[i].name)), i);
        return m;
    }();
    return *idx;
}

int type_column(u32 lctype) {
    static const auto* idx = [] {
        auto* m = new std::unordered_map<u32, int>();
        for (int i = 0; i < kTypeCount; ++i) m->emplace(kTypes[i], i);
        return m;
    }();
    const auto it = idx->find(lctype);
    return it == idx->end() ? -1 : it->second;
}

std::u16string_view row_value(int row, int col) {
    const u32 chunk = kLocales[row].chunks[col / kChunk];
    return str(kTypeChunk[chunk][col % kChunk]);
}

std::u16string_view row_type_value(int row, u32 lctype) {
    const int col = type_column(lctype);
    return col < 0 ? std::u16string_view{} : row_value(row, col);
}

const std::unordered_map<u64, u32>& genitive_index() {
    static const auto* idx = [] {
        auto* m = new std::unordered_map<u64, u32>();
        for (const Genitive& g : kGenitive) {
            if (g.row == 0xffff) break;
            m->emplace((static_cast<u64>(g.row) << 32) | g.type, g.str);
        }
        return m;
    }();
    return *idx;
}

int find_row(std::u16string_view name) {
    const auto& idx = name_index();
    const auto it = idx.find(fold(name));
    return it == idx.end() ? -1 : it->second;
}

std::vector<std::u16string_view> split_tags(std::u16string_view name) {
    std::vector<std::u16string_view> tags;
    usize start = 0;
    for (usize i = 0; i <= name.size(); ++i) {
        if (i == name.size() || name[i] == u'-' || name[i] == u'_') {
            tags.push_back(name.substr(start, i - start));
            start = i + 1;
        }
    }
    return tags;
}

bool all_alpha(std::u16string_view t) {
    return std::all_of(t.begin(), t.end(), [](char16_t c) { return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z'); });
}
bool all_digit(std::u16string_view t) {
    return std::all_of(t.begin(), t.end(), [](char16_t c) { return c >= u'0' && c <= u'9'; });
}

/// The region subtag of a well-formed name: 2 letters or 3 digits after the
/// language and an optional script ("" when there is none).
std::u16string region_subtag(std::u16string_view name) {
    const auto tags = split_tags(name);
    if (tags.empty() || tags[0].size() < 2) return {};
    usize i = 1;
    if (i < tags.size() && tags[i].size() == 4 && all_alpha(tags[i])) ++i;
    if (i < tags.size() && ((tags[i].size() == 2 && all_alpha(tags[i])) || (tags[i].size() == 3 && all_digit(tags[i])))) {
        return ascii_to_upper(tags[i]);
    }
    return {};
}

std::u16string language_subtag(std::u16string_view name) {
    const auto tags = split_tags(name);
    // a name without a language subtag (x-foo) reports "und"
    if (tags.empty() || tags[0].size() < 2) return u"und";
    return ascii_to_lower(tags[0]);
}

int geoid_of_region(std::u16string_view region) {
    for (const Geo& g : kGeo) {
        usize n = 0;
        while (n < 4 && g.region[n] != 0) ++n;
        if (n != region.size()) continue;
        bool eq = true;
        for (usize k = 0; k < n; ++k) eq = eq && static_cast<char16_t>(g.region[k]) == region[k];
        if (eq) return static_cast<int>(g.geoid);
    }
    return -1;
}

NlsLocale listed(int row) {
    NlsLocale l;
    l.row = row;
    l.name = std::u16string(str(kLocales[row].name));
    return l;
}

/// "Unknown Locale (<name>)": a constructed locale's display names
/// (nls_locale_info_probe GLX xx / en-ZZ / x-foo, types 0x2/0x72/0x73).
std::u16string unknown_display(std::u16string_view name) {
    return u"Unknown Locale (" + std::u16string(name) + u")";
}

std::u16string to_u16(std::string_view s) { return std::u16string(s.begin(), s.end()); }

}  // namespace

std::string_view nls_cldr_version() { return kCldrVersion; }

// ---------------------------------------------------------------------------
// Resolution
// ---------------------------------------------------------------------------

std::optional<NlsLocale> nls_resolve_name(std::u16string_view name) {
    if (name.empty()) return listed(kInvariantRow);
    if (fold(name) == u"!x-sys-default-locale") return nls_system_default();
    if (name.size() >= 85) return std::nullopt;   // LOCALE_NAME_MAX_LENGTH counts the NUL
    if (const int row = find_row(name); row >= 0) return listed(row);
    // The one script-qualified alias measured (nls_locale_info_probe GLX
    // zh-Hans-CN / zh_Hans_CN: SNAME zh-CN, SPARENT zh-Hans).
    if (fold(name) == u"zh-hans-cn") return listed(find_row(u"zh-CN"));
    // A name with a sort suffix answers only for a listed sort
    // (de-de_phonebook -> ERROR_INVALID_PARAMETER).
    if (name.find(u'_') != std::u16string_view::npos) {
        const auto pos = name.find(u'_');
        const auto rest = name.substr(pos + 1);
        const bool sort_like = rest.find(u'_') == std::u16string_view::npos && rest.find(u'-') == std::u16string_view::npos &&
                               rest.size() > 3;
        if (sort_like) return std::nullopt;
    }
    if (!locale_name_well_formed(name)) return std::nullopt;
    // Constructed: the data of the nearest listed ancestor (subtags removed
    // from the end), the invariant locale's when there is none.
    NlsLocale c;
    c.constructed = true;
    c.name = std::u16string(name);
    // The listed part of the name: everything before the first extension
    // singleton (x-, u-, a-...), then shorter prefixes. The parent
    // (LOCALE_SPARENT) is the name without its extensions, or without its
    // last subtag (nls_locale_info_probe GLX en-US-x-foo -> en-US,
    // ja-JP-u-ca-japanese -> ja-JP, en-Latn-US -> en-Latn, xx-YY -> xx).
    const auto tags = split_tags(name);
    usize core = tags.size();
    for (usize i = 0; i < tags.size(); ++i) {
        if (tags[i].size() == 1) {
            core = i;
            break;
        }
    }
    auto join = [&](usize n) {
        std::u16string out;
        for (usize i = 0; i < n; ++i) {
            if (i) out += u'-';
            out += tags[i];
        }
        return out;
    };
    c.parent = core < tags.size() ? join(core) : (tags.size() > 1 ? join(tags.size() - 1) : std::u16string());
    c.row = kInvariantRow;
    c.language_known = false;
    for (usize n = std::min(core, tags.size()); n > 0; --n) {
        if (const int r = find_row(join(n)); r >= 0) {
            c.row = r;
            c.language_known = true;
            break;
        }
    }
    const std::u16string region = region_subtag(name);
    c.region_known = !region.empty() && geoid_of_region(region) > 0 && c.row != kInvariantRow &&
                     !(kLocales[c.row].flags & 1);
    return c;
}

std::optional<NlsLocale> nls_resolve_lcid(u32 lcid) {
    switch (lcid) {
        case 0x0000:   // LOCALE_NEUTRAL
        case 0x0400:   // LOCALE_USER_DEFAULT
        case 0x0C00:   // LOCALE_CUSTOM_DEFAULT (nls_locale_info_probe GLW c00: en-US)
            return nls_user_default();
        case 0x0800:   // LOCALE_SYSTEM_DEFAULT
            return nls_system_default();
        case 0x1000: {
            // LOCALE_CUSTOM_UNSPECIFIED answers as the constructed locale
            // "xx" (nls_locale_info_probe GLW 1000: SNAME xx, ILANGUAGE 1000).
            return nls_resolve_name(u"xx");
        }
        case 0x1400:   // LOCALE_CUSTOM_UI_DEFAULT
            return std::nullopt;
        default:
            break;
    }
    const auto name = nls_lcid_to_name(lcid, false);
    if (!name) return std::nullopt;
    const int row = find_row(*name);
    if (row < 0) return std::nullopt;
    return listed(row);
}

namespace {

NlsLocaleRecord make_record(const NlsLocale& l) {
    NlsLocaleRecord r;
    const LocaleRow& row = kLocales[l.row];
    r.name = l.name;
    r.constructed = l.constructed;
    r.listed = !l.constructed;
    if (l.constructed) {
        r.lcid = 0x1000;
        r.sort_name = l.name;
        r.sort_id = 0;
        r.effective_id = 0x1000;
        r.sort_version_id = row.sortver;
        r.neutral = region_subtag(l.name).empty();
    } else {
        r.lcid = row.lcid;
        r.sort_name = std::u16string(row_type_value(l.row, LOCALE_SSORTLOCALE));
        r.sort_id = (row.lcid >> 16) & 0xF;
        r.effective_id = row.effid;
        r.sort_version_id = row.sortver;
        r.neutral = (row.flags & 1) != 0;
    }
    return r;
}

}  // namespace

std::optional<NlsLocaleRecord> nls_locale_record(std::u16string_view name) {
    const auto l = nls_resolve_name(name);
    if (!l) return std::nullopt;
    return make_record(*l);
}

std::optional<NlsLocaleRecord> nls_locale_record_lcid(u32 lcid) {
    const auto l = nls_resolve_lcid(lcid);
    if (!l) return std::nullopt;
    return make_record(*l);
}

// ---------------------------------------------------------------------------
// Values
// ---------------------------------------------------------------------------

bool nls_lctype_numeric(u32 lctype, bool* hex) {
    const int col = type_column(lctype);
    if (col < 0 || kTypeNumber[col] == 0) return false;
    if (hex) *hex = kTypeNumber[col] == 2;
    return true;
}

std::optional<std::u16string> nls_locale_value(const NlsLocale& loc, u32 lctype, bool genitive, bool user_override) {
    const int col = type_column(lctype);
    if (col < 0 || loc.row < 0) return std::nullopt;
    if (loc.constructed) {
        const bool no_region = region_subtag(loc.name).empty();
        switch (lctype) {
            case LOCALE_SNAME:
            case LOCALE_SSORTLOCALE:
                return loc.name;
            case LOCALE_ILANGUAGE:
                return std::u16string(u"1000");
            case LOCALE_ICONSTRUCTEDLOCALE:
                return std::u16string(u"1");
            case LOCALE_SLOCALIZEDDISPLAYNAME:
            case LOCALE_SENGLISHDISPLAYNAME:
            case LOCALE_SNATIVEDISPLAYNAME:
                return unknown_display(loc.name);
            case LOCALE_SPARENT:
                return loc.parent;
            case LOCALE_INEUTRAL:
                return std::u16string(no_region ? u"1" : u"0");
            case LOCALE_SSORTNAME:
                return std::u16string(u"Default");
            case LOCALE_SISO639LANGNAME:
                return language_subtag(loc.name);
            case LOCALE_SISO3166CTRYNAME: {
                const std::u16string r = region_subtag(loc.name);
                return r.empty() ? std::u16string(u"ZZ") : r;
            }
            case LOCALE_IGEOID: {
                const std::u16string r = region_subtag(loc.name);
                if (r.empty()) break;
                const int g = geoid_of_region(r);
                // An unknown region is World (39070, xx-YY / en-ZZ / fr-XX).
                return to_u16(std::to_string(g > 0 ? g : 39070));
            }
            case LOCALE_SCURRENCY:
            case LOCALE_SINTLSYMBOL:
            case LOCALE_SENGCURRNAME:
            case LOCALE_SNATIVECURRNAME:
                // Without a known region there is no currency: the
                // invariant locale's (en-ZZ, en-a-b: "¤").
                if (!loc.region_known) return std::u16string(row_value(kInvariantRow, col));
                break;
            default:
                break;
        }
    }
    if (user_override && !loc.constructed) {
        if (auto v = nls_user_override_value(loc.row, lctype)) return v;
    }
    if (genitive) {
        const auto& gi = genitive_index();
        const auto it = gi.find((static_cast<u64>(loc.row) << 32) | lctype);
        if (it != gi.end()) return std::u16string(str(it->second));
    }
    return std::u16string(row_value(loc.row, col));
}

u32 nls_locale_ansi_code_page(const NlsLocale& loc) {
    const auto v = row_type_value(loc.row, LOCALE_IDEFAULTANSICODEPAGE);
    u32 cp = 0;
    for (char16_t c : v) {
        if (c < u'0' || c > u'9') break;
        cp = cp * 10 + static_cast<u32>(c - u'0');
    }
    return cp;
}

// ---------------------------------------------------------------------------
// Calendars
// ---------------------------------------------------------------------------

namespace {

const CalRow* calendar_row(const NlsLocale& loc, u32 calid) {
    const LocaleRow& r = kLocales[loc.row];
    for (u16 i = 0; i < r.cal_count; ++i) {
        const CalRow& c = kCalRows[kLocaleCalendars[r.cal_first + i]];
        if (c.calid == calid) return &c;
    }
    return nullptr;
}

std::u16string_view cal_value(const CalRow& c, u32 cal_type) {
    const u32 idx = cal_type - 1;
    return str(kCalChunk[c.chunks[idx / kChunk]][idx % kChunk]);
}

std::vector<std::u16string> list_of(const ListRef& l) {
    std::vector<std::u16string> out;
    for (u32 i = 0; i < l.count; ++i) out.emplace_back(str(kLists[l.first + i]));
    return out;
}

/// TwoDigitYearMax of a calendar id (nls_calendar_probe GCI <L> <cal> 30:
/// every calendar id answers, those without a value 99).
u32 two_digit_year_max(u32 calid) {
    switch (calid) {
        case 1: case 2: case 9: case 10: case 11: case 12: case 13: return 2049;
        case 5: return 4382;
        case 6: case 23: return 1451;
        case 7: return 2592;
        case 8: return 5810;
        case 22: return 1429;
        default: return 99;
    }
}

}  // namespace

std::span<const u16> nls_locale_calendars(const NlsLocale& loc) {
    static thread_local std::vector<u16> ids;
    ids.clear();
    const LocaleRow& r = kLocales[loc.row];
    for (u16 i = 0; i < r.cal_count; ++i) ids.push_back(kCalRows[kLocaleCalendars[r.cal_first + i]].calid);
    return ids;
}

std::optional<std::u16string> nls_calendar_value(const NlsLocale& loc, u32 calid, u32 cal_type, bool genitive,
                                                 bool user_override) {
    if (cal_type == CAL_ITWODIGITYEARMAX && calid >= 1 && calid <= 23) {
        return to_u16(std::to_string(two_digit_year_max(calid)));
    }
    const CalRow* c = calendar_row(loc, calid);
    if (!c || cal_type < 1 || cal_type > 0x3d) return std::nullopt;
    if ((c->mask & (u64{1} << (cal_type - 1))) == 0) return std::nullopt;
    if (user_override) {
        if (auto v = nls_user_override_calendar_value(loc.row, calid, cal_type)) return v;
    }
    if (genitive && c->genitive.count) {
        const auto g = list_of(c->genitive);
        const std::u16string want = to_u16(std::to_string(cal_type));
        for (usize i = 0; i + 1 < g.size(); i += 2) {
            if (g[i] == want) return g[i + 1];
        }
    }
    return std::u16string(cal_value(*c, cal_type));
}

std::vector<std::u16string> nls_calendar_enum_values(const NlsLocale& loc, u32 calid, u32 cal_type, bool user_override) {
    const CalRow* c = calendar_row(loc, calid);
    if (!c) return {};
    // Empty values are not reported, nor a calendar's year offset 0
    // (nls_calendar_probe ECAL <L> 3 / 21 / 2e: nothing for Gregorian).
    auto nonempty = [](std::vector<std::u16string> v) {
        v.erase(std::remove_if(v.begin(), v.end(), [](const std::u16string& x) { return x.empty() || x == u"0"; }), v.end());
        return v;
    };
    switch (cal_type) {
        case 0x04: return list_of(c->lists[0]);   // CAL_SERASTRING
        case 0x39: return list_of(c->lists[1]);   // CAL_SABBREVERASTRING
        case 0x03: return nonempty(list_of(c->lists[2]));   // CAL_IYEAROFFSETRANGE
        case 0x05: return nls_date_formats(loc, calid, NlsDateList::Short, user_override);
        case 0x06: return nls_date_formats(loc, calid, NlsDateList::Long, user_override);
        case 0x2f: return nls_date_formats(loc, calid, NlsDateList::YearMonth, user_override);
        default: break;
    }
    if (auto v = nls_calendar_value(loc, calid, cal_type, false, user_override); v && !v->empty()) return {*v};
    return {};
}

std::vector<std::u16string> nls_date_formats(const NlsLocale& loc, u32 calid, NlsDateList which, bool user_override) {
    const CalRow* c = calendar_row(loc, calid);
    if (!c) return {};
    const int idx = which == NlsDateList::Short ? 3 : which == NlsDateList::Long ? 4 : which == NlsDateList::YearMonth ? 5 : 6;
    auto out = list_of(c->lists[idx]);
    if (user_override && calid == kCalRows[kLocaleCalendars[kLocales[loc.row].cal_first]].calid) {
        // The user's format leads the list (Windows enumerates the user
        // override first, then the locale's own formats).
        const u32 lctype = which == NlsDateList::Short ? 0x1f : which == NlsDateList::Long ? 0x20
                         : which == NlsDateList::YearMonth ? 0x1006 : 0x78;
        if (auto v = nls_user_override_value(loc.row, lctype)) {
            out.erase(std::remove(out.begin(), out.end(), *v), out.end());
            out.insert(out.begin(), *v);
        }
    }
    return out;
}

std::vector<std::u16string> nls_time_formats(const NlsLocale& loc, bool no_seconds, bool user_override) {
    const LocaleRow& r = kLocales[loc.row];
    auto out = list_of(no_seconds ? r.time_short : r.time_long);
    if (user_override) {
        if (auto v = nls_user_override_value(loc.row, no_seconds ? 0x79 : 0x1003)) {
            out.erase(std::remove(out.begin(), out.end(), *v), out.end());
            out.insert(out.begin(), *v);
        }
    }
    return out;
}

std::vector<NlsEra> nls_calendar_eras(const NlsLocale& loc, u32 calid) {
    const CalRow* c = calendar_row(loc, calid);
    if (!c) return {};
    const auto names = list_of(c->lists[0]);
    const auto abbrev = list_of(c->lists[1]);
    const auto starts = list_of(c->lists[7]);
    std::vector<NlsEra> eras;
    for (usize i = 0; i < starts.size() && i < names.size(); ++i) {
        NlsEra e{};
        int y = 0, m = 0, d = 0;
        std::string s(starts[i].begin(), starts[i].end());
        if (std::sscanf(s.c_str(), "%d %d %d", &y, &m, &d) != 3) continue;
        e.year = static_cast<u16>(y < 0 ? 0 : y);
        e.month = static_cast<u16>(m);
        e.day = static_cast<u16>(d);
        e.name = names[i];
        e.abbrev = i < abbrev.size() ? abbrev[i] : names[i];
        eras.push_back(std::move(e));
    }
    std::reverse(eras.begin(), eras.end());   // the table lists the newest first
    return eras;
}

// ---------------------------------------------------------------------------
// Enumerations and maps
// ---------------------------------------------------------------------------

std::vector<NlsEnumEntry> nls_enum_locales_ex(u32 select) {
    // LOCALE_WINDOWS 1, LOCALE_SUPPLEMENTAL 2, LOCALE_ALTERNATE_SORTS 4,
    // LOCALE_NEUTRALDATA 0x10, LOCALE_SPECIFICDATA 0x20; 0 = LOCALE_ALL. The
    // selection is the union of the sets the bits name
    // (windows_locale_inventory ENUMEX counts: 0x11/0x21/0x30 -> 913,
    // 5 -> 928). Windows has no supplemental locales.
    std::vector<NlsEnumEntry> out;
    for (int i = 0; i < kLocaleCount; ++i) {
        const LocaleRow& r = kLocales[i];
        const u32 cb = r.cbflags;
        if (cb == 0) continue;   // known by LCID / name only (qps-*, sr-*-CS)
        const bool alt = (cb & 4) != 0;
        const bool invariant = (r.flags & 2) != 0 && !alt;
        bool take = false;
        if (select == 0) take = true;
        if ((select & 1) && (cb & 1)) take = true;
        if ((select & 4) && alt) take = true;
        // The invariant locale reports LOCALE_SPECIFICDATA but is listed
        // with the neutral data, not with the specific.
        if ((select & 0x10) && ((cb & 0x10) || invariant)) take = true;
        if ((select & 0x20) && (cb & 0x20) && !invariant) take = true;
        if (take) out.push_back({str(r.name), cb});
    }
    return out;
}

std::optional<std::vector<std::u16string_view>> nls_enum_locales_w(u32 flags) {
    for (const EnumW& e : kEnumW) {
        if (e.flags != flags) continue;
        if (e.ret == 0) return std::nullopt;
        std::vector<std::u16string_view> out;
        for (u32 i = 0; i < e.count; ++i) out.push_back(str(kEnumWStrings[e.first + i]));
        return out;
    }
    // Flag values the measurement did not cover: LCID_INSTALLED (1),
    // LCID_SUPPORTED (2) and LCID_ALTERNATE_SORTS (4) combine; any other
    // bit fails (ENUMW 8 / 0x10: ERROR_INVALID_FLAGS).
    return std::nullopt;
}

bool nls_is_valid_locale(u32 lcid, u32 flags) {
    // bit k of the mask = IsValidLocale(lcid, {0,1,2,3,4,8}[k])
    int bit = -1;
    switch (flags) {
        case 0: bit = 0; break;
        case 1: bit = 1; break;
        case 2: bit = 2; break;
        case 3: bit = 3; break;
        case 4: bit = 4; break;
        case 8: bit = 5; break;
        default: return false;
    }
    const auto it = std::lower_bound(std::begin(kValid), std::end(kValid), lcid,
                                     [](const Valid& v, u32 l) { return v.lcid < l; });
    return it != std::end(kValid) && it->lcid == lcid && ((it->mask >> bit) & 1) != 0;
}

std::optional<std::u16string> nls_lcid_to_name(u32 lcid, bool allow_neutral) {
    const u32 want = allow_neutral ? 0x08000000u : 0u;
    auto it = std::lower_bound(std::begin(kL2N), std::end(kL2N), lcid,
                               [](const L2N& e, u32 l) { return e.lcid < l; });
    for (; it != std::end(kL2N) && it->lcid == lcid; ++it) {
        if (it->flags == want) return std::u16string(str(it->name));
    }
    // LCIDToLocaleName(0x7f) is the invariant "" (L2NODD 7f: ret 1).
    if (lcid == 0x7f) return std::u16string();
    return std::nullopt;
}

u32 nls_name_to_lcid(std::u16string_view name, bool allow_neutral, u32* err) {
    const auto loc = nls_resolve_name(name);
    if (!loc) {
        if (err) *err = 0x57;
        return 0;
    }
    if (loc->constructed) return 0x1000;
    const LocaleRow& r = kLocales[loc->row];
    return allow_neutral ? r.nlcid : r.lcid;
}

std::optional<std::u16string> nls_resolve_locale_name(std::u16string_view name) {
    // nls_calendar_probe RESOLVE: leading/trailing spaces fail; empty
    // subtags are dropped ("en-", "en--US"); a sort suffix is removed; the
    // name, then shorter prefixes, are looked up and a neutral answers with
    // the specific locale it stands for; nothing (invariant, x-*, unknown)
    // resolves to "".
    for (char16_t c : name) {
        if (c == u' ' || c == u'\t') return std::nullopt;
    }
    if (fold(name) == u"!x-sys-default-locale") return nls_system_default().name;
    std::u16string base(name.substr(0, name.find(u'_')));
    std::vector<std::u16string> tags;
    for (auto t : split_tags(base)) {
        if (!t.empty()) tags.emplace_back(t);
    }
    if (!base.empty() && (base[0] == u'-' || base[0] == u'_')) return std::u16string();
    while (!tags.empty()) {
        std::u16string cand;
        for (usize i = 0; i < tags.size(); ++i) {
            if (i) cand += u'-';
            cand += tags[i];
        }
        int row = find_row(cand);
        if (row < 0 && fold(cand) == u"zh-hans-cn") row = find_row(u"zh-CN");
        if (row >= 0 && row != kInvariantRow) {
            const LocaleRow& r = kLocales[row];
            if (r.flags & 2) return std::u16string();
            if (r.flags & 1) {
                // A neutral answers with the specific locale whose data it has.
                return std::u16string(str(kLocales[r.data].name));
            }
            return std::u16string(str(r.name));
        }
        tags.pop_back();
    }
    return std::u16string();
}

}  // namespace vitreo::winapi::kernel32
