// SPDX-License-Identifier: LGPL-2.1-only
//
// cmd.exe built-ins: ECHO, SET, CD / PUSHD / POPD, MD / RD, VER, VOL, CLS,
// TITLE, PAUSE, PATH, PROMPT, VERIFY, BREAK, COLOR, DATE, TIME, START,
// ASSOC, FTYPE. Learn "Windows Commands" for each; output texts and
// ERRORLEVEL effects measured by tools/oracle_probe/cmd (echo_basic,
// set_cmd, cd_cmd, filecmds, misc, vol_cmd, assoc_cmd, start_cmd,
// el_success, el_fail).

#include "winapi/system/sysprog/cmd/cmd_interp.hpp"

#include <algorithm>

namespace vitreo::winapi::sysprog::cmd {

namespace {

constexpr u64 HKEY_CLASSES_ROOT = 0x80000000ull;
constexpr u64 HKEY_LOCAL_MACHINE = 0x80000002ull;

// GetLocaleInfoW types.
constexpr u32 LOCALE_SDECIMAL = 0x0E;
constexpr u32 LOCALE_SDATE = 0x1D;
constexpr u32 LOCALE_STIME = 0x1E;
constexpr u32 LOCALE_IDATE = 0x21;
constexpr u32 LOCALE_ITIME = 0x23;
constexpr u32 LOCALE_S1159 = 0x28;
constexpr u32 LOCALE_S2359 = 0x29;
constexpr u32 LOCALE_SABBREVDAYNAME1 = 0x31;

[[nodiscard]] bool hex_digit(char16_t c, u32& v) {
    if (c >= u'0' && c <= u'9') v = c - u'0';
    else if (c >= u'a' && c <= u'f') v = c - u'a' + 10;
    else if (c >= u'A' && c <= u'F') v = c - u'A' + 10;
    else return false;
    return true;
}

[[nodiscard]] Str hex4(u32 v) {
    static const char* kDigits = "0123456789ABCDEF";
    Str s(4, u'0');
    for (int i = 3; i >= 0; --i) {
        s[static_cast<usize>(i)] = static_cast<char16_t>(kDigits[v & 0xF]);
        v >>= 4;
    }
    return s;
}

struct UsageText {
    const char* name;
    const char* text;
};

// Vitreo's own usage lines (Microsoft's help prose is not reproduced).
constexpr UsageText kUsage[] = {
    {"ASSOC", "ASSOC [.ext[=[fileType]]]"},
    {"BREAK", "BREAK [ON | OFF]  (no effect on Windows NT and later)"},
    {"CALL", "CALL [drive:][path]filename [batch-parameters] | CALL :label [arguments]"},
    {"CD", "CD [/D] [drive:][path] | CD [..]"},
    {"CHDIR", "CHDIR [/D] [drive:][path] | CHDIR [..]"},
    {"CLS", "CLS"},
    {"COLOR", "COLOR [attr]  (attr: two hex digits, background then foreground)"},
    {"COPY", "COPY [/D] [/V] [/N] [/Y | /-Y] [/Z] [/L] [/A | /B] source [/A | /B] [+ source ...] [destination [/A | /B]]"},
    {"DATE", "DATE [/T | date]"},
    {"DEL", "DEL [/P] [/F] [/S] [/Q] [/A[[:]attributes]] names"},
    {"DIR", "DIR [drive:][path][filename] [/A[[:]attributes]] [/B] [/C] [/D] [/L] [/N] [/O[[:]sortorder]] [/P] [/Q] [/R] [/S] [/T[[:]timefield]] [/W] [/X] [/4]"},
    {"ECHO", "ECHO [ON | OFF] | ECHO [message]"},
    {"ENDLOCAL", "ENDLOCAL"},
    {"ERASE", "ERASE [/P] [/F] [/S] [/Q] [/A[[:]attributes]] names"},
    {"EXIT", "EXIT [/B] [exitCode]"},
    {"FOR", "FOR [/D | /R [[drive:]path] | /L | /F [\"options\"]] %variable IN (set) DO command [parameters]"},
    {"FTYPE", "FTYPE [fileType[=[openCommandString]]]"},
    {"GOTO", "GOTO label | GOTO :EOF"},
    {"IF", "IF [/I] [NOT] ERRORLEVEL number | string1==string2 | EXIST filename | string1 op string2 | DEFINED variable | CMDEXTVERSION number command [ELSE command]"},
    {"MD", "MD [drive:]path"},
    {"MKDIR", "MKDIR [drive:]path"},
    {"MKLINK", "MKLINK [[/D] | [/H] | [/J]] Link Target"},
    {"MOVE", "MOVE [/Y | /-Y] [drive:][path]filename1[,...] destination | MOVE [/Y | /-Y] [drive:][path]dirname1 dirname2"},
    {"PATH", "PATH [[drive:]path[;...][;%PATH%]] | PATH ;"},
    {"PAUSE", "PAUSE"},
    {"POPD", "POPD"},
    {"PROMPT", "PROMPT [text]"},
    {"PUSHD", "PUSHD [path | ..]"},
    {"RD", "RD [/S] [/Q] [drive:]path"},
    {"REM", "REM [comment]"},
    {"REN", "REN [drive:][path]filename1 filename2"},
    {"RENAME", "RENAME [drive:][path]filename1 filename2"},
    {"RMDIR", "RMDIR [/S] [/Q] [drive:]path"},
    {"SET", "SET [variable=[string]] | SET /A expression | SET /P variable=[promptString]"},
    {"SETLOCAL", "SETLOCAL [ENABLEEXTENSIONS | DISABLEEXTENSIONS] [ENABLEDELAYEDEXPANSION | DISABLEDELAYEDEXPANSION]"},
    {"SHIFT", "SHIFT [/n]"},
    {"START", "START [\"title\"] [/D path] [/I] [/MIN] [/MAX] [/SEPARATE | /SHARED] [/LOW | /NORMAL | /HIGH | /REALTIME | /ABOVENORMAL | /BELOWNORMAL] [/NODE n] [/AFFINITY mask] [/WAIT] [/B] [command/program] [parameters]"},
    {"TIME", "TIME [/T | time]"},
    {"TITLE", "TITLE [string]"},
    {"TYPE", "TYPE [drive:][path]filename"},
    {"VER", "VER"},
    {"VERIFY", "VERIFY [ON | OFF]"},
    {"VOL", "VOL [drive:]"},
};

}  // namespace

const Interpreter::BuiltinEntry* Interpreter::builtin_table() {
    // Longer names before their prefixes (MKLINK before MKDIR / MD ...).
    static const BuiltinEntry kTable[] = {
        {"assoc", &Interpreter::bi_assoc, true},     {"break", &Interpreter::bi_break, false},
        {"call", &Interpreter::bi_call, false},      {"chdir", &Interpreter::bi_cd, false},
        {"cd", &Interpreter::bi_cd, false},          {"cls", &Interpreter::bi_cls, false},
        {"color", &Interpreter::bi_color, true},     {"copy", &Interpreter::bi_copy, false},
        {"date", &Interpreter::bi_date, false},      {"del", &Interpreter::bi_del, false},
        {"dir", &Interpreter::bi_dir, false},        {"echo", &Interpreter::bi_echo, false},
        {"endlocal", &Interpreter::bi_endlocal, false}, {"erase", &Interpreter::bi_del, false},
        {"exit", &Interpreter::bi_exit, false},      {"ftype", &Interpreter::bi_ftype, true},
        {"goto", &Interpreter::bi_goto, false},      {"mkdir", &Interpreter::bi_md, false},
        {"mklink", &Interpreter::bi_mklink, false},  {"md", &Interpreter::bi_md, false},
        {"move", &Interpreter::bi_move, false},      {"path", &Interpreter::bi_path, false},
        {"pause", &Interpreter::bi_pause, false},    {"popd", &Interpreter::bi_popd, false},
        {"prompt", &Interpreter::bi_prompt, false},  {"pushd", &Interpreter::bi_pushd, false},
        {"rd", &Interpreter::bi_rd, false},          {"rem", &Interpreter::bi_rem, false},
        {"rename", &Interpreter::bi_ren, false},     {"ren", &Interpreter::bi_ren, false},
        {"rmdir", &Interpreter::bi_rd, false},       {"setlocal", &Interpreter::bi_setlocal, false},
        {"set", &Interpreter::bi_set, false},        {"shift", &Interpreter::bi_shift, false},
        {"start", &Interpreter::bi_start, false},    {"time", &Interpreter::bi_time, false},
        {"title", &Interpreter::bi_title, false},    {"type", &Interpreter::bi_type, false},
        {"verify", &Interpreter::bi_verify, false},  {"ver", &Interpreter::bi_ver, false},
        {"vol", &Interpreter::bi_vol, false},        {nullptr, nullptr, false},
    };
    return kTable;
}

std::vector<Str> Interpreter::words(const Str& args) { return split_args(args); }

void Interpreter::usage(const Str& name, bool to_stderr) {
    Str text;
    for (const UsageText& u : kUsage)
        if (iequals(name, S(u.name))) text = S(u.text);
    if (text.empty()) text = name;
    text += S("\r\n");
    if (to_stderr) err(text);
    else out(text);
}

// ---- dates and times ------------------------------------------------------------

Str Interpreter::date_text(const SystemTime& t, bool with_day) {
    Str sep = h.locale_info(LOCALE_SDATE);
    if (sep.empty()) sep = S("/");
    const Str order = h.locale_info(LOCALE_IDATE);
    const Str mm = two_digits(t.month), dd = two_digits(t.day), yy = pad_left(to_str(t.year), 4, u'0');
    Str date;
    if (order == u"1") date = dd + sep + mm + sep + yy;
    else if (order == u"2") date = yy + sep + mm + sep + dd;
    else date = mm + sep + dd + sep + yy;
    if (!with_day) return date;
    // LOCALE_SABBREVDAYNAME1 is Monday; SYSTEMTIME.wDayOfWeek 0 is Sunday.
    const u32 index = t.day_of_week == 0 ? 6u : static_cast<u32>(t.day_of_week - 1);
    return h.locale_info(LOCALE_SABBREVDAYNAME1 + index) + u" " + date;
}

Str Interpreter::time_text(const SystemTime& t, bool seconds) {
    Str sep = h.locale_info(LOCALE_STIME);
    if (sep.empty()) sep = S(":");
    if (seconds) {
        // %TIME%: 24-hour, the hour space-padded, hundredths.
        Str dec = h.locale_info(LOCALE_SDECIMAL);
        if (dec.empty()) dec = S(".");
        return pad_left(to_str(t.hour), 2) + sep + two_digits(t.minute) + sep + two_digits(t.second) + dec +
               two_digits(t.milliseconds / 10);
    }
    if (h.locale_info(LOCALE_ITIME) == u"1") return two_digits(t.hour) + sep + two_digits(t.minute);
    u32 hour = t.hour % 12;
    if (hour == 0) hour = 12;
    return two_digits(hour) + sep + two_digits(t.minute) + u" " +
           h.locale_info(t.hour < 12 ? LOCALE_S1159 : LOCALE_S2359);
}

// ---- ECHO / REM -------------------------------------------------------------------

i32 Interpreter::bi_echo(const Str& args, const Str&) {
    bool only_blanks = true;
    for (const char16_t c : args)
        if (!is_blank(c)) only_blanks = false;
    if (args.empty() || (only_blanks && !args.empty())) {
        out(echo_on ? S("ECHO is on.\r\n") : S("ECHO is off.\r\n"));
        return 0;
    }
    const Str word = trim_blanks(args);
    if (is_delim(args[0]) || args[0] == u'\t') {
        if (iequals(word, S("on"))) {
            echo_on = true;
            return 0;
        }
        if (iequals(word, S("off"))) {
            echo_on = false;
            return 0;
        }
    }
    out(args.substr(1) + S("\r\n"));
    return 0;
}

i32 Interpreter::bi_rem(const Str&, const Str&) { return 0; }

// ---- SET ------------------------------------------------------------------------------

i32 Interpreter::bi_set(const Str& args, const Str&) {
    usize b = 0;
    while (b < args.size() && is_blank(args[b])) ++b;
    Str t = args.substr(b);
    const auto list = [&](const Str& prefix) -> bool {
        std::vector<Str> env = h.environment();
        std::stable_sort(env.begin(), env.end(), [](const Str& x, const Str& y) {
            const Str a = to_upper(x.substr(0, x.find(u'=', 1)));
            const Str c = to_upper(y.substr(0, y.find(u'=', 1)));
            return a < c;
        });
        bool any = false;
        for (const Str& e : env) {
            if (e.empty() || e[0] == u'=') continue;
            if (!prefix.empty() && !istarts_with(e, prefix)) continue;
            out(e + S("\r\n"));
            any = true;
        }
        return any;
    };
    if (trim_blanks(t).empty()) {
        (void)list({});
        return 0;
    }
    const auto is_switch = [&](const char* sw) {
        return extensions && t.size() >= 2 && t[0] == u'/' && upper(t[1]) == static_cast<char16_t>(sw[0]) &&
               (t.size() == 2 || is_delim(t[2]) || t[2] == u'"');
    };
    if (is_switch("A")) {
        const Str expression = t.substr(2);
        if (trim_blanks(strip_quotes(expression)).empty()) {
            syntax_incorrect();
            errorlevel = 1;
            return 1;
        }
        const ArithResult r = arithmetic(expression);
        if (!r.ok) {
            errorlevel = static_cast<i32>(r.error);
            return errorlevel;  // also cmd /c's exit code (exitcodes c13)
        }
        if (frames.empty()) out(to_str(r.value));
        return 0;
    }
    const bool prompt_form = is_switch("P");
    if (prompt_form) {
        t = t.substr(2);
        usize k = 0;
        while (k < t.size() && is_blank(t[k])) ++k;
        t = t.substr(k);
    }
    Str body = t;
    bool quoted = false;
    if (extensions && !body.empty() && body[0] == u'"') {
        quoted = true;
        const usize last = body.find_last_of(u'"');
        body = last > 0 ? body.substr(1, last - 1) : body.substr(1);
    }
    const usize eq = body.find(u'=');
    if (prompt_form) {
        if (eq == Str::npos) {
            syntax_incorrect();
            errorlevel = 1;
            return 1;
        }
        // An unquoted prompt loses its trailing blanks.
        out(quoted ? body.substr(eq + 1) : trim_right_blanks(body.substr(eq + 1)));
        if (eq == 0) {
            // "set /p =text" only prints its prompt (a line is still read).
            (void)read_stdin_line();
            errorlevel = 1;
            return 1;
        }
        const auto line = read_stdin_line();
        if (!line || line->empty()) {
            errorlevel = 1;
            return 1;
        }
        (void)h.set_env(body.substr(0, eq), *line);
        return 0;
    }
    if (eq == Str::npos && !extensions) {
        // Without extensions SET only lists everything or assigns.
        syntax_incorrect();
        errorlevel = 1;
        return 1;
    }
    if (eq == Str::npos) {
        const Str prefix = quoted ? body : trim_right_blanks(body);
        if (!list(prefix)) {
            err(S("Environment variable ") + prefix + S(" not defined\r\n"));
            errorlevel = 1;
            return 1;
        }
        return 0;
    }
    if (eq == 0) {
        syntax_incorrect();
        errorlevel = 1;
        return 1;
    }
    const Str name = body.substr(0, eq);
    const Str value = body.substr(eq + 1);
    if (!h.set_env(name, value.empty() ? std::optional<Str>{} : std::optional<Str>{value})) {
        if (!value.empty()) {
            err_system(h.last_error());
            errorlevel = 1;
            return 1;
        }
    }
    return 0;
}

std::optional<Str> Interpreter::read_stdin_line() {
    const Handle in = handle_of(0);
    if (in == 0 || in == kInvalidHandle) return std::nullopt;
    if (h.is_console(in)) {
        auto line = h.read_console_line(in);
        if (!line) return std::nullopt;
        while (!line->empty() && (line->back() == u'\n' || line->back() == u'\r')) line->pop_back();
        return line;
    }
    std::vector<u8> bytes;
    std::vector<u8> buf;
    bool any = false;
    const bool disk = h.file_type(in) == 1;
    for (;;) {
        u32 got = 0;
        if (!h.read_file(in, buf, 1, got) || got == 0) break;
        any = true;
        if (buf[0] == '\n') break;
        bytes.push_back(buf[0]);
    }
    (void)disk;
    if (!any) return std::nullopt;
    while (!bytes.empty() && bytes.back() == '\r') bytes.pop_back();
    return h.decode(h.console_input_cp(), bytes.data(), bytes.size());
}

// ---- directories ----------------------------------------------------------------------

namespace {

/// The path with each component's case as stored (cmd shows "cd test" after
/// "cd CD TEST").
Str actual_case(CmdHost& h, const Str& path) {
    if (path.size() < 3 || path[1] != u':') return path;
    Str out = path.substr(0, 3);
    out[0] = upper(out[0]);
    usize i = 3;
    while (i < path.size()) {
        usize e = path.find(u'\\', i);
        if (e == Str::npos) e = path.size();
        const Str comp = path.substr(i, e - i);
        Str name = comp;
        if (!comp.empty() && !has_wildcards(comp) && comp != u"." && comp != u"..") {
            if (auto found = h.find_files(out + comp); found && found->size() == 1) name = found->front().name;
        }
        out += name;
        if (e < path.size()) out.push_back(u'\\');
        i = e + 1;
    }
    return out;
}

}  // namespace

i32 Interpreter::bi_cd(const Str& args, const Str&) {
    Str t = trim_blanks(args);
    bool drive_switch = false;
    if (t.size() >= 2 && t[0] == u'/' && upper(t[1]) == u'D' && (t.size() == 2 || is_delim(t[2]) || t[2] == u'"' || t[2] == u'.')) {
        drive_switch = true;
        t = trim_blanks(t.substr(2));
    }
    while (!t.empty() && is_delim(t[0]) && t[0] != u'.') t = t.substr(1);
    if (t.empty()) {
        out(h.current_directory() + S("\r\n"));
        errorlevel = 0;
        return 0;
    }
    Str path = extensions ? trim_right_blanks(strip_quotes(t)) : words(t).front();
    if (path.size() == 2 && path[1] == u':') {
        const Str key = Str(1, u'=') + Str(1, upper(path[0])) + u":";
        const Str cur = h.current_directory();
        Str shown;
        if (!cur.empty() && upper(cur[0]) == upper(path[0])) shown = cur;
        else shown = h.get_env(key).value_or(Str(1, upper(path[0])) + S(":\\"));
        out(shown + S("\r\n"));
        errorlevel = 0;
        return 0;
    }
    const Str cur = h.current_directory();
    if (path.size() >= 2 && path[1] == u':' && !cur.empty() && upper(path[0]) != upper(cur[0]) && !drive_switch) {
        // Another drive's current directory changes; this one stays.
        const Str target = full(path);
        const u32 a = h.file_attributes(target);
        if (a == 0xFFFFFFFFu || (a & 0x10u) == 0) {
            err(S("The system cannot find the path specified.\r\n"));
            errorlevel = 1;
            return 1;
        }
        (void)h.set_env(Str(1, u'=') + Str(1, upper(path[0])) + u":", target);
        errorlevel = 0;
        return 0;
    }
    if (!h.set_current_directory(path)) {
        const u32 e = h.last_error();
        if (e == 267) err_system(e);
        else err(S("The system cannot find the path specified.\r\n"));
        errorlevel = 1;
        return 1;
    }
    const Str now = h.current_directory();
    const Str fixed = actual_case(h, now);
    if (fixed != now) (void)h.set_current_directory(fixed);
    const Str final_dir = h.current_directory();
    if (final_dir.size() >= 2 && final_dir[1] == u':')
        (void)h.set_env(Str(1, u'=') + Str(1, upper(final_dir[0])) + u":", final_dir);
    errorlevel = 0;
    return 0;
}

i32 Interpreter::bi_pushd(const Str& args, const Str&) {
    const Str t = trim_right_blanks(strip_quotes(trim_blanks(args)));
    if (t.empty()) {
        errorlevel = 0;
        return 0;
    }
    if (t.size() >= 2 && t[0] == u'\\' && t[1] == u'\\') {
        // Learn pushd: a network path is mapped to a temporary drive letter.
        unimplemented("PUSHD of a network path (temporary drive mapping)");
        err(S("The network path was not found.\r\n"));
        errorlevel = 1;
        return 1;
    }
    const Str cur = h.current_directory();
    if (!h.set_current_directory(t)) {
        err(S("The system cannot find the path specified.\r\n"));
        errorlevel = 1;
        return 1;
    }
    const Str now = h.current_directory();
    const Str fixed = actual_case(h, now);
    if (fixed != now) (void)h.set_current_directory(fixed);
    const Str final_dir = h.current_directory();
    if (final_dir.size() >= 2 && final_dir[1] == u':')
        (void)h.set_env(Str(1, u'=') + Str(1, upper(final_dir[0])) + u":", final_dir);
    dir_stack.push_back(cur);
    errorlevel = 0;
    return 0;
}

i32 Interpreter::bi_popd(const Str&, const Str&) {
    if (dir_stack.empty()) return 0;
    const Str d = dir_stack.back();
    dir_stack.pop_back();
    (void)h.set_current_directory(d);
    if (d.size() >= 2 && d[1] == u':') (void)h.set_env(Str(1, u'=') + Str(1, upper(d[0])) + u":", d);
    return 0;
}

i32 Interpreter::bi_md(const Str& args, const Str&) {
    const std::vector<Str> targets = words(args);
    if (targets.empty()) {
        syntax_incorrect();
        errorlevel = 1;
        return 1;
    }
    bool failed = false;
    for (const Str& t : targets) {
        const Str p = strip_quotes(t);
        if (h.file_attributes(p) != 0xFFFFFFFFu) {
            err(S("A subdirectory or file ") + p + S(" already exists.\r\n"));
            failed = true;
            continue;
        }
        const Str f = full(p);
        // Extensions create every missing intermediate directory.
        std::vector<Str> missing;
        Str cur = f;
        while (!cur.empty() && h.file_attributes(cur) == 0xFFFFFFFFu) {
            missing.push_back(cur);
            const usize slash = cur.find_last_of(u'\\');
            if (slash == Str::npos || slash < 3) break;
            cur = cur.substr(0, slash);
        }
        if (!extensions && missing.size() > 1) missing.resize(1);
        bool ok = true;
        for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
            if (!h.create_directory(*it)) {
                err_system(h.last_error());
                ok = false;
                break;
            }
        }
        if (!ok) failed = true;
    }
    errorlevel = failed ? 1 : 0;
    return failed ? 1 : 0;
}

