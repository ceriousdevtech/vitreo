// SPDX-License-Identifier: LGPL-2.1-only
//
// cmd.exe start-up: the command-line switches and the /C quote rules of
// "cmd /?" (Learn "cmd"), AutoRun, and the interactive prompt loop.
// Measured by tools/oracle_probe/cmd (cmdline, cmdcmdline, interactive,
// banner, exitcodes, start_cmd).

#include "winapi/system/sysprog/cmd/cmd.hpp"
#include "winapi/system/sysprog/cmd/cmd_interp.hpp"

namespace vitreo::winapi::sysprog::cmd {

namespace {

constexpr u64 HKEY_CURRENT_USER = 0x80000001ull;
constexpr u64 HKEY_LOCAL_MACHINE = 0x80000002ull;
const char* const kCommandProcessor = "Software\\Microsoft\\Command Processor";

/// Console input lines for the prompt loop, with "More? " continuation.
class PromptSource final : public Interpreter::LineSource {
public:
    explicit PromptSource(Interpreter& in) : in_(in) {}
    std::optional<Str> next(bool) override {
        in_.out(S("More? "));
        auto line = in_.read_stdin_line();
        if (!line) return std::nullopt;
        if (!in_.h.is_console(in_.handle_of(0))) in_.out(*line + S("\r\n"));
        SyntaxError error;
        auto expanded = in_.percent_expand(*line + u"\n", false, error);
        if (!expanded) {
            expand_failed = true;
            expand_error = error;
            return std::nullopt;
        }
        return expanded;
    }

private:
    Interpreter& in_;
};

}  // namespace

Interpreter::Interpreter(CmdHost& host) : h(host) {
    for (int i = 0; i < 3; ++i) handles_[i] = h.std_handle(i);
    random_state = static_cast<u32>(h.tick_count());
    // The current drive's "=X:" variable, which cmd keeps for every drive it
    // has a current directory on (%=C:%).
    const Str cur = h.current_directory();
    if (cur.size() >= 2 && cur[1] == u':') {
        const Str key = Str(1, u'=') + Str(1, upper(cur[0])) + u":";
        if (!h.get_env(key)) (void)h.set_env(key, cur);
    }
    cmdcmdline = h.command_line();
}

Str Interpreter::prompt_text() {
    const Str p = h.get_env(u"PROMPT").value_or(S("$P$G"));
    Str out;
    for (usize i = 0; i < p.size(); ++i) {
        if (p[i] != u'$' || i + 1 >= p.size()) {
            out.push_back(p[i]);
            continue;
        }
        const char16_t c = upper(p[++i]);
        switch (c) {
            case u'A': out.push_back(u'&'); break;
            case u'B': out.push_back(u'|'); break;
            case u'C': out.push_back(u'('); break;
            case u'D': out += date_text(h.local_time(), true); break;
            case u'E': out.push_back(0x1B); break;
            case u'F': out.push_back(u')'); break;
            case u'G': out.push_back(u'>'); break;
            case u'H': out += S("\b \b"); break;
            case u'L': out.push_back(u'<'); break;
            case u'N': {
                const Str cur = h.current_directory();
                if (!cur.empty()) out.push_back(upper(cur[0]));
                break;
            }
            case u'P': out += h.current_directory(); break;
            case u'Q': out.push_back(u'='); break;
            case u'S': out.push_back(u' '); break;
            case u'T': out += time_text(h.local_time(), true); break;
            case u'V': out += version_string(); break;
            case u'_': out += S("\r\n"); break;
            case u'$': out.push_back(u'$'); break;
            case u'+': out += Str(dir_stack.size(), u'+'); break;
            case u'M': break;
            default: break;
        }
    }
    return out;
}

void Interpreter::banner() {
    // The version line as VER prints it; the second line is Vitreo's own
    // (Microsoft's copyright notice is not reproduced).
    out(version_string() + S("\r\nVitreo command interpreter (not Microsoft cmd.exe).\r\n"));
}

void Interpreter::autorun() {
    for (const u64 root : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER}) {
        const auto cmd = h.reg_query(root, S(kCommandProcessor), S("AutoRun"));
        if (cmd && !cmd->empty()) {
            SyntaxError error;
            const auto expanded = percent_expand(*cmd, false, error);
            if (expanded) (void)run_line(*expanded, false);
        }
    }
}

void Interpreter::run_interactive(bool after_command) {
    interactive = true;
    bool ran = after_command;
    for (;;) {
        if (exit_requested) return;
        if (echo_on) out((ran ? S("\r\n") : Str{}) + prompt_text());
        ran = false;
        const auto line = read_stdin_line();
        if (!line) return;
        const bool console = h.is_console(handle_of(0));
        Str text = *line;
        usize k = 0;
        while (k < text.size() && is_delim(text[k])) ++k;
        const bool quiet = k < text.size() && text[k] == u'@';
        if (!console && echo_on && !quiet) out(text + S("\r\n"));
        SyntaxError error;
        auto expanded = percent_expand(text + u"\n", false, error);
        if (!expanded) {
            fatal(error);
            ran = true;
            continue;
        }
        Str clean;
        for (const char16_t c : *expanded)
            if (c != u'\r') clean.push_back(c);
        PromptSource source(*this);
        bool empty = false;
        NodePtr node = parse_statement(clean, source, error, empty);
        if (node == nullptr) {
            if (!empty) {
                fatal(error);
                ran = true;
            }
            continue;
        }
        execute(node);
        ran = true;
    }
}

