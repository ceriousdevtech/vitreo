// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/system/sysprog/cmd/cmd_text.hpp"

namespace vitreo::winapi::sysprog::cmd {

Str S(std::string_view ascii) {
    Str out;
    out.reserve(ascii.size());
    for (const char c : ascii) out.push_back(static_cast<char16_t>(static_cast<unsigned char>(c)));
    return out;
}

std::string narrow(const Str& text) {
    std::string out;
    for (const char16_t c : text) {
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
        } else if (c < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (c >> 6)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (c >> 12)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

char16_t lower(char16_t c) {
    if (c >= u'A' && c <= u'Z') return static_cast<char16_t>(c + 32);
    if ((c >= 0xC0 && c <= 0xDE && c != 0xD7)) return static_cast<char16_t>(c + 32);
    return c;
}

char16_t upper(char16_t c) {
    if (c >= u'a' && c <= u'z') return static_cast<char16_t>(c - 32);
    if ((c >= 0xE0 && c <= 0xFE && c != 0xF7)) return static_cast<char16_t>(c - 32);
    return c;
}

Str to_lower(Str text) {
    for (auto& c : text) c = lower(c);
    return text;
}

Str to_upper(Str text) {
    for (auto& c : text) c = upper(c);
    return text;
}

bool iequals(const Str& a, const Str& b) {
    if (a.size() != b.size()) return false;
    for (usize i = 0; i < a.size(); ++i)
        if (upper(a[i]) != upper(b[i])) return false;
    return true;
}

bool istarts_with(const Str& text, const Str& prefix) {
    return text.size() >= prefix.size() && iequals(text.substr(0, prefix.size()), prefix);
}

bool iends_with(const Str& text, const Str& suffix) {
    return text.size() >= suffix.size() && iequals(text.substr(text.size() - suffix.size()), suffix);
}

bool is_delim(char16_t c) {
    return c == u' ' || c == u'\t' || c == u';' || c == u',' || c == u'=' || c == 0x0B || c == 0x0C || c == 0xFF;
}

bool is_blank(char16_t c) { return c == u' ' || c == u'\t'; }

Str trim_blanks(const Str& text) {
    usize b = 0, e = text.size();
    while (b < e && is_blank(text[b])) ++b;
    while (e > b && is_blank(text[e - 1])) --e;
    return text.substr(b, e - b);
}

Str trim_delims_left(const Str& text) {
    usize b = 0;
    while (b < text.size() && is_delim(text[b])) ++b;
    return text.substr(b);
}

Str trim_right_blanks(const Str& text) {
    usize e = text.size();
    while (e > 0 && is_blank(text[e - 1])) --e;
    return text.substr(0, e);
}

Str strip_quotes(const Str& text) {
    Str out;
    for (const char16_t c : text)
        if (c != u'"') out.push_back(c);
    return out;
}

Str unquote(const Str& text) {
    if (text.empty() || text[0] != u'"') return text;
    Str out = text.substr(1);
    if (!out.empty() && out.back() == u'"') out.pop_back();
    return out;
}

std::optional<i64> parse_number(const Str& text) {
    usize i = 0;
    bool neg = false;
    if (i < text.size() && (text[i] == u'-' || text[i] == u'+')) {
        neg = text[i] == u'-';
        ++i;
    }
    if (i >= text.size()) return std::nullopt;
    u32 base = 10;
    if (text[i] == u'0' && i + 1 < text.size() && (text[i + 1] == u'x' || text[i + 1] == u'X')) {
        base = 16;
        i += 2;
        if (i >= text.size()) return std::nullopt;
    } else if (text[i] == u'0' && i + 1 < text.size()) {
        base = 8;
        ++i;
    }
    u64 value = 0;
    for (; i < text.size(); ++i) {
        const char16_t c = text[i];
        u32 d = 0;
        if (c >= u'0' && c <= u'9') d = c - u'0';
        else if (c >= u'a' && c <= u'f') d = c - u'a' + 10;
        else if (c >= u'A' && c <= u'F') d = c - u'A' + 10;
        else return std::nullopt;
        if (d >= base) return std::nullopt;
        value = value * base + d;
        if (value > 0xFFFFFFFFFFFFull) value = 0xFFFFFFFFFFFFull;
    }
    const i64 v = static_cast<i64>(value);
    return neg ? -v : v;
}

i32 leading_int(const Str& text) {
    usize i = 0;
    while (i < text.size() && is_blank(text[i])) ++i;
    bool neg = false;
    if (i < text.size() && (text[i] == u'-' || text[i] == u'+')) {
        neg = text[i] == u'-';
        ++i;
    }
    u32 base = 10;
    if (i + 1 < text.size() && text[i] == u'0' && (text[i + 1] == u'x' || text[i + 1] == u'X')) {
        base = 16;
        i += 2;
    } else if (i < text.size() && text[i] == u'0') {
        base = 8;
    }
    u64 value = 0;
    bool overflow = false;
    for (; i < text.size(); ++i) {
        const char16_t c = text[i];
        u32 d = 0;
        if (c >= u'0' && c <= u'9') d = c - u'0';
        else if (c >= u'a' && c <= u'f') d = c - u'a' + 10;
        else if (c >= u'A' && c <= u'F') d = c - u'A' + 10;
        else break;
        if (d >= base) break;
        value = value * base + d;
        if (value > 0xFFFFFFFFull) overflow = true;
    }
    // strtol saturates; cmd keeps the 32-bit pattern of what it read.
    if (overflow) return neg ? static_cast<i32>(0x80000000u) : 0x7FFFFFFF;
    const u32 bits = static_cast<u32>(value);
    return neg ? -static_cast<i32>(bits) : static_cast<i32>(bits);
}

Str to_str(i64 value) { return S(std::to_string(value)); }
Str to_str_u(u64 value) { return S(std::to_string(value)); }

Str grouped(u64 value, char16_t sep) {
    const std::string digits = std::to_string(value);
    Str out;
    for (usize i = 0; i < digits.size(); ++i) {
        if (i != 0 && (digits.size() - i) % 3 == 0 && sep != 0) out.push_back(sep);
        out.push_back(static_cast<char16_t>(digits[i]));
    }
    return out;
}

Str pad_left(const Str& text, usize width, char16_t fill) {
    return text.size() >= width ? text : Str(width - text.size(), fill) + text;
}

Str pad_right(const Str& text, usize width, char16_t fill) {
    return text.size() >= width ? text : text + Str(width - text.size(), fill);
}

Str two_digits(u32 value) { return pad_left(to_str(value), 2, u'0'); }

std::vector<Str> split(const Str& text, char16_t sep) {
    std::vector<Str> out;
    usize start = 0;
    for (;;) {
        const usize at = text.find(sep, start);
        if (at == Str::npos) {
            out.push_back(text.substr(start));
            return out;
        }
        out.push_back(text.substr(start, at - start));
        start = at + 1;
    }
}

Str dir_part(const Str& path) {
    const usize at = path.find_last_of(u"\\/:");
    return at == Str::npos ? Str{} : path.substr(0, at + 1);
}

Str leaf_part(const Str& path) {
    const usize at = path.find_last_of(u"\\/:");
    return at == Str::npos ? path : path.substr(at + 1);
}

Str join_path(const Str& dir, const Str& name) {
    if (dir.empty()) return name;
    if (dir.back() == u'\\' || dir.back() == u'/' || dir.back() == u':') return dir + name;
    return dir + u"\\" + name;
}

bool has_wildcards(const Str& text) { return text.find_first_of(u"*?") != Str::npos; }

bool wild_match(const Str& pattern, const Str& name) {
    usize p = 0, n = 0, star = Str::npos, mark = 0;
    while (n < name.size()) {
        if (p < pattern.size() && (pattern[p] == u'?' || upper(pattern[p]) == upper(name[n]))) {
            ++p;
            ++n;
        } else if (p < pattern.size() && pattern[p] == u'*') {
            star = p++;
            mark = n;
        } else if (star != Str::npos) {
            p = star + 1;
            n = ++mark;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && (pattern[p] == u'*' || pattern[p] == u'.')) ++p;
    return p == pattern.size();
}

}  // namespace vitreo::winapi::sysprog::cmd
