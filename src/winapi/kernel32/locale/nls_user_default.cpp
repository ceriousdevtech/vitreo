// SPDX-License-Identifier: LGPL-2.1-only

/// @file nls_user_default.cpp
/// @brief User default / system default locale and the host user overrides.
///
/// The user default locale follows the host locale (CFLocaleCopyCurrent:
/// language, script, region), mapped to the Windows locale of that name, then
/// of language-region, then the language's neutral's specific locale, then
/// en-US. The system default locale ("language for non-Unicode programs")
/// stays en-US: Vitreo's CP_ACP / CP_OEMCP are 1252 / 437
/// (codepage::ansi_code_page), which is en-US's system locale, and the two
/// must agree.

#include "winapi/kernel32/locale/nls_user_default.hpp"
#include "winapi/kernel32/locale/nls_locale_db.hpp"

#include <CoreFoundation/CoreFoundation.h>

#include <algorithm>
#include <cwctype>
#include <mutex>
#include <string>
#include <unordered_map>

namespace vitreo::winapi::inline kernel32 {

namespace {

std::u16string from_cf(CFStringRef s) {
    if (!s) return {};
    const CFIndex n = CFStringGetLength(s);
    std::u16string out(static_cast<usize>(n), u'\0');
    CFStringGetCharacters(s, CFRangeMake(0, n), reinterpret_cast<UniChar*>(out.data()));
    return out;
}

bool is_letter(char16_t c) {
    if ((c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z')) return true;
    if (c < 0x80) return false;
    // Non-ASCII letters (any script): CFCharacterSet letters.
    static CFCharacterSetRef letters = CFCharacterSetGetPredefined(kCFCharacterSetLetter);
    return CFCharacterSetIsCharacterMember(letters, c);
}

bool is_space(char16_t c) { return c == u' ' || c == 0x00a0 || c == 0x202f || c == u'\t'; }

}  // namespace

std::u16string nls_cldr_to_windows_picture(std::u16string_view pat, bool force_year4) {
    struct Tok { char kind; std::u16string v; };   // f field, l literal, d dropped
    std::vector<Tok> toks;
    usize i = 0;
    const usize n = pat.size();
    while (i < n) {
        const char16_t c = pat[i];
        if (c == u'\'') {
            usize j = i + 1;
            std::u16string lit;
            while (j < n) {
                if (pat[j] == u'\'') {
                    if (j + 1 < n && pat[j + 1] == u'\'') { lit += u'\''; j += 2; continue; }
                    break;
                }
                lit += pat[j++];
            }
            if (j == i + 1) lit = u"'";
            if (!toks.empty() && toks.back().kind == 'l') toks.back().v += lit;
            else toks.push_back({'l', lit});
            i = j + 1;
            continue;
        }
        if ((c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z')) {
            usize j = i;
            while (j < n && pat[j] == c) ++j;
            const usize k = j - i;
            std::u16string w;
            switch (c) {
                case u'G': w = u"gg"; break;
                case u'y': case u'Y': case u'u':
                    w = (k == 2 && !force_year4) ? u"yy" : u"yyyy"; break;
                case u'M': case u'L': w = k <= 4 ? std::u16string(k, u'M') : u"MMM"; break;
                case u'd': w = std::u16string(std::min<usize>(k, 2), u'd'); break;
                case u'E': w = k == 4 ? u"dddd" : u"ddd"; break;
                case u'e': case u'c': if (k > 2) w = k == 4 ? u"dddd" : u"ddd"; break;
                case u'a': case u'b': case u'B': w = u"tt"; break;
                case u'h': case u'K': w = std::u16string(std::min<usize>(k, 2), u'h'); break;
                case u'H': case u'k': w = std::u16string(std::min<usize>(k, 2), u'H'); break;
                case u'm': w = std::u16string(std::min<usize>(k, 2), u'm'); break;
                case u's': w = std::u16string(std::min<usize>(k, 2), u's'); break;
                default: break;
            }
            toks.push_back({w.empty() ? 'd' : 'f', w});
            i = j;
            continue;
        }
        if (!toks.empty() && toks.back().kind == 'l') toks.back().v += c;
        else toks.push_back({'l', std::u16string(1, c)});
        ++i;
    }
    std::vector<Tok> res;
    for (auto& t : toks) {
        if (t.kind == 'd') {
            if (!res.empty() && res.back().kind == 'l') {
                auto& v = res.back().v;
                while (!v.empty() && is_space(v.back())) v.pop_back();
                if (v.empty()) res.pop_back();
            }
            continue;
        }
        res.push_back(t);
    }
    auto blank = [](const std::u16string& v) {
        return std::all_of(v.begin(), v.end(), [](char16_t c) { return is_space(c); });
    };
    while (!res.empty() && res.back().kind == 'l' && blank(res.back().v)) res.pop_back();
    while (!res.empty() && res.front().kind == 'l' && blank(res.front().v)) res.erase(res.begin());
    std::u16string out;
    for (auto& t : res) {
        if (t.kind == 'f') { out += t.v; continue; }
        std::u16string s;
        for (char16_t c : t.v) {
            if (c != 0x200e && c != 0x200f && c != 0x061c) s += c;
        }
        const bool quote = std::any_of(s.begin(), s.end(), [](char16_t c) { return is_letter(c) || c == u'\''; });
        if (!quote) { out += s; continue; }
        usize a = 0, b = s.size();
        while (a < b && is_space(s[a])) ++a;
        while (b > a && is_space(s[b - 1])) --b;
        out += s.substr(0, a);
        out += u'\'';
        for (usize k = a; k < b; ++k) {
            if (s[k] == u'\'') out += u"''";
            else out += s[k];
        }
        out += u'\'';
        out += s.substr(b);
    }
    return out;
}

namespace {

struct UserDefaults {
    NlsLocale user;
    NlsLocale system;
    std::unordered_map<u32, std::u16string> overrides;
};

std::mutex g_mu;
UserDefaults* g_state = nullptr;

NlsLocale pick_user_locale(CFLocaleRef loc) {
    auto get = [&](CFStringRef key) {
        return from_cf(static_cast<CFStringRef>(CFLocaleGetValue(loc, key)));
    };
    const std::u16string lang = get(kCFLocaleLanguageCode);
    const std::u16string script = get(kCFLocaleScriptCode);
    const std::u16string region = get(kCFLocaleCountryCode);
    std::vector<std::u16string> cands;
    if (!lang.empty()) {
        if (!script.empty() && !region.empty()) cands.push_back(lang + u"-" + script + u"-" + region);
        if (!region.empty()) cands.push_back(lang + u"-" + region);
        if (!script.empty()) cands.push_back(lang + u"-" + script);
    }
    for (const auto& c : cands) {
        if (auto r = nls_locale_record(c); r && r->listed && !r->neutral) return *nls_resolve_name(c);
    }
    if (!lang.empty()) {
        if (auto res = nls_resolve_locale_name(lang); res && !res->empty()) return *nls_resolve_name(*res);
    }
    return *nls_resolve_name(u"en-US");
}

std::u16string digits_of(int v) {
    std::string s = std::to_string(v);
    return std::u16string(s.begin(), s.end());
}

/// Derived LCTypes Windows keeps in step with a picture the user set
/// (Region settings writes iDate/iTime/... with sShortDate/sTimeFormat).
void derive_from_short_date(std::unordered_map<u32, std::u16string>& o, const std::u16string& pic) {
    std::u16string order;
    usize dlen = 0, mlen = 0;
    bool year4 = false;
    std::u16string sep;
    for (usize i = 0; i < pic.size();) {
        const char16_t c = pic[i];
        if (c == u'\'') {
            usize j = pic.find(u'\'', i + 1);
            i = j == std::u16string::npos ? pic.size() : j + 1;
            continue;
        }
        if (c == u'd' || c == u'M' || c == u'y') {
            usize j = i;
            while (j < pic.size() && pic[j] == c) ++j;
            const usize k = j - i;
            if (order.find(c) == std::u16string::npos && !(c == u'd' && k > 2)) order += c;
            if (c == u'd' && k <= 2 && dlen == 0) dlen = k;
            if (c == u'M' && mlen == 0) mlen = k;
            if (c == u'y' && k >= 4) year4 = true;
            if (sep.empty() && j < pic.size() && pic[j] != u'\'' && pic[j] != u'd' && pic[j] != u'M' && pic[j] != u'y') {
                sep = std::u16string(1, pic[j]);
            }
            i = j;
            continue;
        }
        ++i;
    }
    o[0x21] = order.empty() || order[0] == u'M' ? u"0" : order[0] == u'd' ? u"1" : u"2";
    o[0x24] = year4 ? u"1" : u"0";
    o[0x26] = dlen == 2 ? u"1" : u"0";
    o[0x27] = mlen == 2 ? u"1" : u"0";
    if (!sep.empty()) o[0x1d] = sep;
}

void derive_from_time(std::unordered_map<u32, std::u16string>& o, const std::u16string& pic) {
    usize hlen = 0;
    bool h24 = false;
    bool marker_first = false;
    bool seen_field = false;
    for (usize i = 0; i < pic.size(); ++i) {
        const char16_t c = pic[i];
        if (c == u'\'') {
            usize j = pic.find(u'\'', i + 1);
            if (j == std::u16string::npos) break;
            i = j;
            continue;
        }
        if (c == u't' && !seen_field) marker_first = true;
        if (c == u'h' || c == u'H') {
            if (hlen == 0) {
                h24 = c == u'H';
                usize j = i;
                while (j < pic.size() && pic[j] == c) ++j;
                hlen = j - i;
                if (j < pic.size() && pic[j] != u'm' && pic[j] != u'\'') o[0x1e] = std::u16string(1, pic[j]);
            }
            seen_field = true;
        }
        if (c == u'm' || c == u's') seen_field = true;
    }
    o[0x23] = h24 ? u"1" : u"0";
    o[0x25] = hlen == 2 ? u"1" : u"0";
    o[0x1005] = marker_first ? u"1" : u"0";
}

std::u16string to_24h(const std::u16string& pic) {
    std::u16string out;
    for (usize i = 0; i < pic.size(); ++i) {
        const char16_t c = pic[i];
        if (c == u'\'') {
            usize j = pic.find(u'\'', i + 1);
            if (j == std::u16string::npos) j = pic.size() - 1;
            out += pic.substr(i, j - i + 1);
            i = j;
            continue;
        }
        if (c == u't') continue;
        out += c == u'h' ? u'H' : c;
    }
    while (!out.empty() && (out.back() == u' ' || out.back() == 0x202f)) out.pop_back();
    while (!out.empty() && (out.front() == u' ' || out.front() == 0x202f)) out.erase(out.begin());
    return out;
}

std::u16string to_12h(const std::u16string& pic) {
    if (pic.find(u't') != std::u16string::npos) return pic;
    std::u16string out = pic;
    for (auto& c : out) {
        if (c == u'H') c = u'h';
    }
    return out + u" tt";
}

std::unordered_map<u32, std::u16string> host_overrides(const NlsLocale& user) {
    std::unordered_map<u32, std::u16string> o;
    auto pref = [](const char* key) {
        CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
        CFPropertyListRef v = CFPreferencesCopyAppValue(k, kCFPreferencesAnyApplication);
        CFRelease(k);
        return v;
    };
    auto dict_string = [](CFPropertyListRef d, const char* key) -> std::u16string {
        if (!d || CFGetTypeID(d) != CFDictionaryGetTypeID()) return {};
        CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
        const void* v = CFDictionaryGetValue(static_cast<CFDictionaryRef>(d), k);
        CFRelease(k);
        if (!v || CFGetTypeID(v) != CFStringGetTypeID()) return {};
        return from_cf(static_cast<CFStringRef>(v));
    };
    // UNumberFormatSymbol indices (ICU unum.h): 0 decimal, 1 grouping,
    // 6 minus, 10 monetary decimal, 17 monetary grouping.
    if (CFPropertyListRef sym = pref("AppleICUNumberSymbols")) {
        if (auto v = dict_string(sym, "0"); !v.empty()) o[0x0e] = v;
        if (auto v = dict_string(sym, "1"); !v.empty()) o[0x0f] = v;
        if (auto v = dict_string(sym, "6"); !v.empty()) o[0x51] = v;
        if (auto v = dict_string(sym, "10"); !v.empty()) o[0x16] = v;
        if (auto v = dict_string(sym, "17"); !v.empty()) o[0x17] = v;
        CFRelease(sym);
    }
    // UDateFormatStyle keys: "1" short, "2" medium, "3" long, "4" full.
    if (CFPropertyListRef df = pref("AppleICUDateFormatStrings")) {
        if (auto v = dict_string(df, "1"); !v.empty()) {
            o[0x1f] = nls_cldr_to_windows_picture(v, true);
            derive_from_short_date(o, o[0x1f]);
        }
        if (auto v = dict_string(df, "4"); !v.empty()) {
            o[0x20] = nls_cldr_to_windows_picture(v, false);
        }
        CFRelease(df);
    }
    if (CFPropertyListRef tf = pref("AppleICUTimeFormatStrings")) {
        if (auto v = dict_string(tf, "1"); !v.empty()) o[0x79] = nls_cldr_to_windows_picture(v, false);
        if (auto v = dict_string(tf, "2"); !v.empty()) o[0x1003] = nls_cldr_to_windows_picture(v, false);
        CFRelease(tf);
    }
    auto pref_bool = [&](const char* key) -> int {
        CFPropertyListRef v = pref(key);
        if (!v) return -1;
        int r = -1;
        if (CFGetTypeID(v) == CFBooleanGetTypeID()) r = CFBooleanGetValue(static_cast<CFBooleanRef>(v)) ? 1 : 0;
        CFRelease(v);
        return r;
    };
    const int force24 = pref_bool("AppleICUForce24HourTime");
    const int force12 = pref_bool("AppleICUForce12HourTime");
    if (force24 == 1 || force12 == 1) {
        for (u32 t : {0x1003u, 0x79u}) {
            auto base = o.count(t) ? o[t] : nls_locale_value(user, t, false, false).value_or(u"");
            o[t] = force24 == 1 ? to_24h(base) : to_12h(base);
        }
    }
    if (o.count(0x1003)) derive_from_time(o, o[0x1003]);
    if (CFPropertyListRef fw = pref("AppleFirstWeekday")) {
        if (CFGetTypeID(fw) == CFDictionaryGetTypeID()) {
            const void* g = CFDictionaryGetValue(static_cast<CFDictionaryRef>(fw), CFSTR("gregorian"));
            int day = 0;
            if (g && CFGetTypeID(g) == CFNumberGetTypeID() && CFNumberGetValue(static_cast<CFNumberRef>(g), kCFNumberIntType, &day) &&
                day >= 1 && day <= 7) {
                o[0x100c] = digits_of((day + 5) % 7);   // 1 = Sunday -> Windows 6
            }
        }
        CFRelease(fw);
    }
    if (CFPropertyListRef mu = pref("AppleMeasurementUnits")) {
        if (CFGetTypeID(mu) == CFStringGetTypeID()) {
            const std::u16string v = from_cf(static_cast<CFStringRef>(mu));
            if (v == u"Inches") o[0x0d] = u"1";
            if (v == u"Centimeters") o[0x0d] = u"0";
        }
        CFRelease(mu);
    }
    return o;
}

UserDefaults& state() {
    std::lock_guard lock(g_mu);
    if (!g_state) {
        auto* s = new UserDefaults();
        CFLocaleRef loc = CFLocaleCopyCurrent();
        s->user = loc ? pick_user_locale(loc) : *nls_resolve_name(u"en-US");
        if (loc) CFRelease(loc);
        s->system = *nls_resolve_name(u"en-US");
        s->overrides = host_overrides(s->user);
        g_state = s;
    }
    return *g_state;
}

}  // namespace

const NlsLocale& nls_user_default() { return state().user; }
const NlsLocale& nls_system_default() { return state().system; }

bool nls_is_user_default(const NlsLocale& loc) {
    const auto& s = state();
    return !loc.constructed && loc.row == s.user.row;
}

std::optional<std::u16string> nls_user_override_value(int row, u32 lctype) {
    auto& s = state();
    if (row != s.user.row) return std::nullopt;
    const auto it = s.overrides.find(lctype);
    if (it == s.overrides.end()) return std::nullopt;
    return it->second;
}

std::optional<std::u16string> nls_user_override_calendar_value(int row, u32 calid, u32 cal_type) {
    auto& s = state();
    if (row != s.user.row) return std::nullopt;
    const auto cals = nls_locale_calendars(s.user);
    if (cals.empty() || cals[0] != calid) return std::nullopt;
    u32 lctype = 0;
    switch (cal_type) {
        case 0x05: lctype = 0x1f; break;     // CAL_SSHORTDATE
        case 0x06: lctype = 0x20; break;     // CAL_SLONGDATE
        case 0x2f: lctype = 0x1006; break;   // CAL_SYEARMONTH
        case 0x38: lctype = 0x78; break;     // CAL_SMONTHDAY
        default: return std::nullopt;
    }
    const auto it = s.overrides.find(lctype);
    if (it == s.overrides.end()) return std::nullopt;
    return it->second;
}

void nls_set_user_default_for_testing(std::u16string_view name, std::vector<std::pair<u32, std::u16string>> overrides) {
    if (name.empty()) {
        std::lock_guard lock(g_mu);
        delete g_state;
        g_state = nullptr;
        return;
    }
    auto loc = nls_resolve_name(name);
    if (!loc) return;
    auto* s = new UserDefaults();
    s->user = *loc;
    s->system = *nls_resolve_name(u"en-US");
    for (auto& [t, v] : overrides) s->overrides[t] = std::move(v);
    std::lock_guard lock(g_mu);
    delete g_state;
    g_state = s;
}

}  // namespace vitreo::winapi::kernel32