namespace {

/// Delete @p dir and everything below it (RD /S).
bool remove_tree(Interpreter& in, const Str& dir) {
    CmdHost& h = in.h;
    bool ok = true;
    if (auto entries = h.find_files(join_path(dir, S("*")))) {
        for (const FindData& f : *entries) {
            if (f.name == u"." || f.name == u"..") continue;
            const Str p = join_path(dir, f.name);
            if ((f.attributes & 0x10u) != 0 && (f.attributes & 0x400u) == 0) {
                if (!remove_tree(in, p)) ok = false;
                continue;
            }
            if ((f.attributes & 0x10u) != 0) {
                if (!h.remove_directory(p)) {
                    in.err(p + S(" - ") + in.system_text(h.last_error()) + S("\r\n"));
                    ok = false;
                }
                continue;
            }
            if ((f.attributes & 0x01u) != 0) (void)h.set_file_attributes(p, f.attributes & ~0x01u);
            if (!h.delete_file(p)) {
                in.err(p + S(" - ") + in.system_text(h.last_error()) + S("\r\n"));
                ok = false;
            }
        }
    }
    if (!h.remove_directory(dir)) {
        in.err_system(h.last_error());
        ok = false;
    }
    return ok;
}

}  // namespace

i32 Interpreter::bi_rd(const Str& args, const Str&) {
    bool tree = false, quiet = false;
    std::vector<Str> targets;
    for (const Str& w : words(args)) {
        if (w.size() >= 2 && w[0] == u'/') {
            const Str sw = to_upper(w.substr(1));
            if (sw == u"S") tree = true;
            else if (sw == u"Q") quiet = true;
            else {
                err(S("Invalid switch - ") + w.substr(1) + S("\r\n"));
                return 1;
            }
            continue;
        }
        targets.push_back(w);
    }
    if (targets.empty()) {
        syntax_incorrect();
        return 1;
    }
    i32 result = 0;
    for (const Str& t : targets) {
        const Str p = strip_quotes(t);
        if (tree) {
            if (!quiet) {
                out(p + S(", Are you sure (Y/N)? "));
                const auto answer = read_stdin_line();
                if (!answer || answer->empty() || upper((*answer)[0]) != u'Y') continue;
            }
            if (h.file_attributes(p) == 0xFFFFFFFFu) {
                err_system(h.last_error());
                result = 1;
                continue;
            }
            if (!remove_tree(*this, full(p))) result = 1;
            continue;
        }
        if (!h.remove_directory(p)) {
            err_system(h.last_error());
            result = 1;
        }
    }
    // RD leaves ERRORLEVEL alone (el_success / el_fail probes).
    return result;
}