u32 Interpreter::run() {
    const Str line = h.command_line();
    // Skip the program name (CommandLineToArgvW's argv[0] rule).
    usize i = 0;
    if (!line.empty() && line[0] == u'"') {
        ++i;
        while (i < line.size() && line[i] != u'"') ++i;
        if (i < line.size()) ++i;
    } else {
        while (i < line.size() && !is_blank(line[i])) ++i;
    }
    bool run_c = false, run_k = false, no_autorun = false, quiet = false, strip_s = false;
    std::optional<bool> ext_switch, delayed_switch;
    std::optional<u16> colors;
    Str command;
    while (i < line.size()) {
        if (line[i] != u'/') {
            ++i;
            continue;
        }
        const char16_t c = upper(i + 1 < line.size() ? line[i + 1] : 0);
        if (c == u'C' || c == u'K') {
            (c == u'C' ? run_c : run_k) = true;
            command = line.substr(i + 2);
            break;
        }
        const auto on_off = [&](usize at) -> std::optional<bool> {
            if (at < line.size() && line[at] == u':') {
                const Str rest = to_upper(line.substr(at + 1, 3));
                if (rest.substr(0, 3) == u"OFF") return false;
                if (rest.substr(0, 2) == u"ON") return true;
            }
            return true;
        };
        switch (c) {
            case u'Q': quiet = true; break;
            case u'D': no_autorun = true; break;
            case u'A': unicode_output = false; break;
            case u'U': unicode_output = true; break;
            case u'S': strip_s = true; break;
            case u'X': ext_switch = true; break;
            case u'Y': ext_switch = false; break;
            case u'E': ext_switch = on_off(i + 2); break;
            case u'V': delayed_switch = on_off(i + 2); break;
            case u'F':
                if (on_off(i + 2).value_or(false)) unimplemented("cmd /F:ON (file and directory name completion)");
                break;
            case u'T': {
                if (i + 4 < line.size() + 1 && i + 2 < line.size() && line[i + 2] == u':') {
                    u32 v = 0;
                    usize j = i + 3;
                    int digits = 0;
                    while (j < line.size() && digits < 2) {
                        const char16_t d = line[j];
                        u32 x = 0;
                        if (d >= u'0' && d <= u'9') x = d - u'0';
                        else if (upper(d) >= u'A' && upper(d) <= u'F') x = upper(d) - u'A' + 10;
                        else break;
                        v = v * 16 + x;
                        ++j;
                        ++digits;
                    }
                    if (digits > 0) colors = static_cast<u16>(v);
                }
                break;
            }
            default: break;
        }
        ++i;
    }
    // Registry defaults (Learn cmd: EnableExtensions / DelayedExpansion,
    // HKLM then HKCU; the switches win).
    for (const u64 root : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER}) {
        if (auto v = h.reg_query(root, S(kCommandProcessor), S("EnableExtensions"))) extensions = *v != u"0";
        if (auto v = h.reg_query(root, S(kCommandProcessor), S("DelayedExpansion"))) delayed = *v != u"0";
    }
    if (ext_switch) extensions = *ext_switch;
    if (delayed_switch) delayed = *delayed_switch;
    if (const auto info = h.console_info(handles_[1])) {
        start_colors = info->attributes;
        have_start_colors = true;
    }
    if (colors && h.is_console(handles_[1])) {
        (void)h.set_console_colors(handles_[1], *colors);
        start_colors = *colors;
        have_start_colors = true;
    }
    if (quiet && (run_c || run_k)) echo_on = false;
    if (!no_autorun) autorun();

    if (run_c || run_k) {
        // The /C /K quote rules of "cmd /?".
        usize s = 0;
        while (s < command.size() && is_blank(command[s])) ++s;
        Str text = command.substr(s);
        if (!text.empty() && text[0] == u'"') {
            usize quotes = 0;
            for (const char16_t q : text) quotes += q == u'"' ? 1 : 0;
            bool keep = false;
            if (!strip_s && quotes == 2) {
                const usize close = text.find(u'"', 1);
                const Str inner = text.substr(1, close - 1);
                bool special = false, white = false;
                for (const char16_t q : inner) {
                    if (q == u'&' || q == u'<' || q == u'>' || q == u'(' || q == u')' || q == u'@' || q == u'^' || q == u'|')
                        special = true;
                    if (is_blank(q)) white = true;
                }
                bool missing = false;
                keep = !special && white && !search_command(inner, missing).empty();
            }
            if (!keep) {
                const usize last = text.find_last_of(u'"');
                text = text.substr(1, last - 1) + text.substr(last + 1);
            }
        }
        command_mode = true;
        SyntaxError error;
        auto expanded = percent_expand(text, false, error);
        if (!expanded) {
            fatal(error);
        } else {
            Str clean;
            for (const char16_t c : *expanded)
                if (c != u'\r') clean.push_back(c);
            struct NoMore final : LineSource {
                std::optional<Str> next(bool) override { return std::nullopt; }
            } source;
            if (clean.empty() || clean.back() != u'\n') clean.push_back(u'\n');
            bool empty = false;
            NodePtr node = parse_statement(clean, source, error, empty);
            if (node != nullptr) execute(node);
            else if (!empty) fatal(error);
        }
        if (exit_requested) return static_cast<u32>(exit_code);
        if (run_c) return static_cast<u32>(status);
        run_interactive(true);
        return static_cast<u32>(exit_requested ? exit_code : status);
    }
    banner();
    out(S("\r\n"));
    run_interactive();
    return static_cast<u32>(exit_requested ? exit_code : status);
}

u32 run_cmd(CmdHost& host) {
    Interpreter in(host);
    return in.run();
}

}  // namespace vitreo::winapi::sysprog::cmd
