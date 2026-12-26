// SPDX-License-Identifier: LGPL-2.1-only
//
// cmd.exe phases 1, 4 and 5: percent expansion, FOR variables, delayed
// expansion, and the ~ path modifiers. Rules measured by
// tools/oracle_probe/cmd (vars, vars_err, delayed, args, for_basic,
// pathop_err, misc).

#include "winapi/system/sysprog/cmd/cmd_interp.hpp"

namespace vitreo::winapi::sysprog::cmd {

namespace {

[[nodiscard]] bool is_path_mod(char16_t c) {
    switch (lower(c)) {
        case u'f': case u'd': case u'p': case u'n': case u'x': case u's': case u'a': case u't': case u'z':
            return true;
        default:
            return false;
    }
}

/// strtol(text + at, &end, 0) as the :~ modifier reads it: leading blanks,
/// a sign, 0x / 0 prefixes. False when no digit was read.
bool read_long(const Str& text, usize& at, i64& value) {
    usize i = at;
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
    u64 v = 0;
    bool any = false;
    while (i < text.size()) {
        const char16_t c = text[i];
        u32 d = 0;
        if (c >= u'0' && c <= u'9') d = c - u'0';
        else if (c >= u'a' && c <= u'f') d = c - u'a' + 10;
        else if (c >= u'A' && c <= u'F') d = c - u'A' + 10;
        else break;
        if (d >= base) break;
        v = v * base + d;
        if (v > 0x7FFFFFFFull) v = 0x7FFFFFFFull + (neg ? 1 : 0);
        any = true;
        ++i;
    }
    if (!any) return false;
    value = neg ? -static_cast<i64>(v) : static_cast<i64>(v);
    at = i;
    return true;
}

/// Case-insensitive find.
usize ifind(const Str& hay, const Str& needle, usize from) {
    if (needle.empty() || needle.size() > hay.size()) return Str::npos;
    for (usize i = from; i + needle.size() <= hay.size(); ++i) {
        bool ok = true;
        for (usize j = 0; j < needle.size() && ok; ++j) ok = upper(hay[i + j]) == upper(needle[j]);
        if (ok) return i;
    }
    return Str::npos;
}

}  // namespace

std::optional<Str> Interpreter::apply_modifier(const Str& value, const Str& modifier) {
    if (modifier.empty()) return Str{};
    if (modifier[0] == u'~') {
        usize at = 1;
        i64 start = 0, length = 0;
        bool have_length = false;
        if (!read_long(modifier, at, start)) {
            if (at < modifier.size() && modifier[at] != u',') return std::nullopt;
            start = 0;
        }
        if (at < modifier.size()) {
            if (modifier[at] != u',') return std::nullopt;
            ++at;
            if (!read_long(modifier, at, length)) return std::nullopt;
            have_length = true;
            if (at != modifier.size()) return std::nullopt;
        }
        const i64 n = static_cast<i64>(value.size());
        if (start < 0) start += n;
        if (start < 0) start = 0;
        if (start > n) start = n;
        i64 end = n;
        if (have_length) {
            end = length < 0 ? n + length : start + length;
            if (end > n) end = n;
        }
        if (end <= start) return Str{};
        return value.substr(static_cast<usize>(start), static_cast<usize>(end - start));
    }
    const usize eq = modifier.find(u'=');
    if (eq == Str::npos) return std::nullopt;
    Str search = modifier.substr(0, eq);
    const Str replacement = modifier.substr(eq + 1);
    if (!search.empty() && search[0] == u'*') {
        search = search.substr(1);
        if (search.empty()) return replacement + value;
        const usize at = ifind(value, search, 0);
        if (at == Str::npos) return value;
        return replacement + value.substr(at + search.size());
    }
    if (search.empty()) return value;
    Str out;
    usize from = 0;
    for (;;) {
        const usize at = ifind(value, search, from);
        if (at == Str::npos) break;
        out += value.substr(from, at - from) + replacement;
        from = at + search.size();
    }
    return out + value.substr(from);
}

std::optional<Str> Interpreter::variable(const Str& name) {
    if (auto v = h.get_env(name)) return v;
    if (!extensions) return std::nullopt;
    const Str up = to_upper(name);
    if (up == u"CD") return h.current_directory();
    if (up == u"__CD__") {
        Str d = h.current_directory();
        if (d.empty() || d.back() != u'\\') d.push_back(u'\\');
        return d;
    }
    if (up == u"__APPDIR__") return dir_part(h.module_path());
    if (up == u"DATE") return date_text(h.local_time(), true);
    if (up == u"TIME") return time_text(h.local_time(), true);
    if (up == u"RANDOM") {
        // The C runtime's rand(): a linear congruential generator seeded
        // from the clock when the interpreter starts.
        random_state = random_state * 214013u + 2531011u;
        return to_str((random_state >> 16) & 0x7FFF);
    }
    if (up == u"ERRORLEVEL") return to_str(errorlevel);
    if (up == u"CMDEXTVERSION") return S("2");
    if (up == u"CMDCMDLINE") return cmdcmdline;
    if (up == u"HIGHESTNUMANODENUMBER") return S("0");
    if (up == u"=EXITCODEASCII") {
        const auto code = h.get_env(u"=ExitCode");
        if (!code) return std::nullopt;
        u32 v = 0;
        for (const char16_t c : *code) {
            u32 d = c >= u'0' && c <= u'9' ? c - u'0' : (upper(c) - u'A' + 10);
            v = v * 16 + d;
        }
        if (v >= 0x20 && v < 0x7F) return Str(1, static_cast<char16_t>(v));
        return Str{};
    }
    return std::nullopt;
}

std::optional<Str> Interpreter::percent_expand(const Str& line, bool batch, SyntaxError& error) {
    BatchFrame* frame = batch && !frames.empty() ? &frames.back() : nullptr;
    const auto arg = [&](usize n) -> Str {
        if (frame == nullptr) return {};
        const usize idx = n + frame->shift;
        return idx < frame->args.size() ? frame->args[idx] : Str{};
    };
    Str out;
    const usize size = line.size();
    usize i = 0;
    while (i < size) {
        const char16_t c = line[i];
        if (c != u'%') {
            out.push_back(c);
            ++i;
            continue;
        }
        const char16_t next = i + 1 < size ? line[i + 1] : 0;
        if (frame != nullptr) {
            if (next == u'%') {
                out.push_back(u'%');
                i += 2;
                continue;
            }
            if (next == u'*' && extensions) {
                // %*: the argument text as given, without its leading
                // delimiters (SHIFT does not change it).
                out += frame->all_args;
                i += 2;
                continue;
            }
            if (next >= u'0' && next <= u'9') {
                out += arg(next - u'0');
                i += 2;
                continue;
            }
            if (next == u'~' && extensions) {
                usize j = i + 2;
                Str mods;
                bool ok = false;
                while (j < size) {
                    const char16_t m = line[j];
                    if (m >= u'0' && m <= u'9') {
                        ok = true;
                        break;
                    }
                    if (m == u'$') {
                        const usize colon = line.find(u':', j);
                        if (colon == Str::npos) break;
                        mods += line.substr(j, colon - j + 1);
                        j = colon + 1;
                        continue;
                    }
                    if (!is_path_mod(m)) break;
                    mods.push_back(m);
                    ++j;
                }
                if (!ok) {
                    error.kind = SyntaxError::Kind::PathOperator;
                    Str rest = line.substr(i);
                    while (!rest.empty() && (rest.back() == u'\n' || rest.back() == u'\r')) rest.pop_back();
                    error.token = rest;
                    return std::nullopt;
                }
                const usize n = line[j] - u'0';
                // %~f0 names the running batch file (CALL :label frames too).
                out += n == 0 && frame->shift == 0 ? path_modifiers(mods, frame->path)
                                                   : path_modifiers(mods, unquote(arg(n)));
                i = j + 1;
                continue;
            }
        }
        // %NAME% / %NAME:modifier%.
        usize j = i + 1;
        while (j < size && line[j] != u'%' && line[j] != u':' && line[j] != u'\n') ++j;
        if (j >= size || line[j] == u'\n') {
            if (frame == nullptr) out.push_back(u'%');
            ++i;
            continue;
        }
        const Str name = line.substr(i + 1, j - i - 1);
        if (line[j] == u':' && extensions) {
            const usize k = line.find(u'%', j + 1);
            if (k == j + 1) {
                // "%NAME:%" names the variable "NAME:" (%=C:%); a defined
                // NAME with an empty modifier expands to nothing.
                if (auto v = variable(name + u":")) {
                    out += *v;
                    i = k + 1;
                    continue;
                }
            }
            const std::optional<Str> value = name.empty() ? std::nullopt : variable(name);
            if (!value) {
                // Undefined: "%NAME:" goes (batch) or stays (command line).
                if (frame == nullptr) out += line.substr(i, j - i + 1);
                i = j + 1;
                continue;
            }
            if (k == Str::npos || line.substr(j + 1, k - j - 1).find(u'\n') != Str::npos) {
                if (frame == nullptr) out.push_back(u'%');
                ++i;
                continue;
            }
            const Str modifier = line.substr(j + 1, k - j - 1);
            if (modifier.empty()) {
                // "%NAME:%" names the variable "NAME:" (%=C:%).
                if (auto v = variable(name + u":")) out += *v;
                i = k + 1;
                continue;
            }
            if (modifier[0] == u'=') {
                error.kind = SyntaxError::Kind::Unexpected;
                error.token = line.substr(j + 1);
                return std::nullopt;
            }
            if (auto r = apply_modifier(*value, modifier)) {
                out += *r;
                i = k + 1;
                continue;
            }
            if (frame == nullptr) out.push_back(u'%');
            ++i;
            continue;
        }
        if (line[j] == u':') {
            // Extensions off: ':' is part of the name.
            const usize k = line.find(u'%', j);
            if (k == Str::npos) {
                if (frame == nullptr) out.push_back(u'%');
                ++i;
                continue;
            }
            j = k;
        }
        const Str full_name = line.substr(i + 1, j - i - 1);
        const std::optional<Str> value = full_name.empty() ? std::nullopt : variable(full_name);
        if (value) out += *value;
        else if (frame == nullptr) out += line.substr(i, j - i + 1);
        i = j + 1;
    }
    return out;
}

Str Interpreter::path_modifiers(const Str& mods_in, const Str& value_in) {
    Str mods = mods_in;
    Str value = value_in;
    // $ENV: search.
    const usize dollar = mods.find(u'$');
    if (dollar != Str::npos) {
        const usize colon = mods.find(u':', dollar);
        const Str env = mods.substr(dollar + 1, colon - dollar - 1);
        mods = mods.substr(0, dollar) + mods.substr(colon + 1);
        Str found;
        if (!value.empty()) {
            if (const auto dirs = h.get_env(env)) {
                for (const Str& dir : split(*dirs, u';')) {
                    if (dir.empty()) continue;
                    const Str candidate = join_path(dir, value);
                    if (h.file_attributes(candidate) != 0xFFFFFFFFu) {
                        found = full(candidate);
                        break;
                    }
                }
            }
        }
        value = found;
        if (value.empty()) return {};
        if (mods.empty()) return value;
    }
    if (value.empty()) return {};
    if (mods.empty()) return value;  // %~1: the parameter without its quotes
    bool f = false, d = false, p = false, n = false, x = false, s = false, a = false, t = false, z = false;
    for (const char16_t c : mods) {
        switch (lower(c)) {
            case u'f': f = true; break;
            case u'd': d = true; break;
            case u'p': p = true; break;
            case u'n': n = true; break;
            case u'x': x = true; break;
            case u's': s = true; break;
            case u'a': a = true; break;
            case u't': t = true; break;
            case u'z': z = true; break;
            default: break;
        }
    }
    Str path = full(value);
    const bool any_part = f || d || p || n || x;
    if (s) {
        const Str shrt = h.short_path(path);
        if (!shrt.empty()) path = shrt;
    }
    Str out;
    std::optional<FindData> info;
    if (a || t || z) {
        if (h.file_attributes(path) != 0xFFFFFFFFu) {
            if (auto found = h.find_files(path); found && !found->empty()) info = found->front();
            else {
                FindData fd;
                fd.attributes = h.file_attributes(path);
                info = fd;
            }
        }
    }
    const auto add = [&](const Str& piece) {
        if (!out.empty()) out.push_back(u' ');
        out += piece;
    };
    if (a && info) add(attribute_string(info->attributes));
    if (t && info) {
        const SystemTime lt = h.file_time_to_local(info->last_write);
        add(date_text(lt, false) + u" " + time_text(lt, false));
    }
    if (z && info) add((info->attributes & 0x10u) != 0 ? Str{} : to_str_u(info->size));
    if (!any_part && !s && (a || t || z)) return out;
    // The path pieces.
    Str drive, directory, name, ext;
    {
        usize start = 0;
        if (path.size() >= 2 && path[1] == u':') {
            drive = path.substr(0, 2);
            start = 2;
        } else if (path.size() >= 2 && path[0] == u'\\' && path[1] == u'\\') {
            // \\server\share
            usize slash = path.find(u'\\', 2);
            slash = slash == Str::npos ? Str::npos : path.find(u'\\', slash + 1);
            drive = slash == Str::npos ? path : path.substr(0, slash);
            start = drive.size();
        }
        const usize last = path.find_last_of(u'\\');
        if (last != Str::npos && last >= start) {
            directory = path.substr(start, last - start + 1);
            name = path.substr(last + 1);
        } else {
            name = path.substr(start);
        }
        const usize dot = name.find_last_of(u'.');
        if (dot != Str::npos) {
            ext = name.substr(dot);
            name = name.substr(0, dot);
        }
    }
    Str piece;
    if (f && !d && !p && !n && !x) piece = path;
    else if (!any_part && s) piece = path;
    else {
        if (d) piece += drive;
        if (p) piece += directory;
        if (n) piece += name;
        if (x) piece += ext;
        if (f) piece = path;
    }
    add(piece);
    return out;
}

Str Interpreter::attribute_string(u32 attributes) {
    // drahscotl + two flags measured as '-' for ordinary files
    // (tools/oracle_probe/cmd for_basic / args rows).
    struct Bit {
        u32 mask;
        char16_t letter;
    };
    static constexpr Bit kBits[] = {
        {0x10, u'd'}, {0x01, u'r'}, {0x20, u'a'}, {0x02, u'h'}, {0x04, u's'}, {0x800, u'c'},
        {0x1000, u'o'}, {0x100, u't'}, {0x400, u'l'}, {0x20000, u'x'}, {0x80000, u'p'},
    };
    Str out;
    for (const Bit& b : kBits) out.push_back((attributes & b.mask) != 0 ? b.letter : u'-');
    return out;
}

Str Interpreter::for_substitute(const Str& text) {
    if (for_vars.empty() || text.find(u'%') == Str::npos) return text;
    const auto lookup = [&](char16_t c) -> const ForVar* {
        for (auto it = for_vars.rbegin(); it != for_vars.rend(); ++it)
            if (it->name.size() == 1 && it->name[0] == c) return &*it;
        return nullptr;
    };
    Str out;
    usize i = 0;
    while (i < text.size()) {
        if (text[i] != u'%' || i + 1 >= text.size()) {
            out.push_back(text[i++]);
            continue;
        }
        const char16_t next = text[i + 1];
        if (next == u'~' && i + 2 < text.size()) {
            // Longest modifier run whose next character is an active
            // variable; otherwise back off one modifier and use it as the
            // variable.
            usize j = i + 2;
            Str mods;
            std::vector<usize> mod_end;  // positions after each modifier
            while (j < text.size()) {
                const char16_t m = text[j];
                if (m == u'$') {
                    const usize colon = text.find(u':', j);
                    if (colon == Str::npos) break;
                    mods += text.substr(j, colon - j + 1);
                    j = colon + 1;
                    mod_end.push_back(j);
                    continue;
                }
                if (!is_path_mod(m)) break;
                mods.push_back(m);
                ++j;
                mod_end.push_back(j);
            }
            const ForVar* var = j < text.size() ? lookup(text[j]) : nullptr;
            usize used = j;
            Str use_mods = mods;
            if (var == nullptr) {
                // Back off: the last modifier letters may be the variable.
                for (usize k = mod_end.size(); k-- > 0;) {
                    const usize at = k == 0 ? i + 2 : mod_end[k - 1];
                    if (text[at] == u'$') continue;
                    if (const ForVar* v = lookup(text[at])) {
                        var = v;
                        used = at;
                        use_mods = text.substr(i + 2, at - (i + 2));
                        break;
                    }
                }
            }
            if (var != nullptr) {
                out += path_modifiers(use_mods, unquote(var->value));
                i = used + 1;
                continue;
            }
            out.push_back(text[i++]);
            continue;
        }
        if (const ForVar* v = lookup(next)) {
            out += v->value;
            i += 2;
            continue;
        }
        out.push_back(text[i++]);
    }
    return out;
}

Str Interpreter::delayed_expand(const Str& text) {
    if (!delayed || text.find(u'!') == Str::npos) return text;
    Str out;
    usize i = 0;
    while (i < text.size()) {
        const char16_t c = text[i];
        if (c == u'^') {
            if (i + 1 < text.size()) out.push_back(text[i + 1]);
            i += 2;
            continue;
        }
        if (c != u'!') {
            out.push_back(c);
            ++i;
            continue;
        }
        const usize close = text.find(u'!', i + 1);
        if (close == Str::npos) {
            ++i;  // an unmatched '!' is dropped
            continue;
        }
        const Str body = text.substr(i + 1, close - i - 1);
        if (body.empty()) {
            i = close + 1;
            continue;
        }
        const usize colon = body.find(u':');
        if (colon != Str::npos && extensions) {
            const Str name = body.substr(0, colon);
            const Str modifier = body.substr(colon + 1);
            const auto value = variable(name);
            if (!value) {
                // Undefined with a modifier: "!NAME:" is dropped and the rest
                // is scanned again.
                i += colon + 2;
                continue;
            }
            if (auto r = apply_modifier(*value, modifier)) {
                out += *r;
                i = close + 1;
                continue;
            }
            ++i;
            continue;
        }
        if (auto v = variable(body)) out += *v;
        i = close + 1;
    }
    return out;
}

Str Interpreter::late_expand(const Str& text) { return delayed_expand(for_substitute(text)); }

std::vector<Str> Interpreter::split_args(const Str& text) {
    std::vector<Str> out;
    usize i = 0;
    while (i < text.size()) {
        while (i < text.size() && is_delim(text[i])) ++i;
        if (i >= text.size()) break;
        Str tok;
        bool quoted = false;
        while (i < text.size()) {
            const char16_t c = text[i];
            if (c == u'"') quoted = !quoted;
            else if (!quoted && is_delim(c)) break;
            tok.push_back(c);
            ++i;
        }
        out.push_back(tok);
    }
    return out;
}

}  // namespace vitreo::winapi::sysprog::cmd