// ---- informational / console ----------------------------------------------------------

Str Interpreter::version_string() {
    u32 major = 0, minor = 0, build = 0;
    h.os_version(major, minor, build);
    Str v = S("Microsoft Windows [Version ") + to_str(major) + u"." + to_str(minor) + u"." + to_str(build);
    if (auto ubr = h.reg_query(HKEY_LOCAL_MACHINE, S("SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion"), S("UBR")))
        v += u"." + *ubr;
    return v + u"]";
}

i32 Interpreter::bi_ver(const Str&, const Str&) {
    out(S("\r\n") + version_string() + S("\r\n"));
    errorlevel = 0;
    return 0;
}

i32 Interpreter::bi_vol(const Str& args, const Str&) {
    std::vector<Str> drives = words(args);
    if (drives.empty()) {
        const Str cur = h.current_directory();
        drives.push_back(cur.substr(0, 2));
    }
    bool failed = false;
    for (const Str& d : drives) {
        if (d.size() != 2 || d[1] != u':') {
            out(S("\r\n"));
            err(S("The filename, directory name, or volume label syntax is incorrect.\r\n"));
            failed = true;
            continue;
        }
        Str label;
        u32 serial = 0;
        const Str root = Str(1, upper(d[0])) + S(":\\");
        if (!h.volume_information(root, label, serial)) {
            out(S("\r\n"));
            err(S("The system cannot find the path specified.\r\n"));
            failed = true;
            continue;
        }
        const Str letter(1, upper(d[0]));
        out(S(" Volume in drive ") + letter + (label.empty() ? S(" has no label.") : S(" is ") + label) +
            S("\r\n Volume Serial Number is ") + hex4(serial >> 16) + u"-" + hex4(serial & 0xFFFF) + S("\r\n"));
    }
    errorlevel = failed ? 1 : 0;
    return failed ? 1 : 0;
}

