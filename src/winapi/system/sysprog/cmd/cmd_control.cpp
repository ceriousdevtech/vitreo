// SPDX-License-Identifier: LGPL-2.1-only
//
// IF and FOR (Learn "if", "for"). Comparison, wildcard, /R walk and /F
// tokenizing rules measured by tools/oracle_probe/cmd (if_cmd, for_basic,
// for_f, echo_on, echo_on2).

#include "winapi/system/sysprog/cmd/cmd_interp.hpp"

namespace vitreo::winapi::sysprog::cmd {

namespace {

constexpr u32 FA_HIDDEN = 0x2, FA_DIRECTORY = 0x10;
constexpr u32 GENERIC_READ = 0x80000000u;
constexpr u32 FILE_SHARE_READ = 1, FILE_SHARE_WRITE = 2;
constexpr u32 OPEN_EXISTING = 3;

/// wcstol(text, &end, 0) over the whole text, saturating at the 32-bit
/// limits (IF compares "2147483648" and "2147483647" as equal).
std::optional<i64> if_number(const Str& text) {
    usize i = 0;
    bool neg = false;
    if (i < text.size() && (text[i] == u'-' || text[i] == u'+')) {
        neg = text[i] == u'-';
        ++i;
    }
    if (i >= text.size()) return std::nullopt;
    u32 base = 10;
    if (text.size() - i >= 2 && text[i] == u'0' && (text[i + 1] == u'x' || text[i + 1] == u'X')) {
        base = 16;
        i += 2;
        if (i >= text.size()) return std::nullopt;
    } else if (text[i] == u'0') {
        base = 8;
    }
    u64 v = 0;
    for (; i < text.size(); ++i) {
        const char16_t c = text[i];
        u32 d = 99;
        if (c >= u'0' && c <= u'9') d = c - u'0';
        else if (c >= u'a' && c <= u'f') d = c - u'a' + 10;
        else if (c >= u'A' && c <= u'F') d = c - u'A' + 10;
        if (d >= base) return std::nullopt;
        v = v * base + d;
        if (v > 0x80000000ull) v = 0x80000001ull;
    }
    if (neg) return v >= 0x80000000ull ? -0x80000000ll : -static_cast<i64>(v);
    return v > 0x7FFFFFFFull ? 0x7FFFFFFFll : static_cast<i64>(v);
}

struct ForFOptions {
    char16_t eol = u';';
    bool have_eol = true;
    u32 skip = 0;
    Str delims = S(" \t");
    std::vector<u32> tokens{1};
    bool star = false;
    bool usebackq = false;
};

/// Parse FOR /F's options; false with @p bad at the offending keyword.
bool parse_for_options(const Str& raw, ForFOptions& o, usize& bad) {
    const Str s = unquote(raw);
    usize i = 0;
    const auto starts = [&](const char* kw) { return istarts_with(s.substr(i), S(kw)); };
    while (i < s.size()) {
        if (s[i] == u' ' || s[i] == u'\t') {
            ++i;
            continue;
        }
        if (starts("eol=")) {
            i += 4;
            if (i < s.size()) {
                o.eol = s[i];
                o.have_eol = true;
                ++i;
            } else {
                o.have_eol = false;
            }
            continue;
        }
        if (starts("skip=")) {
            i += 5;
            u32 v = 0;
            bool any = false;
            while (i < s.size() && s[i] >= u'0' && s[i] <= u'9') {
                v = v * 10 + (s[i] - u'0');
                ++i;
                any = true;
            }
            if (!any) {
                bad = i;
                return false;
            }
            o.skip = v;
            continue;
        }
        if (starts("delims=")) {
            i += 7;
            o.delims.clear();
            const usize start = i;
            while (i < s.size()) {
                if (s[i] == u' ' && i > start) break;
                o.delims.push_back(s[i]);
                ++i;
            }
            continue;
        }
        if (starts("tokens=")) {
            i += 7;
            o.tokens.clear();
            o.star = false;
            while (i < s.size() && s[i] != u' ') {
                if (s[i] == u'*') {
                    o.star = true;
                    ++i;
                    continue;
                }
                if (s[i] == u',') {
                    ++i;
                    continue;
                }
                u32 a = 0;
                bool any = false;
                while (i < s.size() && s[i] >= u'0' && s[i] <= u'9') {
                    a = a * 10 + (s[i] - u'0');
                    ++i;
                    any = true;
                }
                if (!any || a == 0 || a > 31) {
                    bad = i;
                    return false;
                }
                u32 b = a;
                if (i < s.size() && s[i] == u'-') {
                    ++i;
                    b = 0;
                    bool any2 = false;
                    while (i < s.size() && s[i] >= u'0' && s[i] <= u'9') {
                        b = b * 10 + (s[i] - u'0');
                        ++i;
                        any2 = true;
                    }
                    if (!any2 || b < a || b > 31) {
                        bad = i;
                        return false;
                    }
                }
                for (u32 t = a; t <= b; ++t) {
                    bool dup = false;
                    for (const u32 x : o.tokens) dup = dup || x == t;
                    if (!dup) o.tokens.push_back(t);
                }
            }
            std::sort(o.tokens.begin(), o.tokens.end());
            continue;
        }
        if (starts("usebackq")) {
            i += 8;
            o.usebackq = true;
            continue;
        }
        bad = i;
        return false;
    }
    return true;
}

}  // namespace

bool Interpreter::compare(const Str& op, const Str& a, const Str& b, bool icase) {
    if (op == u"==") return icase ? iequals(a, b) : a == b;
    int c = 0;
    const auto na = if_number(a), nb = if_number(b);
    if (na && nb) c = *na < *nb ? -1 : *na > *nb ? 1 : 0;
    else c = h.compare_string(a, b, icase);
    if (op == u"EQU") return c == 0;
    if (op == u"NEQ") return c != 0;
    if (op == u"LSS") return c < 0;
    if (op == u"LEQ") return c <= 0;
    if (op == u"GTR") return c > 0;
    if (op == u"GEQ") return c >= 0;
    return false;
}

i32 Interpreter::execute_if(const Node& node) {
    bool result = false;
    const Str lhs = late_expand(node.lhs);
    switch (node.cond) {
        case Node::Cond::Compare:
            result = compare(node.op, lhs, late_expand(node.rhs), node.if_icase);
            break;
        case Node::Cond::Errorlevel:
            result = errorlevel >= leading_int(lhs);
            break;
        case Node::Cond::Exist: {
            const Str p = strip_quotes(lhs);
            if (has_wildcards(p)) {
                const auto found = h.find_files(p);
                result = found && !found->empty();
            } else {
                result = h.file_attributes(p) != 0xFFFFFFFFu;
            }
            break;
        }
        case Node::Cond::Defined:
            result = h.get_env(lhs).has_value();
            break;
        case Node::Cond::CmdExtVersion:
            result = 2 >= leading_int(lhs);
            break;
    }
    if (node.if_not) result = !result;
    if (result) return execute(node.left);
    if (node.has_else) return execute(node.right);
    return 0;
}

i32 Interpreter::run_for_body(const Node& node, const Str& value) {
    for_vars.push_back({node.for_var, value});
    if (echo_visible(*node.left)) out(S("\r\n") + prompt_text() + for_substitute(render(*node.left)) + S("\r\n"));
    const i32 s = execute(node.left);
    for_vars.pop_back();
    return s;
}

i32 Interpreter::execute_for(const Node& node) {
    const Str set = late_expand(node.for_set);
    const auto stop = [&] { return goto_pending || batch_abort || exit_requested; };
    i32 s = 0;
    switch (node.for_kind) {
        case u'L': {
            const std::vector<Str> parts = split_args(set);
            const i64 start = parts.size() > 0 ? leading_int(parts[0]) : 0;
            const i64 step = parts.size() > 1 ? leading_int(parts[1]) : 0;
            const i64 end = parts.size() > 2 ? leading_int(parts[2]) : 0;
            for (i64 i = start; step < 0 ? i >= end : i <= end; i += step) {
                s = run_for_body(node, to_str(i));
                if (stop()) break;
                if (i > 0x7FFFFFFFll || i < -0x80000000ll) break;
            }
            return s;
        }
        case u'F': return execute_for_f(node, set);
        case u'R':
        case u'X': {
            Str root = node.for_root.empty() ? h.current_directory() : full(strip_quotes(late_expand(node.for_root)));
            if (root.size() > 3 && root.back() == u'\\') root.pop_back();
            const std::vector<Str> items = split_args(set);
            const std::function<bool(const Str&)> walk = [&](const Str& dir) -> bool {
                for (const Str& raw : items) {
                    const Str item = strip_quotes(raw);
                    if (!has_wildcards(item)) {
                        if (node.for_kind == u'X') continue;
                        s = run_for_body(node, join_path(dir, item));
                        if (stop()) return false;
                        continue;
                    }
                    if (auto found = h.find_files(join_path(dir, item))) {
                        for (const FindData& f : *found) {
                            if (f.name == u"." || f.name == u"..") continue;
                            if ((f.attributes & FA_HIDDEN) != 0) continue;
                            const bool d = (f.attributes & FA_DIRECTORY) != 0;
                            if (d != (node.for_kind == u'X')) continue;
                            s = run_for_body(node, join_path(dir, f.name));
                            if (stop()) return false;
                        }
                    }
                }
                if (auto subs = h.find_files(join_path(dir, S("*")))) {
                    for (const FindData& f : *subs) {
                        if ((f.attributes & FA_DIRECTORY) == 0 || f.name == u"." || f.name == u"..") continue;
                        if ((f.attributes & FA_HIDDEN) != 0) continue;
                        if (!walk(join_path(dir, f.name))) return false;
                    }
                }
                return true;
            };
            (void)walk(root);
            return s;
        }
        default: {
            const bool dirs = node.for_kind == u'D';
            for (const Str& raw : split_args(set)) {
                if (!has_wildcards(raw)) {
                    s = run_for_body(node, raw);
                    if (stop()) return s;
                    continue;
                }
                const Str pattern = strip_quotes(raw);
                const Str prefix = dir_part(pattern);
                if (auto found = h.find_files(pattern)) {
                    for (const FindData& f : *found) {
                        if (f.name == u"." || f.name == u"..") continue;
                        if ((f.attributes & FA_HIDDEN) != 0) continue;
                        const bool d = (f.attributes & FA_DIRECTORY) != 0;
                        if (d != dirs) continue;
                        s = run_for_body(node, prefix + f.name);
                        if (stop()) return s;
                    }
                }
            }
            return s;
        }
    }
}

i32 Interpreter::execute_for_f(const Node& node, const Str& set) {
    ForFOptions o;
    usize bad = 0;
    const Str options = late_expand(node.for_options);
    if (!options.empty() && !parse_for_options(options, o, bad)) {
        // The rest of the options text from the bad keyword (with the
        // closing quote) is reported; the batch goes on.
        err(options.substr(std::min(options.size(), bad + 1)) + S(" was unexpected at this time.\r\n"));
        return 1;
    }
    const auto stop = [&] { return goto_pending || batch_abort || exit_requested; };
    // The text the lines come from.
    std::vector<Str> texts;
    const Str t = trim_blanks(set);
    const char16_t first = t.empty() ? 0 : t[0];
    const auto between = [&](char16_t q) {
        const usize last = t.find_last_of(q);
        return last > 0 && last != Str::npos ? t.substr(1, last - 1) : t.substr(1);
    };
    const auto file_lines = [&](const Str& name) -> bool {
        const Handle f = h.create_file(name, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, 0, false);
        if (f == kInvalidHandle || f == 0) {
            err(S("The system cannot find the file ") + name + S(".\r\n"));
            return false;
        }
        std::vector<u8> data, chunk;
        for (;;) {
            u32 got = 0;
            if (!h.read_file(f, chunk, 65536, got) || got == 0) break;
            data.insert(data.end(), chunk.begin(), chunk.begin() + got);
        }
        h.close_handle(f);
        texts.push_back(h.decode(h.console_output_cp(), data.data(), data.size()));
        return true;
    };
    bool is_string = false;
    if (first == (o.usebackq ? u'\'' : u'"')) {
        texts.push_back(between(first));
        is_string = true;
    } else if (first == (o.usebackq ? u'`' : u'\'')) {
        std::vector<u8> output;
        if (!capture(between(first), output)) {
            err_system(h.last_error());
            return 1;
        }
        texts.push_back(h.decode(h.console_output_cp(), output.data(), output.size()));
    } else {
        for (const Str& name : split_args(t))
            if (!file_lines(strip_quotes(name))) return 1;
    }
    (void)is_string;
    const auto is_d = [&](char16_t c) { return o.delims.find(c) != Str::npos; };
    i32 s = 0;
    u32 skipped = 0;
    for (const Str& text : texts) {
        usize pos = 0;
        while (pos <= text.size()) {
            usize e = text.find(u'\n', pos);
            if (e == Str::npos) e = text.size();
            Str line = text.substr(pos, e - pos);
            pos = e + 1;
            while (!line.empty() && line.back() == u'\r') line.pop_back();
            if (line.empty()) {
                if (e >= text.size()) break;
                continue;
            }
            if (skipped < o.skip) {
                ++skipped;
                continue;
            }
            if (o.have_eol && line[0] == o.eol) continue;
            // Tokens.
            std::vector<Str> values(o.tokens.size() + (o.star ? 1 : 0));
            usize i = 0;
            u32 index = 0;
            usize slot = 0;
            const u32 last = o.tokens.empty() ? 0 : o.tokens.back();
            while (i < line.size() && index < last) {
                while (i < line.size() && is_d(line[i])) ++i;
                if (i >= line.size()) break;
                const usize start = i;
                while (i < line.size() && !is_d(line[i])) ++i;
                ++index;
                if (slot < o.tokens.size() && o.tokens[slot] == index) values[slot++] = line.substr(start, i - start);
            }
            if (o.star) {
                while (i < line.size() && is_d(line[i])) ++i;
                values.back() = line.substr(i);
            }
            bool any = false;
            for (const Str& v : values) any = any || !v.empty();
            if (!any) continue;
            // Variables: the FOR letter, then the following characters.
            const usize depth = for_vars.size();
            for (usize k = 0; k < values.size(); ++k) {
                const char16_t name = static_cast<char16_t>(node.for_var[0] + k);
                for_vars.push_back({Str(1, name), values[k]});
            }
            if (echo_visible(*node.left)) out(S("\r\n") + prompt_text() + for_substitute(render(*node.left)) + S("\r\n"));
            s = execute(node.left);
            for_vars.resize(depth);
            if (stop()) return s;
            if (e >= text.size()) break;
        }
    }
    return s;
}

}  // namespace vitreo::winapi::sysprog::cmd