i32 Interpreter::bi_cls(const Str&, const Str&) {
    const Handle o = handle_of(1);
    if (h.is_console(o)) {
        const auto info = h.console_info(o);
        (void)h.clear_console(o, info ? info->attributes : 0x07);
        return 0;
    }
    out(Str(1, u'\f'));
    return 0;
}

i32 Interpreter::bi_title(const Str& args, const Str&) {
    Str t = args;
    if (!t.empty() && is_delim(t[0])) t = t.substr(1);
    (void)h.set_console_title(trim_right_blanks(t));
    return 0;
}

i32 Interpreter::bi_pause(const Str&, const Str&) {
    out(S("Press any key to continue . . . "));
    const Handle in = handle_of(0);
    if (h.is_console(in)) {
        h.flush_console_input(in);
        (void)h.read_console_key(in);
    } else if (in != 0 && in != kInvalidHandle) {
        std::vector<u8> buf;
        u32 got = 0;
        (void)h.read_file(in, buf, 1, got);
    }
    out(S("\r\n"));
    return 0;
}

i32 Interpreter::bi_path(const Str& args, const Str&) {
    if (trim_blanks(args) == u";") {
        (void)h.set_env(u"PATH", std::nullopt);
        return 0;
    }
    const Str t = trim_right_blanks(trim_delims_left(args));
    if (t.empty()) {
        const auto p = h.get_env(u"PATH");
        out(S("PATH=") + (p ? *p : S("(null)")) + S("\r\n"));
        return 0;
    }
    if (t == u";") {
        (void)h.set_env(u"PATH", std::nullopt);
        return 0;
    }
    (void)h.set_env(u"PATH", t);
    return 0;
}

i32 Interpreter::bi_prompt(const Str& args, const Str&) {
    const Str t = trim_delims_left(args);
    (void)h.set_env(u"PROMPT", t.empty() ? std::optional<Str>{} : std::optional<Str>{t});
    return 0;
}

i32 Interpreter::bi_verify(const Str& args, const Str&) {
    const Str t = trim_blanks(args);
    if (t.empty()) {
        out(verify_on ? S("VERIFY is on.\r\n") : S("VERIFY is off.\r\n"));
    } else if (iequals(t, S("on"))) {
        verify_on = true;
    } else if (iequals(t, S("off"))) {
        verify_on = false;
    } else {
        err(S("An incorrect parameter was\r\nentered for the command.\r\n"));
        errorlevel = 1;
        return 1;
    }
    errorlevel = 0;
    return 0;
}

i32 Interpreter::bi_break(const Str&, const Str&) { return 0; }

i32 Interpreter::bi_color(const Str& args, const Str&) {
    const Str t = trim_blanks(args);
    u16 attr = have_start_colors ? start_colors : 0x07;
    if (!t.empty()) {
        u32 a = 0, b = 0;
        if (t.size() == 1 && hex_digit(t[0], b)) attr = static_cast<u16>(b);
        else if (t.size() == 2 && hex_digit(t[0], a) && hex_digit(t[1], b)) attr = static_cast<u16>((a << 4) | b);
        else {
            usage(S("COLOR"), false);
            return 0;
        }
    }
    const Handle o = handle_of(1);
    if (!h.is_console(o) || !h.console_info(o)) {
        errorlevel = 1;
        return 1;
    }
    if ((attr >> 4) == (attr & 0xF)) {
        errorlevel = 1;
        return 1;
    }
    (void)h.set_console_colors(o, attr);
    errorlevel = 0;
    return 0;
}

namespace {

/// Up to three numbers separated by non-digits.
std::vector<i32> numbers_of(const Str& text) {
    std::vector<i32> v;
    i32 cur = -1;
    for (const char16_t c : text) {
        if (c >= u'0' && c <= u'9') {
            cur = (cur < 0 ? 0 : cur) * 10 + (c - u'0');
        } else if (cur >= 0) {
            v.push_back(cur);
            cur = -1;
        }
    }
    if (cur >= 0) v.push_back(cur);
    return v;
}

}  // namespace

i32 Interpreter::bi_date(const Str& args, const Str&) {
    const Str t = trim_blanks(args);
    if (extensions && iequals(t, S("/t"))) {
        out(date_text(h.local_time(), true) + S(" \r\n"));
        errorlevel = 0;
        return 0;
    }
    const Str order = h.locale_info(LOCALE_IDATE);
    const Str hint = order == u"1" ? S("(dd-mm-yy)") : order == u"2" ? S("(yy-mm-dd)") : S("(mm-dd-yy)");
    const auto try_set = [&](const Str& text) -> int {
        const std::vector<i32> n = numbers_of(text);
        if (n.size() != 3) return -1;
        i32 m = n[0], d = n[1], y = n[2];
        if (order == u"1") std::swap(m, d);
        else if (order == u"2") { y = n[0]; m = n[1]; d = n[2]; }
        if (y < 100) y += y < 80 ? 2000 : 1900;
        if (m < 1 || m > 12 || d < 1 || d > 31 || y < 1980 || y > 2099) return -1;
        SystemTime st = h.local_time();
        st.year = static_cast<u16>(y);
        st.month = static_cast<u16>(m);
        st.day = static_cast<u16>(d);
        if (!h.set_local_time(st)) {
            err_system(h.last_error());
            return 1;
        }
        return 0;
    };
    Str text = t;
    if (text.empty()) out(S("The current date is: ") + date_text(h.local_time(), true) + S(" \r\n"));
    for (;;) {
        if (!text.empty()) {
            const int r = try_set(text);
            if (r == 0) {
                errorlevel = 0;
                return 0;
            }
            if (r == 1) {
                errorlevel = 1;
                return 1;
            }
            err(S("The system cannot accept the date entered.\r\n"));
        }
        out(S("Enter the new date: ") + hint + u" ");
        const auto line = read_stdin_line();
        if (!line) {
            errorlevel = 1;
            return 1;
        }
        if (line->empty()) return 0;
        text = *line;
    }
}

i32 Interpreter::bi_time(const Str& args, const Str&) {
    const Str t = trim_blanks(args);
    if (extensions && iequals(t, S("/t"))) {
        out(time_text(h.local_time(), false) + S("\r\n"));
        errorlevel = 0;
        return 0;
    }
    const auto try_set = [&](const Str& text) -> int {
        const std::vector<i32> n = numbers_of(text);
        if (n.empty() || n.size() > 4) return -1;
        i32 hh = n[0], mm = n.size() > 1 ? n[1] : 0, ss = n.size() > 2 ? n[2] : 0, cs = n.size() > 3 ? n[3] : 0;
        const Str up = to_upper(text);
        if (up.find(u'P') != Str::npos && hh < 12) hh += 12;
        if (up.find(u'A') != Str::npos && hh == 12) hh = 0;
        if (hh > 23 || mm > 59 || ss > 59 || cs > 99) return -1;
        SystemTime st = h.local_time();
        st.hour = static_cast<u16>(hh);
        st.minute = static_cast<u16>(mm);
        st.second = static_cast<u16>(ss);
        st.milliseconds = static_cast<u16>(cs * 10);
        if (!h.set_local_time(st)) {
            err_system(h.last_error());
            return 1;
        }
        return 0;
    };
    Str text = t;
    if (text.empty()) out(S("The current time is: ") + time_text(h.local_time(), true) + S("\r\n"));
    for (;;) {
        if (!text.empty()) {
            const int r = try_set(text);
            if (r == 0) {
                errorlevel = 0;
                return 0;
            }
            if (r == 1) {
                errorlevel = 1;
                return 1;
            }
            err(S("The system cannot accept the time entered.\r\n"));
        }
        out(S("Enter the new time: "));
        const auto line = read_stdin_line();
        if (!line) {
            errorlevel = 1;
            return 1;
        }
        if (line->empty()) return 0;
        text = *line;
    }
}

// ---- START ------------------------------------------------------------------------------

i32 Interpreter::bi_start(const Str& args, const Str&) {
    constexpr u32 CREATE_NEW_CONSOLE = 0x10;
    Str t = trim_delims_left(args);
    Str title;
    bool have_title = false;
    if (!t.empty() && t[0] == u'"') {
        const usize close = t.find(u'"', 1);
        title = t.substr(1, close == Str::npos ? Str::npos : close - 1);
        t = close == Str::npos ? Str{} : t.substr(close + 1);
        have_title = true;
    }
    Str directory;
    bool share_console = false, wait = false;
    u32 flags = 0;
    u16 show = 0;
    bool use_show = false;
    for (;;) {
        t = trim_delims_left(t);
        if (t.size() < 2 || t[0] != u'/') break;
        usize e = 1;
        while (e < t.size() && !is_delim(t[e]) && t[e] != u'"') ++e;
        const Str raw_sw = t.substr(1, e - 1);
        const Str sw = to_upper(raw_sw);
        t = t.substr(e);
        if (sw == u"B") share_console = true;
        else if (sw == u"WAIT") wait = true;
        else if (sw == u"MIN") { show = 7; use_show = true; }       // SW_SHOWMINNOACTIVE
        else if (sw == u"MAX") { show = 3; use_show = true; }       // SW_SHOWMAXIMIZED
        else if (sw == u"LOW") flags |= 0x40;
        else if (sw == u"NORMAL") flags |= 0x20;
        else if (sw == u"HIGH") flags |= 0x80;
        else if (sw == u"REALTIME") flags |= 0x100;
        else if (sw == u"ABOVENORMAL") flags |= 0x8000;
        else if (sw == u"BELOWNORMAL") flags |= 0x4000;
        else if (sw == u"SEPARATE" || sw == u"SHARED") {}
        else if (sw == u"I") unimplemented("START /I (the original environment block)");
        else if (sw == u"NODE" || sw == u"AFFINITY") {
            unimplemented("START /NODE /AFFINITY");
            t = trim_delims_left(t);
            usize k = 0;
            while (k < t.size() && !is_delim(t[k])) ++k;
            t = t.substr(k);
        } else if (sw.size() >= 1 && sw[0] == u'D') {
            if (sw.size() > 1) {
                directory = strip_quotes(raw_sw.substr(1));  // /Dpath
            } else {
                t = trim_delims_left(t);
                usize k = 0;
                bool q = false;
                while (k < t.size() && (q || !is_delim(t[k]))) {
                    if (t[k] == u'"') q = !q;
                    ++k;
                }
                directory = strip_quotes(t.substr(0, k));
                t = t.substr(k);
            }
        } else {
            err(S("The system cannot accept the START command parameter /") + sw + S(".\r\n"));
            errorlevel = 1;
            return 1;
        }
    }
    Str token, params;
    split_command(t, token, params);
    const Str comspec = interpreter_path();
    ProcessRequest req;
    req.title = have_title ? title : Str{};
    req.directory = directory;
    req.creation_flags = flags | (share_console ? 0u : CREATE_NEW_CONSOLE);
    req.show_window = show;
    req.use_show_window = use_show;
    if (token.empty()) {
        req.application = comspec;
        req.command_line = comspec;
    } else if (find_builtin(token) != nullptr) {
        req.application = comspec;
        req.command_line = comspec + S(" /K ") + token + params;
    } else {
        bool missing = false;
        const Str found = search_command(strip_quotes(token), missing);
        const Str ext = found.size() >= 4 ? to_lower(found.substr(found.size() - 4)) : Str{};
        if (!found.empty() && (ext == u".bat" || ext == u".cmd")) {
            req.application = comspec;
            req.command_line = comspec + S(" /K ") + token + params;
        } else if (!found.empty() && (ext == u".exe" || ext == u".com" || h.image_subsystem(found) != 0)) {
            req.application = found;
            req.command_line = token + params;
            if (!have_title && !share_console) req.title = found;
        } else {
            ShellRequest s;
            s.file = found.empty() ? strip_quotes(token) : found;
            s.parameters = trim_delims_left(params);
            s.directory = directory;
            s.show = use_show ? show : 1;
            const auto process = h.shell_execute(s);
            if (!process) {
                err(S("The system cannot find the file ") + strip_quotes(token) + S(".\r\n"));
                errorlevel = 9059;
                return 1;
            }
            i32 code = 0;
            if (*process != 0) {
                if (wait) {
                    h.wait(*process);
                    code = as_status(h.exit_code(*process));
                }
                h.close_handle(*process);
            }
            errorlevel = code;
            return 0;
        }
    }
    u32 pid = 0;
    const Handle process = h.create_process(req, pid);
    if (process == 0) {
        err_system(h.last_error());
        errorlevel = static_cast<i32>(h.last_error());
        return 1;
    }
    i32 code = 0;
    if (wait) {
        h.wait(process);
        code = as_status(h.exit_code(process));
    }
    h.close_handle(process);
    errorlevel = code;
    return 0;
}

// ---- ASSOC / FTYPE ----------------------------------------------------------------------

i32 Interpreter::bi_assoc(const Str& args, const Str&) {
    const Str t = trim_blanks(args);
    if (t.empty()) {
        for (const Str& key : h.reg_subkeys(HKEY_CLASSES_ROOT, {})) {
            if (key.empty() || key[0] != u'.') continue;
            if (auto v = h.reg_query(HKEY_CLASSES_ROOT, key, {})) out(key + u"=" + *v + S("\r\n"));
        }
        return 0;
    }
    const usize eq = t.find(u'=');
    if (eq == Str::npos) {
        if (auto v = h.reg_query(HKEY_CLASSES_ROOT, t, {})) {
            out(t + u"=" + *v + S("\r\n"));
            return 0;
        }
        err(S("File association not found for extension ") + t + S("\r\n"));
        errorlevel = 1;
        return 1;
    }
    const Str ext = trim_right_blanks(t.substr(0, eq));
    const Str type = trim_blanks(t.substr(eq + 1));
    if (type.empty()) {
        const u32 e = h.reg_delete_key(HKEY_CLASSES_ROOT, ext);
        if (e != 0) {
            err(S("Error occurred while processing: ") + ext + S(".\r\n"));
            errorlevel = 1;
            return 1;
        }
        return 0;
    }
    const u32 e = h.reg_set_default(HKEY_CLASSES_ROOT, ext, type);
    if (e != 0) {
        err_system(e);
        err(S("Error occurred while processing: ") + ext + S(".\r\n"));
        errorlevel = 1;
        return 1;
    }
    out(ext + u"=" + type + S("\r\n"));
    return 0;
}

i32 Interpreter::bi_ftype(const Str& args, const Str&) {
    const Str t = trim_blanks(args);
    const Str tail = S("\\shell\\open\\command");
    if (t.empty()) {
        for (const Str& key : h.reg_subkeys(HKEY_CLASSES_ROOT, {})) {
            if (key.empty() || key[0] == u'.') continue;
            if (auto v = h.reg_query(HKEY_CLASSES_ROOT, key + tail, {})) out(key + u"=" + *v + S("\r\n"));
        }
        return 0;
    }
    const usize eq = t.find(u'=');
    if (eq == Str::npos) {
        if (auto v = h.reg_query(HKEY_CLASSES_ROOT, t + tail, {})) {
            out(t + u"=" + *v + S("\r\n"));
            return 0;
        }
        err(S("File type '") + t + S("' not found or no open command associated with it.\r\n"));
        errorlevel = 2;
        return 1;
    }
    const Str type = trim_right_blanks(t.substr(0, eq));
    const Str command = trim_blanks(t.substr(eq + 1));
    if (command.empty()) {
        if (h.reg_delete_key(HKEY_CLASSES_ROOT, type + tail) != 0) {
            err(S("Error occurred while processing: ") + type + S(".\r\n"));
            errorlevel = 1;
            return 1;
        }
        return 0;
    }
    const u32 e = h.reg_set_default(HKEY_CLASSES_ROOT, type + tail, command);
    if (e != 0) {
        err_system(e);
        err(S("Error occurred while processing: ") + type + S(".\r\n"));
        errorlevel = 1;
        return 1;
    }
    out(type + u"=" + command + S("\r\n"));
    return 0;
}

}  // namespace vitreo::winapi::sysprog::cmd
